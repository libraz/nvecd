/**
 * @file snapshot_lock.cpp
 * @brief Synchronous snapshot with global write lock implementation
 */

#include "storage/snapshot_lock.h"

#include <chrono>
#include <ctime>
#include <filesystem>
#include <shared_mutex>
#include <system_error>

#include "storage/snapshot_format_v1.h"
#include "storage/snapshot_session.h"
#include "storage/wal.h"
#include "utils/structured_log.h"

namespace nvecd::storage {

utils::Expected<void, utils::Error> WriteSnapshotWithLock(
    const std::string& filepath, const config::Config& config, events::EventStore& event_store,
    events::CoOccurrenceIndex& co_index, vectors::VectorStore& vector_store, const SnapshotStatistics* stats,
    const std::unordered_map<std::string, StoreStatistics>* store_stats, vectors::MetadataStore* metadata_store,
    WriteAheadLog* wal, uint64_t* captured_sequence, SnapshotResult* result) {
  const auto started_at = std::chrono::steady_clock::now();
  const auto start_time = static_cast<uint64_t>(std::time(nullptr));
  uint64_t wal_sequence = 0;
  // Fill the caller's result with the terminal status of this call.
  auto report = [&](const utils::Expected<void, utils::Error>& outcome) {
    if (result == nullptr) {
      return;
    }
    *result = SnapshotResult{};
    result->filepath = filepath;
    result->start_time = start_time;
    result->end_time = static_cast<uint64_t>(std::time(nullptr));
    result->wal_sequence = wal_sequence;
    if (!outcome) {
      result->status = SnapshotStatus::kFailed;
      result->error_message = outcome.error().message();
      return;
    }
    result->status = SnapshotStatus::kCompleted;
    std::error_code size_error;
    const auto size = std::filesystem::file_size(filepath, size_error);
    result->file_size = size_error ? 0 : static_cast<uint64_t>(size);
    result->duration_ms = static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - started_at).count());
  };

  if (captured_sequence != nullptr) {
    *captured_sequence = 0;
  }
  if (wal != nullptr) {
    auto preserved = PreserveRecoveryBase(filepath);
    if (!preserved) {
      report(preserved);
      return utils::MakeUnexpected(preserved.error());
    }
  }
  utils::LogStorageInfo("snapshot_lock", "Acquiring write locks as barrier for consistent snapshot");

  // Write lock barrier: drain all in-flight writes by acquiring exclusive
  // locks on all stores, then release them immediately. This ensures a
  // consistent point-in-time boundary.
  //
  // The caller holds a lock-mode save session, which refuses new writes for
  // the whole serialization.
  // WriteSnapshotV1 then serializes via const getters that acquire
  // shared (read) locks internally.
  {
    auto lock_es = event_store.AcquireWriteLock();
    auto lock_co = co_index.AcquireWriteLock();
    auto lock_vs = vector_store.AcquireWriteLock();
    // The metadata barrier must span the same interval as the other three, not
    // an inner scope of its own: a metadata write that lands after it is
    // released but before the WAL sequence is captured yields a snapshot whose
    // metadata section references a vector the vectors section does not carry,
    // which its own load-time reference check then rejects.
    std::unique_lock<std::shared_mutex> lock_ms;
    if (metadata_store != nullptr) {
      lock_ms = metadata_store->AcquireWriteLock();
    }
    // Capture the WAL sequence while the barrier is held: all in-flight writes
    // are drained and no new write can append, so the value equals the maximum
    // op contained in this snapshot. The caller truncates only up to this
    // sequence, so the WAL never drops a record the snapshot does not include.
    if (wal != nullptr) {
      wal_sequence = wal->CurrentSequence();
    }
    if (captured_sequence != nullptr) {
      *captured_sequence = wal_sequence;
    }
    // All writes drained. Release write locks.
  }

  utils::LogStorageInfo("snapshot_lock", "Write barrier complete, serializing snapshot");

  // Serialize stores — each const getter acquires its own read lock
  auto written = snapshot_v1::WriteSnapshotV1(filepath, config, event_store, co_index, vector_store, stats, store_stats,
                                              metadata_store);
  report(written);

  if (written) {
    utils::LogStorageInfo("snapshot_lock", "Lock-mode snapshot completed: " + filepath);
  } else {
    utils::LogStorageError("snapshot_lock", filepath, written.error().message());
  }

  return written;
}

}  // namespace nvecd::storage
