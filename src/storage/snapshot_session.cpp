/**
 * @file snapshot_session.cpp
 * @brief Snapshot durability handshake implementation
 */

#include "storage/snapshot_session.h"

#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>

#include <cerrno>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <thread>
#include <utility>

#include "storage/fd_io.h"
#include "storage/wal.h"
#include "storage/wal_checkpoint.h"
#include "utils/structured_log.h"

namespace nvecd::storage {

std::string_view SnapshotRequestWord(SnapshotRequest request) {
  switch (request) {
    case SnapshotRequest::kLoad:
      return "load";
    case SnapshotRequest::kSave:
      return "save";
  }
  return "save";
}

void LogSnapshotRefused(SnapshotRequest request, utils::LogReason reason, std::optional<pid_t> child_pid) {
  utils::StructuredLog log;
  log.Event(utils::kLogSnapshotRefused).Field(utils::kLogFieldRequested, SnapshotRequestWord(request)).Reason(reason);
  if (child_pid.has_value()) {
    log.Field(utils::kLogFieldChildPid, static_cast<int64_t>(*child_pid));
  }
  log.Warn();
}

namespace {

/// Grace period between SIGTERM and SIGKILL when a child overruns its deadline.
constexpr uint32_t kChildSigtermGraceMs = 500;

/// Hidden name with a recoverable extension that keeps the previous generation.
std::filesystem::path PreservedBasePath(const std::filesystem::path& snapshot_path) {
  return snapshot_path.parent_path() /
         ("." + snapshot_path.filename().string() + ".prev" + snapshot_path.extension().string());
}

}  // namespace

utils::Expected<void, utils::Error> PreserveRecoveryBase(const std::string& snapshot_path) {
  const std::filesystem::path path(snapshot_path);
  const std::string sidecar = WalCheckpointPath(snapshot_path);
  std::error_code error;
  if (!std::filesystem::is_regular_file(path, error) || !std::filesystem::exists(sidecar, error)) {
    return {};
  }
  error.clear();

  const auto preserved = PreservedBasePath(path);
  const std::string preserved_sidecar = WalCheckpointPath(preserved.string());
  // A pair left by an interrupted save stays the base unless the path has
  // validated since; only then is it replaced, sidecar first.
  if (std::filesystem::exists(preserved, error) && !ReadWalCheckpoint(snapshot_path)) {
    return {};
  }
  std::filesystem::remove(preserved_sidecar, error);
  if (!error) {
    std::filesystem::remove(preserved, error);
  }
  if (error) {
    return utils::MakeUnexpected(utils::MakeError(utils::ErrorCode::kStorageWriteError,
                                                  "Failed to replace preserved snapshot: " + error.message(),
                                                  preserved.string()));
  }
  if (::link(snapshot_path.c_str(), preserved.c_str()) != 0 ||
      ::link(sidecar.c_str(), preserved_sidecar.c_str()) != 0 || !fd_io::FsyncDirectory(path.parent_path().string())) {
    return utils::MakeUnexpected(utils::MakeError(
        utils::ErrorCode::kStorageWriteError,
        "Failed to preserve snapshot recovery base: " + std::string(std::strerror(errno)), preserved.string()));
  }
  return {};
}

SnapshotSession::SnapshotSession(std::string filepath, pid_t child_pid, uint64_t wal_sequence, WriteAheadLog* wal)
    : filepath_(std::move(filepath)), child_pid_(child_pid), wal_sequence_(wal_sequence), wal_(wal) {
  completion_thread_ = std::thread(&SnapshotSession::ReapAndComplete, this);
}

SnapshotSession::SnapshotSession(std::string filepath, utils::Expected<void, utils::Error> write_result,
                                 uint64_t wal_sequence, WriteAheadLog* wal)
    : filepath_(std::move(filepath)),
      child_pid_(-1),
      wal_sequence_(wal_sequence),
      wal_(wal),
      pending_write_result_(std::move(write_result)) {}

SnapshotSession::~SnapshotSession() {
  // A session that reached the destructor without being finished is exactly the
  // case that used to leave a snapshot half durable. Complete it here so no
  // exit path can drop the handshake.
  if (!IsFinished()) {
    static_cast<void>(Finish(kChildSigtermGraceMs));
  }
  if (completion_thread_.joinable()) {
    completion_thread_.join();
  }
}

bool SnapshotSession::IsFinished() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return finished_;
}

std::optional<utils::Expected<SnapshotOutcome, utils::Error>> SnapshotSession::TryFinish() {
  std::optional<utils::Expected<void, utils::Error>> pending;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (finished_) {
      return *result_;
    }
    if (!pending_write_result_.has_value()) {
      // Either a fork child is still writing, or another caller already took
      // the in-line result and is running the handshake right now.
      return std::nullopt;
    }
    pending = std::move(pending_write_result_);
    pending_write_result_.reset();
  }

  Complete(*pending);

  std::lock_guard<std::mutex> lock(mutex_);
  return *result_;
}

utils::Expected<SnapshotOutcome, utils::Error> SnapshotSession::Finish(uint32_t writer_timeout_ms) {
  if (auto ready = TryFinish()) {
    return *ready;
  }

  {
    std::unique_lock<std::mutex> lock(mutex_);
    if (!finished_ && writer_timeout_ms > 0) {
      finished_cv_.wait_for(lock, std::chrono::milliseconds(writer_timeout_ms),
                            [this] { return finished_ || child_reaped_; });
    }
  }

  // The writer overran its deadline. Ask the child to stop, escalate if it does
  // not, and let the completion thread reap it. The completion thread marks
  // ownership lost while holding the same lock used here to signal, so a PID
  // cannot be reused between reaping and a timeout signal.
  bool sent_sigterm = false;
  if (child_pid_ > 0) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!finished_ && !child_reaped_) {
      sent_sigterm = ::kill(child_pid_, SIGTERM) == 0;
    }
  }
  if (sent_sigterm) {
    utils::LogStorageInfo(utils::kLogOpSnapshotSession,
                          "Sent SIGTERM to snapshot child (pid: " + std::to_string(child_pid_) + ")");
    {
      std::unique_lock<std::mutex> lock(mutex_);
      finished_cv_.wait_for(lock, std::chrono::milliseconds(kChildSigtermGraceMs),
                            [this] { return finished_ || child_reaped_; });
    }
    bool sent_sigkill = false;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      if (!finished_ && !child_reaped_) {
        sent_sigkill = ::kill(child_pid_, SIGKILL) == 0;
      }
    }
    if (sent_sigkill) {
      utils::LogStorageInfo(utils::kLogOpSnapshotSession,
                            "Sent SIGKILL to snapshot child (pid: " + std::to_string(child_pid_) + ")");
    }
  }

  std::unique_lock<std::mutex> lock(mutex_);
  finished_cv_.wait(lock, [this] { return finished_; });
  return *result_;
}

void SnapshotSession::ReapAndComplete() {
  int status = 0;
  pid_t reaped = -1;
  int wait_error = 0;
  while (true) {
    siginfo_t child_info{};
    int waitid_result = -1;
    do {
      waitid_result = ::waitid(P_PID, static_cast<id_t>(child_pid_), &child_info, WEXITED | WNOWAIT);
    } while (waitid_result < 0 && errno == EINTR);

    if (waitid_result < 0) {
      wait_error = errno;
      std::lock_guard<std::mutex> lock(mutex_);
      child_reaped_ = true;
      finished_cv_.notify_all();
      break;
    }

    if (child_info.si_pid == child_pid_) {
      // WNOWAIT reserved the PID; stop/continue reports are consumed here but keep the child owned.
      bool received_status = false;
      {
        std::lock_guard<std::mutex> lock(mutex_);
        pid_t waited = -1;
        do {
          waited = ::waitpid(child_pid_, &status, WNOHANG | WUNTRACED | WCONTINUED);
        } while (waited < 0 && errno == EINTR);

        if (waited == child_pid_) {
          received_status = true;
          if (WIFEXITED(status) || WIFSIGNALED(status)) {
            reaped = waited;
            child_reaped_ = true;
            finished_cv_.notify_all();
          }
        } else if (waited < 0) {
          wait_error = errno;
          child_reaped_ = true;
          finished_cv_.notify_all();
        }
      }

      if (reaped == child_pid_ || wait_error != 0) {
        break;
      }
      if (!received_status) {
        // waitid can report before waitpid exposes a status; back off instead of spinning.
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
      }
    } else {
      // A waitid return that does not name this child carries no status to consume yet.
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
  }

  utils::Expected<void, utils::Error> write_result;
  if (reaped != child_pid_) {
    // An existing pathname is not proof of success — it may predate this child.
    write_result = utils::MakeUnexpected(utils::MakeError(
        utils::ErrorCode::kSnapshotChildFailed,
        "Snapshot child ownership lost before its exit status was collected: " + std::string(std::strerror(wait_error)),
        filepath_));
  } else if (WIFEXITED(status)) {
    const int exit_code = WEXITSTATUS(status);
    if (exit_code != kSnapshotChildExitSuccess) {
      write_result = utils::MakeUnexpected(
          utils::MakeError(utils::ErrorCode::kSnapshotChildFailed,
                           "Snapshot child exited with code " + std::to_string(exit_code), filepath_));
    }
  } else if (WIFSIGNALED(status)) {
    write_result = utils::MakeUnexpected(
        utils::MakeError(utils::ErrorCode::kSnapshotChildFailed,
                         "Snapshot child killed by signal " + std::to_string(WTERMSIG(status)), filepath_));
  } else {
    write_result = utils::MakeUnexpected(
        utils::MakeError(utils::ErrorCode::kSnapshotChildFailed, "Snapshot child terminated abnormally", filepath_));
  }

  Complete(write_result);
}

void SnapshotSession::Complete(const utils::Expected<void, utils::Error>& write_result) {
  auto outcome = RunDurabilityHandshake(write_result);
  if (wal_ != nullptr) {
    // A successful handshake already bound the snapshot, so only a failure re-hashes it.
    ReleasePreservedBase(outcome.has_value());
  }

  std::lock_guard<std::mutex> lock(mutex_);
  finished_ = true;
  result_ = std::move(outcome);
  finished_cv_.notify_all();
}

utils::Expected<SnapshotOutcome, utils::Error> SnapshotSession::RunDurabilityHandshake(
    const utils::Expected<void, utils::Error>& write_result) {
  if (!write_result) {
    // Fully failed: reclaim what the writer left behind and leave the WAL
    // untouched, so the recovery base is exactly what it was before the attempt.
    ReclaimChildTemporaries();
    utils::LogStorageError(utils::kLogOpSnapshotSession, filepath_, write_result.error().message());
    return utils::MakeUnexpected(write_result.error());
  }

  SnapshotOutcome outcome;
  outcome.filepath = filepath_;
  outcome.wal_sequence = wal_sequence_;

  if (wal_ == nullptr) {
    utils::LogStorageInfo(utils::kLogOpSnapshotSession, "Snapshot completed: " + filepath_);
    return outcome;
  }

  // Bind the snapshot as the recovery base first and truncate only after that
  // is durable, so a crash between the two can never leave a WAL that was cut
  // back to a snapshot no reader will accept as a recovery base.
  auto checkpoint = BindRecoveryBase(filepath_, wal_sequence_);
  if (!checkpoint) {
    const auto error = utils::MakeError(utils::ErrorCode::kStorageWriteError,
                                        "Failed to write WAL checkpoint: " + checkpoint.error().message(), filepath_);
    utils::LogStorageError(utils::kLogOpSnapshotSession, filepath_, error.message());
    return utils::MakeUnexpected(error);
  }

  auto truncated = wal_->Truncate(wal_sequence_);
  if (!truncated) {
    const auto error = utils::MakeError(utils::ErrorCode::kWalTruncateFailed,
                                        "Failed to truncate WAL: " + truncated.error().message(), filepath_);
    utils::LogStorageError(utils::kLogOpSnapshotSession, filepath_, error.message());
    return utils::MakeUnexpected(error);
  }

  utils::LogStorageInfo(utils::kLogOpSnapshotSession, "Snapshot completed and WAL truncated: " + filepath_);
  return outcome;
}

void SnapshotSession::ReleasePreservedBase(bool checkpoint_known_valid) const {
  const auto preserved = PreservedBasePath(filepath_);
  std::error_code error;
  if (!std::filesystem::exists(preserved, error)) {
    return;
  }
  // While the path itself does not validate, the preserved pair is the base.
  if (!checkpoint_known_valid && !ReadWalCheckpoint(filepath_)) {
    return;
  }
  std::filesystem::remove(WalCheckpointPath(preserved.string()), error);
  if (!error) {
    std::filesystem::remove(preserved, error);
  }
  if (error) {
    utils::LogStorageWarning(utils::kLogOpSnapshotSession,
                             "Failed to remove preserved snapshot '" + preserved.string() + "': " + error.message());
  }
}

void SnapshotSession::ReclaimChildTemporaries() const {
  // Lock mode reclaims its own temporary through SecureTemporaryFile's
  // destructor; only a separate process can die before that runs.
  if (child_pid_ <= 0) {
    return;
  }

  const std::filesystem::path path(filepath_);
  const std::filesystem::path directory = path.has_parent_path() ? path.parent_path() : std::filesystem::path(".");
  // Mirrors PrivateStorageTarget::CreateTemporaryFile: ".<name>.tmp.<pid>.<n>".
  const std::string prefix = "." + path.filename().string() + ".tmp." + std::to_string(child_pid_) + ".";

  std::error_code iterate_error;
  std::filesystem::directory_iterator entries(directory, iterate_error);
  if (iterate_error) {
    return;
  }
  for (const auto& entry : entries) {
    if (entry.path().filename().string().rfind(prefix, 0) != 0) {
      continue;
    }
    std::error_code remove_error;
    std::filesystem::remove(entry.path(), remove_error);
    if (remove_error) {
      utils::LogStorageWarning(
          utils::kLogOpSnapshotSession,
          "Failed to reclaim snapshot temporary file '" + entry.path().string() + "': " + remove_error.message());
      continue;
    }
    utils::LogStorageInfo(utils::kLogOpSnapshotSession, "Reclaimed snapshot temporary file: " + entry.path().string());
  }
}

}  // namespace nvecd::storage
