/**
 * @file dump_handler.cpp
 * @brief DUMP command handler implementations
 *
 * Reference: ../mygram-db/src/server/handlers/dump_handler.cpp
 * Reusability: 90% (removed MySQL SYNC check)
 */

#include "server/handlers/dump_handler.h"

#include <array>
#include <chrono>
#include <ctime>
#include <filesystem>
#include <memory>
#include <mutex>
#include <sstream>
#include <thread>
#include <utility>

#include "cache/similarity_cache.h"
#include "cache/similarity_cache_controller.h"
#include "config/config.h"
#include "events/co_occurrence_index.h"
#include "events/event_store.h"
#include "server/handlers/info_handler.h"
#include "server/replication/control.h"
#include "server/snapshot_scheduler.h"
#include "server/write_admission.h"
#include "similarity/similarity_engine.h"
#include "storage/fd_io.h"
#include "storage/snapshot_fork.h"
#include "storage/snapshot_format_v1.h"
#include "storage/snapshot_lock.h"
#include "storage/snapshot_session.h"
#include "storage/wal.h"
#include "storage/wal_checkpoint.h"
#include "utils/path_utils.h"
#include "utils/structured_log.h"
#include "vectors/vector_store.h"

namespace nvecd::server::handlers {

namespace {
constexpr int kFilepathBufferSize = 256;

// A missing snapshot file stays a not-found error so callers can tell it from a damaged file.
utils::ErrorCode SnapshotFailureCode(const utils::Error& cause, utils::ErrorCode fallback) {
  return cause.code() == utils::ErrorCode::kStorageFileNotFound ? cause.code() : fallback;
}

/// Interval between attempts to take a load session while another session or a fork child runs.
constexpr auto kLoadRetryInterval = std::chrono::seconds(1);

/// @p message followed by the parenthesised integrity detail, when there is one.
std::string WithIntegrity(std::string message, const std::string& integrity_message) {
  if (!integrity_message.empty()) {
    message += " (" + integrity_message + ")";
  }
  return message;
}

/// Swap @p staged into the live stores with writes and searches drained.
void PublishDrained(HandlerContext& ctx, SnapshotCoordinator::Load& load, StagedStores& staged) {
  auto publication = load.Publish();
  std::unique_lock<std::mutex> write_serialization_guard;
  if (ctx.write_serialization_gate != nullptr) {
    write_serialization_guard = std::unique_lock(*ctx.write_serialization_gate);
  }
  staged.Publish(ctx, /*rebuild_ann=*/true);
}
}  // namespace

utils::Expected<void, utils::Error> RemoveCheckpointSidecars(const std::string& dir) {
  const std::string suffix = storage::kWalCheckpointSuffix;
  std::error_code error;
  for (std::filesystem::directory_iterator it(dir, error), end; !error && it != end; it.increment(error)) {
    const std::string name = it->path().filename().string();
    if (name.size() <= suffix.size() || name.compare(name.size() - suffix.size(), suffix.size(), suffix) != 0) {
      continue;
    }
    std::error_code removal;
    std::filesystem::remove(it->path(), removal);
    if (removal) {
      return utils::MakeUnexpected(utils::MakeError(
          utils::ErrorCode::kStorageWriteError, "Failed to remove " + it->path().string() + ": " + removal.message()));
    }
  }
  if (error) {
    return utils::MakeUnexpected(utils::MakeError(utils::ErrorCode::kStorageReadError,
                                                  "Failed to list snapshot directory " + dir + ": " + error.message()));
  }
  if (!storage::fd_io::FsyncDirectory(dir)) {
    return utils::MakeUnexpected(
        utils::MakeError(utils::ErrorCode::kStorageWriteError, "Failed to fsync snapshot directory " + dir));
  }
  return {};
}

bool IsLocalDatasetEmpty(const HandlerContext& ctx) {
  return (ctx.event_store == nullptr || ctx.event_store->GetContextCount() == 0) &&
         (ctx.vector_store == nullptr || ctx.vector_store->GetVectorCount() == 0) &&
         (ctx.co_index == nullptr || ctx.co_index->GetItemCount() == 0) &&
         (ctx.metadata_store == nullptr || ctx.metadata_store->Size() == 0);
}

utils::Expected<SnapshotCoordinator::Load, utils::Error> BeginLoadWhenFree(HandlerContext& ctx) {
  while (true) {
    auto load = ctx.snapshot_coordinator.BeginLoad(ctx.fork_snapshot_writer);
    if (load || load.error().code() != utils::ErrorCode::kSnapshotAlreadyInProgress) {
      return load;
    }
    std::this_thread::sleep_for(kLoadRetryInterval);
  }
}

events::CoOccurrenceIndex::Config MakeCoOccurrenceConfig(const config::EventsConfig& events) {
  events::CoOccurrenceIndex::Config config;
  config.max_neighbors_per_item = events.max_neighbors_per_item;
  config.min_support = static_cast<float>(events.min_support);
  return config;
}

StagedStores::StagedStores(const config::Config& config, bool with_metadata)
    : event_store_(config.events),
      co_index_(MakeCoOccurrenceConfig(config.events)),
      vector_store_(config.vectors),
      metadata_store_(with_metadata ? std::make_unique<vectors::MetadataStore>() : nullptr) {}

utils::Expected<void, utils::Error> StagedStores::Read(const std::string& path) {
  config::Config loaded_config;
  storage::snapshot_format::IntegrityError integrity_error;
  auto result = storage::snapshot_v1::ReadSnapshotV1(path, loaded_config, event_store_, co_index_, vector_store_,
                                                     nullptr, nullptr, &integrity_error, metadata_store_.get());
  integrity_message_ = integrity_error.message;
  return result;
}

std::string StagedStores::Describe(const utils::Error& error) const {
  return WithIntegrity(error.message(), integrity_message_);
}

void StagedStores::Publish(HandlerContext& ctx, bool rebuild_ann) {
  ctx.event_store->SwapState(event_store_);
  ctx.co_index->SwapState(co_index_);
  ctx.vector_store->SwapState(vector_store_);
  if (ctx.metadata_store != nullptr && metadata_store_ != nullptr) {
    ctx.metadata_store->SwapState(*metadata_store_);
  }
  if (rebuild_ann && ctx.similarity_engine != nullptr) {
    ctx.similarity_engine->RebuildAnnFromStore();
  }
  ctx.vector_generation.fetch_add(1, std::memory_order_acq_rel);
  ctx.metadata_generation.fetch_add(1, std::memory_order_acq_rel);
  ctx.dataset_generation.fetch_add(1, std::memory_order_acq_rel);
  // The controller also owns a cache that is currently disabled (unpublished).
  if (ctx.cache_controller != nullptr) {
    (void)ctx.cache_controller->Clear();
  } else if (auto* cache = ctx.cache.load(std::memory_order_acquire)) {
    cache->Clear();
  }
}

utils::Expected<void, utils::Error> StartForkSnapshot(HandlerContext& ctx, const std::string& resolved_path) {
  if (ctx.fork_snapshot_writer == nullptr || ctx.config == nullptr || ctx.event_store == nullptr ||
      ctx.co_index == nullptr || ctx.vector_store == nullptr) {
    return utils::MakeUnexpected(
        utils::MakeError(utils::ErrorCode::kInternalError, "Fork snapshot writer not initialized"));
  }

  // Admission stays held until the child exists, so no other session starts
  // between the WAL sequence capture and fork(); the child then counts as the
  // running session. The serialization gate keeps every write either wholly
  // before or wholly after the capture.
  auto session = ctx.snapshot_coordinator.BeginBriefSession();
  if (!session) {
    return utils::MakeUnexpected(session.error());
  }
  std::unique_lock<std::mutex> write_serialization_guard;
  if (ctx.write_serialization_gate != nullptr) {
    write_serialization_guard = std::unique_lock(*ctx.write_serialization_gate);
  }

  return ctx.fork_snapshot_writer->StartBackgroundSave(resolved_path, *ctx.config, *ctx.event_store, *ctx.co_index,
                                                       *ctx.vector_store, ctx.metadata_store);
}

utils::Expected<std::string, utils::Error> HandleDumpSave(HandlerContext& ctx, const std::string& filepath) {
  // Check if config is available. Resolving the destination needs it, because
  // an argument-less DUMP SAVE uses the operator's configured filename.
  if (ctx.config == nullptr) {
    std::string error_msg = "Cannot save snapshot: server configuration is not available";
    utils::LogStorageError("dump_save", filepath, error_msg);
    return utils::MakeUnexpected(utils::MakeError(utils::ErrorCode::kInternalError, error_msg));
  }

  // Check required stores
  if (ctx.event_store == nullptr || ctx.co_index == nullptr || ctx.vector_store == nullptr) {
    std::string error_msg = "Cannot save snapshot: required stores not initialized";
    utils::LogStorageError("dump_save", filepath, error_msg);
    return utils::MakeUnexpected(utils::MakeError(utils::ErrorCode::kInternalError, error_msg));
  }

  // An argument-less DUMP SAVE writes to the configured name, or to a
  // timestamped one when none is configured. Every form goes through the same
  // dump-path validation as a client-supplied path: the configured value comes
  // from a config file, so a name that escapes the dump directory is refused
  // rather than resolved against it.
  std::string requested_path = filepath.empty() ? ctx.config->snapshot.default_filename : filepath;
  if (requested_path.empty()) {
    auto now = std::time(nullptr);
    std::tm tm_buf{};
    localtime_r(&now, &tm_buf);  // Thread-safe version of localtime
    std::array<char, kFilepathBufferSize> buf{};
    std::strftime(buf.data(), buf.size(), "snapshot_%Y%m%d_%H%M%S.dmp", &tm_buf);
    requested_path = buf.data();
  }
  auto validated = utils::ValidateDumpPath(requested_path, ctx.dump_dir, utils::DumpPathUse::kRecoveryBase);
  if (!validated) {
    return utils::MakeUnexpected(validated.error());
  }
  const std::string resolved_path = *validated;

  utils::LogStorageInfo("dump_save", "Attempting to save snapshot to: " + resolved_path);

  // Branch on snapshot mode
  if (ctx.config->snapshot.mode == "fork") {
    // Fork mode: non-blocking background save
    auto result = StartForkSnapshot(ctx, resolved_path);
    if (!result) {
      utils::LogStorageError("dump_save", resolved_path, result.error().message());
      return utils::MakeUnexpected(result.error());
    }

    utils::LogStorageInfo("dump_save", "Background snapshot started: " + resolved_path);
    return std::string("OK DUMP_SAVE_STARTED " + resolved_path + "\r\n");

  } else {
    // Lock mode: synchronous save. Store writes are refused and drained for
    // its whole duration; searches keep being served.
    auto lock_save = ctx.snapshot_coordinator.BeginLockSave(ctx.fork_snapshot_writer);
    if (!lock_save) {
      return utils::MakeUnexpected(lock_save.error());
    }

    uint64_t captured_wal_sequence = 0;
    storage::SnapshotResult write_result;
    auto result = storage::WriteSnapshotWithLock(resolved_path, *ctx.config, *ctx.event_store, *ctx.co_index,
                                                 *ctx.vector_store, nullptr, nullptr, ctx.metadata_store, ctx.wal,
                                                 &captured_wal_sequence, &write_result);

    // Hand the write result to a session so lock mode runs exactly the same
    // durability handshake as fork mode, and reports the same failures. A
    // checkpoint or truncate failure is a failed snapshot, not a warning line
    // under an OK response.
    storage::SnapshotSession session(resolved_path, std::move(result), captured_wal_sequence, ctx.wal);
    auto outcome = session.Finish(0);
    if (!outcome) {
      std::string error_msg = "Failed to save snapshot to " + resolved_path + ": " + outcome.error().message();
      utils::LogStorageError("dump_save", resolved_path, outcome.error().message());
      return utils::MakeUnexpected(utils::MakeError(utils::ErrorCode::kSnapshotSaveFailed, error_msg));
    }

    RecordCompletedSnapshot(ctx, write_result);
    utils::LogStorageInfo("dump_save", "Successfully saved snapshot to: " + resolved_path);
    return std::string("OK DUMP_SAVED " + resolved_path + "\r\n");
  }
}

utils::Expected<std::string, utils::Error> HandleDumpLoad(HandlerContext& ctx, const std::string& filepath) {
  if (filepath.empty()) {
    return utils::MakeUnexpected(utils::MakeError(utils::ErrorCode::kInvalidArgument, "DUMP LOAD requires a filepath"));
  }

  // With a WAL the loaded file becomes the recovery base the WAL is truncated
  // against, so it must carry a name startup recovery scans for.
  auto validated = utils::ValidateDumpPath(
      filepath, ctx.dump_dir, ctx.wal != nullptr ? utils::DumpPathUse::kRecoveryBase : utils::DumpPathUse::kInspect);
  if (!validated) {
    return utils::MakeUnexpected(validated.error());
  }
  std::string resolved_path = *validated;

  utils::LogStorageInfo("dump_load", "Attempting to load snapshot from: " + resolved_path);

  // Check required stores
  if (ctx.config == nullptr || ctx.event_store == nullptr || ctx.co_index == nullptr || ctx.vector_store == nullptr) {
    std::string error_msg = "Cannot load snapshot: required stores not initialized";
    utils::LogStorageError("dump_load", resolved_path, error_msg);
    return utils::MakeUnexpected(utils::MakeError(utils::ErrorCode::kInternalError, error_msg));
  }

  // Admission makes concurrent LOAD and SAVE calls fail deterministically
  // instead of letting two sessions touch the same live stores.
  auto load = ctx.snapshot_coordinator.BeginLoad(ctx.fork_snapshot_writer);
  if (!load) {
    return utils::MakeUnexpected(load.error());
  }

  // A role change may have been admitted between the caller's check and
  // BeginLoad. Judging again under the load session means whichever started
  // second backs off.
  const auto admission = EvaluateWriteAdmission(CommandClass::kDumpLoad, WriteOrigin::kClient, ReadAdmissionState(ctx));
  if (!admission.admitted) {
    return utils::MakeUnexpected(utils::MakeError(utils::ErrorCode::kReplicationRoleConflict, admission.message));
  }

  // Deserialize into isolated stores first. A corrupt or semantically invalid
  // snapshot can mutate only these staged instances, never the live state.
  StagedStores staged(*ctx.config, ctx.metadata_store != nullptr);
  auto result = staged.Read(resolved_path);
  if (!result) {
    std::string error_msg = "Failed to load snapshot from " + resolved_path + ": " + staged.Describe(result.error());
    utils::LogStorageError("dump_load", resolved_path, error_msg);
    return utils::MakeUnexpected(
        utils::MakeError(SnapshotFailureCode(result.error(), utils::ErrorCode::kSnapshotLoadFailed), error_msg));
  }

  // A loaded file starts a new history: replicas must stop following the old
  // one before any of the new data becomes visible.
  if (ctx.replication != nullptr) {
    auto replaced = ctx.replication->OnDatasetReplaced();
    if (!replaced) {
      utils::LogStorageError("dump_load", resolved_path, replaced.error().message());
      return utils::MakeUnexpected(replaced.error());
    }
  }

  // Drain all mutations and similarity queries only for the short publication
  // phase. New requests observe loading=true and fail promptly.
  auto publication = load->Publish();
  std::unique_lock<std::mutex> write_serialization_guard;
  if (ctx.write_serialization_gate != nullptr) {
    write_serialization_guard = std::unique_lock(*ctx.write_serialization_gate);
  }

  staged.Publish(ctx, /*rebuild_ann=*/true);

  auto fail_stop = [&](const utils::Error& error) -> utils::Expected<std::string, utils::Error> {
    // Publication has already occurred. If any durability step fails, do not
    // reopen the server on a state whose recovery base is uncertain. Latch the
    // fail-stop and keep loading set until an operator restarts after fixing
    // storage.
    ctx.durability_failed.store(true, std::memory_order_release);
    load->KeepLoading();
    utils::LogStorageError("dump_load_fail_stop", resolved_path, error.message());
    return utils::MakeUnexpected(error);
  };

  if (ctx.wal != nullptr) {
    // DUMP LOAD is an explicit rollback to this snapshot. Make that snapshot
    // the durable recovery base and discard the pre-load WAL tail; otherwise
    // a later restart would replay mutations that the operator deliberately
    // rolled back.
    const uint64_t checkpoint_sequence = ctx.wal->CurrentSequence();
    // Same handshake as a save: the sidecar binds the file, only then does it
    // become the newest recovery base, and the WAL is truncated last.
    storage::SnapshotSession session(resolved_path, utils::Expected<void, utils::Error>{}, checkpoint_sequence,
                                     ctx.wal);
    auto outcome = session.Finish(0);
    if (!outcome) {
      return fail_stop(outcome.error());
    }
  }
  utils::LogStorageInfo("dump_load", "Successfully loaded snapshot from: " + resolved_path);
  return std::string("OK DUMP_LOADED " + resolved_path + "\r\n");
}

utils::Expected<void, utils::Error> LoadReplicatedSnapshot(
    HandlerContext& ctx, const std::string& temp_path, uint64_t checkpoint_seq,
    const std::vector<replication::LineageEntry>& primary_lineage, const replication::LinkCallbacks& callbacks,
    std::optional<SnapshotCoordinator::Load>& load, const ReplicatedLoadHooks& hooks) {
  if (ctx.config == nullptr || ctx.event_store == nullptr || ctx.co_index == nullptr || ctx.vector_store == nullptr ||
      ctx.wal == nullptr) {
    return utils::MakeUnexpected(
        utils::MakeError(utils::ErrorCode::kInternalError, "Cannot load a replicated snapshot: stores or WAL missing"));
  }
  const auto after = [&hooks](int step) {
    if (hooks.after_step) {
      hooks.after_step(step);
    }
  };
  // A state file that cannot be written leaves the node unable to say which history its data belongs to.
  const auto persist = [&](const std::function<void(replication::ReplicationState&)>& mutate) {
    auto updated = callbacks.update_state(mutate);
    if (!updated) {
      ctx.durability_failed.store(true, std::memory_order_release);
    }
    return updated;
  };
  const auto fail = [&](const utils::Error& error) -> utils::Expected<void, utils::Error> {
    utils::LogStorageError("replicated_load", temp_path, error.message());
    return utils::MakeUnexpected(error);
  };

  if (!load.has_value()) {
    auto taken = BeginLoadWhenFree(ctx);
    if (!taken) {
      return fail(taken.error());
    }
    load.emplace(std::move(*taken));
  }
  after(2);

  if (auto marked = persist([](replication::ReplicationState& state) { state.sync_pending = true; }); !marked) {
    return fail(marked.error());
  }
  after(3);

  const std::string& snapshot_dir = ctx.config->snapshot.dir;
  if (auto removed = RemoveCheckpointSidecars(snapshot_dir); !removed) {
    return fail(removed.error());
  }
  after(4);

  if (auto reset = ctx.wal->Reset(checkpoint_seq); !reset) {
    return fail(reset.error());
  }
  after(5);

  // Free the old dataset before reading the new one, so the peak holds only one of them.
  {
    StagedStores empty(*ctx.config, ctx.metadata_store != nullptr);
    PublishDrained(ctx, *load, empty);
  }
  const std::string final_path =
      (std::filesystem::path(snapshot_dir) / SnapshotScheduler::AutoSnapshotFileName(std::chrono::system_clock::now()))
          .string();
  std::error_code rename_error;
  std::filesystem::rename(temp_path, final_path, rename_error);
  if (rename_error) {
    return fail(utils::MakeError(utils::ErrorCode::kStorageWriteError, "Failed to rename " + temp_path + " to " +
                                                                           final_path + ": " + rename_error.message()));
  }
  if (!storage::fd_io::FsyncDirectory(snapshot_dir)) {
    return fail(
        utils::MakeError(utils::ErrorCode::kStorageWriteError, "Failed to fsync snapshot directory " + snapshot_dir));
  }
  StagedStores staged(*ctx.config, ctx.metadata_store != nullptr);
  if (auto read = staged.Read(final_path); !read) {
    return fail(
        utils::MakeError(SnapshotFailureCode(read.error(), utils::ErrorCode::kSnapshotLoadFailed),
                         "Failed to load replicated snapshot " + final_path + ": " + staged.Describe(read.error())));
  }
  PublishDrained(ctx, *load, staged);
  after(6);

  if (auto bound = storage::BindRecoveryBase(final_path, checkpoint_seq); !bound) {
    return fail(bound.error());
  }
  after(7);

  if (auto adopted = persist([&primary_lineage](replication::ReplicationState& state) {
        state.lineage = primary_lineage;
        state.sync_pending = false;
        state.discard_pending = false;
      });
      !adopted) {
    return fail(adopted.error());
  }
  after(8);

  load.reset();
  after(9);
  utils::LogStorageInfo("replicated_load", "Installed replicated snapshot " + final_path);
  return {};
}

utils::Expected<std::string, utils::Error> HandleDumpVerify(const std::string& dump_dir, const std::string& filepath) {
  if (filepath.empty()) {
    return utils::MakeUnexpected(
        utils::MakeError(utils::ErrorCode::kInvalidArgument, "DUMP VERIFY requires a filepath"));
  }

  auto validated = utils::ValidateDumpPath(filepath, dump_dir);
  if (!validated) {
    return utils::MakeUnexpected(validated.error());
  }
  std::string resolved_path = *validated;

  utils::LogStorageInfo("dump_verify", "Verifying snapshot: " + resolved_path);

  storage::snapshot_format::IntegrityError integrity_error;
  auto result = storage::snapshot_v1::VerifySnapshotIntegrity(resolved_path, integrity_error);

  if (result) {
    utils::LogStorageInfo("dump_verify", "Snapshot verification succeeded: " + resolved_path);
    return std::string("OK DUMP_VERIFIED " + resolved_path + "\r\n");
  }

  std::string error_msg = "Snapshot verification failed for " + resolved_path + ": " + result.error().message();
  error_msg = WithIntegrity(std::move(error_msg), integrity_error.message);
  utils::LogStorageError("dump_verify", resolved_path, error_msg);
  return utils::MakeUnexpected(
      utils::MakeError(SnapshotFailureCode(result.error(), utils::ErrorCode::kSnapshotVerifyFailed), error_msg));
}

utils::Expected<std::string, utils::Error> HandleDumpInfo(const std::string& dump_dir, const std::string& filepath) {
  if (filepath.empty()) {
    return utils::MakeUnexpected(utils::MakeError(utils::ErrorCode::kInvalidArgument, "DUMP INFO requires a filepath"));
  }

  auto validated = utils::ValidateDumpPath(filepath, dump_dir);
  if (!validated) {
    return utils::MakeUnexpected(validated.error());
  }
  std::string resolved_path = *validated;

  utils::LogStorageInfo("dump_info", "Reading snapshot info: " + resolved_path);

  storage::snapshot_v1::SnapshotInfo info;
  auto info_result = storage::snapshot_v1::GetSnapshotInfo(resolved_path, info);

  if (!info_result) {
    return utils::MakeUnexpected(
        utils::MakeError(SnapshotFailureCode(info_result.error(), utils::ErrorCode::kSnapshotInfoFailed),
                         "Failed to read snapshot info from " + resolved_path + ": " + info_result.error().message()));
  }

  std::ostringstream result;
  result << "OK DUMP_INFO " << resolved_path << "\r\n";
  result << "version: " << info.version << "\r\n";
  result << "stores: " << info.store_count << "\r\n";
  result << "flags: " << info.flags << "\r\n";
  result << "file_size: " << info.file_size << "\r\n";
  result << "timestamp: " << info.timestamp << "\r\n";
  result << "has_statistics: " << (info.has_statistics ? "true" : "false") << "\r\n";
  result << "END\r\n";

  return result.str();
}

utils::Expected<std::string, utils::Error> HandleDumpStatus(HandlerContext& ctx) {
  if (ctx.fork_snapshot_writer == nullptr) {
    // No fork writer — return idle status
    return std::string("OK DUMP_STATUS\r\nstatus: idle\r\nEND\r\n");
  }

  // Reap any finished child
  ctx.fork_snapshot_writer->CheckChild();

  auto status = ctx.fork_snapshot_writer->GetStatus();

  std::ostringstream result;
  result << "OK DUMP_STATUS\r\n";

  switch (status.status) {
    case storage::SnapshotStatus::kIdle:
      result << "status: idle\r\n";
      break;
    case storage::SnapshotStatus::kInProgress:
      result << "status: in_progress\r\n";
      result << "filepath: " << status.filepath << "\r\n";
      result << "pid: " << status.child_pid << "\r\n";
      result << "start_time: " << status.start_time << "\r\n";
      break;
    case storage::SnapshotStatus::kCompleted:
      result << "status: completed\r\n";
      result << "filepath: " << status.filepath << "\r\n";
      result << "start_time: " << status.start_time << "\r\n";
      result << "end_time: " << status.end_time << "\r\n";
      result << "file_size: " << status.file_size << "\r\n";
      break;
    case storage::SnapshotStatus::kFailed:
      result << "status: failed\r\n";
      result << "filepath: " << status.filepath << "\r\n";
      result << "start_time: " << status.start_time << "\r\n";
      result << "end_time: " << status.end_time << "\r\n";
      result << "error: " << status.error_message << "\r\n";
      break;
  }

  result << "END\r\n";
  return result.str();
}

}  // namespace nvecd::server::handlers
