/**
 * @file snapshot_scheduler.h
 * @brief Background snapshot scheduler for periodic auto-snapshots
 */

#pragma once

#include <atomic>
#include <chrono>
#include <memory>
#include <string>

#include "config/config.h"
#include "server/server_types.h"
#include "utils/periodic_worker.h"

namespace nvecd::server {

/// Name pieces of automatic snapshot files.
inline constexpr const char* kAutoSnapshotPrefix = "auto_";
inline constexpr const char* kSnapshotExtension = ".nvec";

/**
 * @brief Remove snapshot temporaries whose writing process no longer exists
 *
 * A temporary is named ".<snapshot>.tmp.<pid>.<n>" and can only be published by
 * the process that created it, so one left behind by a process that is gone can
 * never complete. Destructors reclaim temporaries on every orderly exit; a
 * parent that is killed outright runs none, which makes the startup call the
 * only path that recovers its files. Safe to call when @p dir does not exist.
 *
 * @param dir Snapshot directory to scan
 * @param own_pid_is_abandoned Whether a temporary carrying this process's PID
 *        is reclaimable; true only before this process has started a writer,
 *        when such a file belongs to a previous run that reused the PID
 */
void ReclaimAbandonedTemporaries(const std::string& dir, bool own_pid_is_abandoned);

/**
 * @brief Background snapshot scheduler
 *
 * Periodically creates fork-based snapshots and cleans up old files
 * based on the configured retention policy.
 *
 * Key responsibilities:
 * - Periodic snapshot creation via ForkSnapshotWriter
 * - Cleanup of old auto-snapshot files
 * - Mutual exclusion with manual DUMP SAVE and DUMP LOAD through the snapshot coordinator
 *
 * Thread Safety:
 * - Start/Stop are not thread-safe (call from main thread only)
 * - Internal operations are thread-safe
 */
class SnapshotScheduler {
 public:
  /**
   * @brief Construct a SnapshotScheduler
   * @param config Snapshot configuration (interval, retain, dir)
   * @param ctx Handler context whose stores, fork writer and write gates every
   *            snapshot is taken through (non-owning, must outlive the scheduler)
   */
  SnapshotScheduler(config::SnapshotConfig config, HandlerContext& ctx);

  // Non-copyable and non-movable
  SnapshotScheduler(const SnapshotScheduler&) = delete;
  SnapshotScheduler& operator=(const SnapshotScheduler&) = delete;
  SnapshotScheduler(SnapshotScheduler&&) = delete;
  SnapshotScheduler& operator=(SnapshotScheduler&&) = delete;

  ~SnapshotScheduler();

  /**
   * @brief Start the scheduler
   *
   * If interval_sec <= 0, logs "disabled" and returns without starting.
   * Otherwise, launches the background scheduler thread.
   */
  void Start();

  /**
   * @brief Stop the scheduler
   *
   * Sets running_ to false, wakes and joins the scheduler thread, then drains
   * a finished snapshot session.
   */
  void Stop();

  /**
   * @brief Check if scheduler is running
   * @return true if the scheduler thread is active
   */
  bool IsRunning() const { return running_; }

  /**
   * @brief File name of an auto-snapshot taken at @p now: `auto_%Y%m%d_%H%M%S.nvec` in local time
   *
   * Retention manages exactly the `.nvec` files with the `auto_` prefix, so a
   * snapshot written under this name is kept and pruned like a scheduled one.
   */
  static std::string AutoSnapshotFileName(std::chrono::system_clock::time_point now);

 private:
  /**
   * @brief One scheduler tick (runs on the worker thread every second)
   *
   * Publishes a finished snapshot session, then takes a snapshot when the
   * interval has elapsed.
   */
  void Tick();

  /**
   * @brief Publish the outcome of a finished fork session and clean up after it
   *
   * A cleanup refused by a running save or load is retried on the next tick.
   */
  void CheckFinishedSnapshot();

  /**
   * @brief Take a snapshot using ForkSnapshotWriter
   *
   * Generates a timestamped filename and starts a background fork save through
   * the same gated capture routine as DUMP SAVE.
   *
   * @return false when another snapshot session refused the attempt, so the
   *         next tick retries instead of waiting a whole interval
   */
  bool TakeSnapshot();

  /**
   * @brief Clean up old auto-snapshots based on retention policy
   *
   * Ranks auto_*.nvec files newest first and keeps the first `retain` that are
   * recovery bases (with the WAL enabled, those whose sidecar validates);
   * every other auto-snapshot is deleted with its sidecar.
   *
   * @return false when another snapshot session refused the pass
   */
  bool CleanupOldSnapshots();

  config::SnapshotConfig config_;
  HandlerContext& ctx_;

  std::atomic<bool> running_{false};
  std::chrono::steady_clock::time_point next_save_time_;  // Worker thread only
  bool cleanup_pending_ = false;                          // Worker thread only
  utils::PeriodicWorker worker_;
};

}  // namespace nvecd::server
