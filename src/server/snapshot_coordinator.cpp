/**
 * @file snapshot_coordinator.cpp
 * @brief Snapshot session admission and request exclusion
 */

#include "server/snapshot_coordinator.h"

#include <sys/types.h>

#include <optional>

#include "server/refusals.h"
#include "storage/snapshot_fork.h"
#include "storage/snapshot_session.h"
#include "utils/structured_log.h"

namespace nvecd::server {

SnapshotCoordinator::SnapshotCoordinator(std::atomic<bool>& loading, std::atomic<bool>& read_only)
    : loading_(loading), read_only_(read_only) {}

SnapshotCoordinator::AccessGuard SnapshotCoordinator::AcquireStoreAccess(StoreAccess access) const {
  return AccessGuard(access == StoreAccess::kWrite ? write_gate_ : search_gate_);
}

storage::SnapshotRequest SnapshotCoordinator::RequestOf(SessionKind kind) {
  switch (kind) {
    case SessionKind::kLoad:
      return storage::SnapshotRequest::kLoad;
    case SessionKind::kLockSave:
    case SessionKind::kForkCapture:
      return storage::SnapshotRequest::kSave;
    case SessionKind::kCleanup:
      return storage::SnapshotRequest::kCleanup;
  }
  return storage::SnapshotRequest::kSave;
}

utils::Expected<void, utils::Error> SnapshotCoordinator::AdmitLocked(SessionKind kind,
                                                                     storage::ForkSnapshotWriter* fork_writer) const {
  // Every busy state answers with the one table text; which session holds the slot goes to the log.
  const auto busy = [kind](utils::LogReason holder, std::optional<pid_t> child_pid = std::nullopt) {
    storage::LogSnapshotRefused(RequestOf(kind), holder, child_pid);
    return utils::Expected<void, utils::Error>(utils::MakeUnexpected(refusal::SnapshotBusy()));
  };
  if (shutting_down_) {
    return utils::MakeUnexpected(refusal::ShuttingDown());
  }
  if (loading_.load(std::memory_order_acquire)) {
    return busy(utils::kLogReasonLoadInProgress);
  }
  if (read_only_.load(std::memory_order_acquire)) {
    return busy(utils::kLogReasonLockModeSaveInProgress);
  }
  // Brief sessions pass no fork writer: the fork writer refuses a second child
  // itself, and retention runs only after a reap.
  if (fork_writer != nullptr) {
    fork_writer->CheckChild();
    if (fork_writer->IsInProgress()) {
      const pid_t child_pid = fork_writer->GetStatus().child_pid;
      return busy(utils::kLogReasonBackgroundSaveInProgress,
                  child_pid > 0 ? std::optional<pid_t>(child_pid) : std::nullopt);
    }
  }
  return {};
}

utils::Expected<SnapshotCoordinator::LockSave, utils::Error> SnapshotCoordinator::BeginLockSave(
    storage::ForkSnapshotWriter* fork_writer) {
  {
    std::lock_guard admission(admission_mutex_);
    auto admitted = AdmitLocked(SessionKind::kLockSave, fork_writer);
    if (!admitted) {
      return utils::MakeUnexpected(admitted.error());
    }
    read_only_.store(true, std::memory_order_release);
  }
  // Writers arriving from here on are refused on read_only; the exclusive
  // acquisition waits only for those already admitted.
  return LockSave(read_only_, std::unique_lock(write_gate_));
}

utils::Expected<SnapshotCoordinator::Load, utils::Error> SnapshotCoordinator::BeginLoad(
    storage::ForkSnapshotWriter* fork_writer) {
  std::lock_guard admission(admission_mutex_);
  auto admitted = AdmitLocked(SessionKind::kLoad, fork_writer);
  if (!admitted) {
    return utils::MakeUnexpected(admitted.error());
  }
  loading_.store(true, std::memory_order_release);
  return Load(*this);
}

utils::Expected<SnapshotCoordinator::BriefSession, utils::Error> SnapshotCoordinator::BeginForkCapture() {
  return BeginBrief(SessionKind::kForkCapture);
}

utils::Expected<SnapshotCoordinator::BriefSession, utils::Error> SnapshotCoordinator::BeginCleanup() {
  return BeginBrief(SessionKind::kCleanup);
}

utils::Expected<SnapshotCoordinator::BriefSession, utils::Error> SnapshotCoordinator::BeginBrief(SessionKind kind) {
  std::unique_lock admission(admission_mutex_);
  auto admitted = AdmitLocked(kind, nullptr);
  if (!admitted) {
    return utils::MakeUnexpected(admitted.error());
  }
  return BriefSession(std::move(admission));
}

void SnapshotCoordinator::BeginShutdown() {
  std::lock_guard admission(admission_mutex_);
  shutting_down_ = true;
}

SnapshotCoordinator::LockSave::LockSave(std::atomic<bool>& read_only, std::unique_lock<std::shared_mutex> writes)
    : read_only_(&read_only), writes_(std::move(writes)) {}

SnapshotCoordinator::LockSave::LockSave(LockSave&& other) noexcept
    : read_only_(other.read_only_), writes_(std::move(other.writes_)) {
  other.read_only_ = nullptr;
}

SnapshotCoordinator::LockSave::~LockSave() {
  if (writes_.owns_lock()) {
    writes_.unlock();
  }
  if (read_only_ != nullptr) {
    read_only_->store(false, std::memory_order_release);
  }
}

SnapshotCoordinator::Load::Load(Load&& other) noexcept : owner_(other.owner_), keep_loading_(other.keep_loading_) {
  other.owner_ = nullptr;
}

SnapshotCoordinator::Load::~Load() {
  if (owner_ != nullptr && !keep_loading_) {
    owner_->loading_.store(false, std::memory_order_release);
  }
}

SnapshotCoordinator::Load::Publication SnapshotCoordinator::Load::Publish() {
  Publication publication;
  publication.writes = std::unique_lock(owner_->write_gate_);
  publication.searches = std::unique_lock(owner_->search_gate_);
  return publication;
}

void SnapshotCoordinator::DrainAdmittedWrites() const {
  const std::unique_lock drained(write_gate_);
}

}  // namespace nvecd::server
