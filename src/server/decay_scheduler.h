/**
 * @file decay_scheduler.h
 * @brief Background co-occurrence decay schedule and sweep driver
 *
 * The decay schedule is anchored to the index's last decay time, which the
 * snapshot and the WAL persist, so a restart neither resets nor replays it.
 * One tick rule runs at Start() and on every tick: stamp the first decay time,
 * refuse an untrusted clock, or apply every missed interval as one decay of
 * alpha^n. A second worker reclaims sub-threshold entries in short slices.
 */

#pragma once

#include <atomic>
#include <cstdint>
#include <functional>

#include "events/co_occurrence_index.h"
#include "utils/error.h"
#include "utils/expected.h"
#include "utils/periodic_worker.h"

namespace nvecd::server {

/// Largest gap since the last decay a tick catches up on; a wider gap means the clock is not trusted.
inline constexpr uint64_t kMaxDecayCatchUpSec = 366ULL * 24 * 60 * 60;

/**
 * @brief Drives co-occurrence decay on a restart-stable schedule and the sweeper
 *
 * Every decay goes through the maintenance callback, which makes it durable
 * before applying it. The sweep keeps running when decay is disabled.
 *
 * Thread Safety:
 * - Start/Stop are not thread-safe (call from main thread only)
 * - The callback and SweepSlice run on the scheduler's worker threads
 */
class DecayScheduler {
 public:
  /// Persists and applies one decay of @p alpha stamped at @p decay_time_sec (Unix seconds).
  using MaintenanceCallback = std::function<utils::Expected<void, utils::Error>(double alpha, uint64_t decay_time_sec)>;

  /**
   * @brief Construct a DecayScheduler
   * @param co_index Co-occurrence index to decay and sweep (non-owning, must outlive this)
   * @param interval_sec Decay interval in seconds (<= 0 disables decay; the sweep still runs)
   * @param alpha Decay factor per interval (0.0 <= alpha <= 1.0; 0 clears the index)
   * @param callback Persists and applies each decay; must be non-empty
   * @param now_sec Current Unix seconds (empty = wall clock)
   * @param sweep_paused Sweep slices are skipped while this returns true (empty = never paused)
   */
  DecayScheduler(events::CoOccurrenceIndex* co_index, int interval_sec, double alpha, MaintenanceCallback callback,
                 std::function<uint64_t()> now_sec = {}, std::function<bool()> sweep_paused = {});

  // Non-copyable and non-movable
  DecayScheduler(const DecayScheduler&) = delete;
  DecayScheduler& operator=(const DecayScheduler&) = delete;
  DecayScheduler(DecayScheduler&&) = delete;
  DecayScheduler& operator=(DecayScheduler&&) = delete;

  ~DecayScheduler();

  /**
   * @brief Start the scheduler
   *
   * Starts the sweep worker. When decay is enabled, runs one decay tick on the
   * calling thread, then schedules the next tick from the last decay time.
   */
  void Start();

  /// @brief Stop both workers, waking them instead of waiting out their periods
  void Stop();

  /**
   * @brief Turn decay ticks off or back on; the sweep keeps running either way
   *
   * Callable from any thread. Turning decay back on runs nothing at once: the
   * next tick comes at its regular time and follows the usual catch-up rule.
   */
  void SetDecayEnabled(bool enabled) { decay_enabled_.store(enabled, std::memory_order_release); }

  /// @brief Whether Start() started the workers and Stop() has not stopped them
  bool IsRunning() const { return running_; }

  /// Seconds until the next decay tick as computed at Start(); test observation point.
  uint64_t FirstDelaySecForTest() const;

 private:
  /// @brief Apply the tick rule once: stamp, refuse an untrusted clock, or catch up
  void RunDecayTick();

  /// @brief Seconds from now until the interval after the last decay, within [1, interval]
  uint64_t NextDelaySec() const;

  /// @brief One bounded sweep slice unless paused
  void RunSweepTick();

  uint64_t NowSec() const;

  events::CoOccurrenceIndex* co_index_;
  int interval_sec_;
  double alpha_;
  MaintenanceCallback callback_;
  std::function<uint64_t()> now_sec_;
  std::function<bool()> sweep_paused_;

  std::atomic<bool> running_{false};
  std::atomic<bool> decay_enabled_{true};
  uint64_t first_delay_sec_ = 0;
  utils::PeriodicWorker decay_worker_;
  utils::PeriodicWorker sweep_worker_;
};

}  // namespace nvecd::server
