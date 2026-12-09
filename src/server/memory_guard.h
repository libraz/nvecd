/**
 * @file memory_guard.h
 * @brief Process RSS watchdog that raises a "memory limited" flag with hysteresis
 *
 * Once per second the guard samples RSS against a runtime-adjustable limit. The flag is set
 * at rss >= limit and cleared at rss <= 95% of the limit; in between it keeps its value.
 * While the flag is set the guard also asks the allocator to return free pages. The guard is
 * the only writer of the flag; limit 0 disables it. It never reads configuration.
 */

#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <mutex>
#include <optional>

#include "utils/periodic_worker.h"

namespace nvecd::server {

/**
 * @brief Periodically compares process RSS with a byte limit and publishes the result.
 */
class MemoryGuard {
 public:
  /// Returns current RSS in bytes, or std::nullopt when sampling failed.
  using Sampler = std::function<std::optional<uint64_t>()>;
  /// Asks the allocator to release free memory back to the OS.
  using Trimmer = std::function<void()>;

  /// Evaluation period.
  static constexpr std::chrono::milliseconds kSamplePeriod{1000};
  /// While limited, the trimmer runs on the setting tick and then on every Nth tick after it.
  static constexpr uint32_t kTrimEveryTicks = 30;
  /// The flag clears once RSS falls to this percentage of the limit.
  static constexpr uint64_t kClearPercent = 95;

  /**
   * @brief Construct a guard (limit starts at 0, i.e. disabled)
   * @param limited_flag Flag stored by the guard; must outlive it
   * @param sampler RSS source; empty selects utils::GetProcessMemoryInfo()
   * @param trimmer Allocator trim hook; empty selects malloc_trim(0) on glibc, else a no-op
   */
  explicit MemoryGuard(std::atomic<bool>* limited_flag, Sampler sampler = {}, Trimmer trimmer = {});

  /// Calls Stop().
  ~MemoryGuard();

  MemoryGuard(const MemoryGuard&) = delete;
  MemoryGuard& operator=(const MemoryGuard&) = delete;
  MemoryGuard(MemoryGuard&&) = delete;
  MemoryGuard& operator=(MemoryGuard&&) = delete;

  /**
   * @brief Set the RSS limit; takes effect at the next evaluation. Thread-safe.
   * @param bytes Limit in bytes; 0 disables the guard
   */
  void SetLimitBytes(uint64_t bytes);

  /// Start the periodic worker; the first evaluation runs immediately. No-op while running.
  void Start();

  /// Join the worker. Idempotent; leaves the flag as it is.
  void Stop();

  /// Run exactly one evaluation synchronously.
  void TickForTest();

 private:
  void Evaluate();

  std::atomic<bool>* limited_flag_;
  Sampler sampler_;
  Trimmer trimmer_;
  std::atomic<uint64_t> limit_bytes_{0};

  std::mutex eval_mutex_;
  uint32_t ticks_since_trim_ = 0;  // guarded by eval_mutex_; counts limited ticks after the last trim

  bool running_ = false;  // Start and Stop come from the owning thread only
  utils::PeriodicWorker worker_;
};

}  // namespace nvecd::server
