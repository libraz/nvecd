/**
 * @file periodic_worker.h
 * @brief Background thread that runs a callback at a fixed period
 */

#pragma once

#include <chrono>
#include <condition_variable>
#include <functional>
#include <mutex>
#include <thread>
#include <utility>

namespace nvecd::utils {

/**
 * @brief Runs a tick callback every period on its own thread.
 *
 * The first tick fires first_delay after Start() (one period by default),
 * later ticks one period apart. Stop() wakes the thread through a condition
 * variable, so it returns as soon as a running tick finishes rather than after
 * the remaining period.
 *
 * Start/Stop are not thread-safe against each other, and Stop() must not be
 * called from inside the tick.
 */
class PeriodicWorker {
 public:
  using Tick = std::function<void()>;

  PeriodicWorker() = default;
  ~PeriodicWorker() { Stop(); }

  PeriodicWorker(const PeriodicWorker&) = delete;
  PeriodicWorker& operator=(const PeriodicWorker&) = delete;
  PeriodicWorker(PeriodicWorker&&) = delete;
  PeriodicWorker& operator=(PeriodicWorker&&) = delete;

  /// Start the thread with the first tick one period away; a no-op while already started.
  void Start(std::chrono::milliseconds period, Tick tick) { Start(period, std::move(tick), period); }

  /// Start the thread with the first tick @p first_delay away; a no-op while already started.
  void Start(std::chrono::milliseconds period, Tick tick, std::chrono::milliseconds first_delay) {
    if (thread_.joinable()) {
      return;
    }
    stop_requested_ = false;
    thread_ = std::thread([this, period, first_delay, tick = std::move(tick)]() { Run(period, first_delay, tick); });
  }

  /// Wake the thread and join it; a no-op when not started.
  void Stop() {
    {
      std::lock_guard lock(mutex_);
      stop_requested_ = true;
    }
    cv_.notify_all();
    if (thread_.joinable()) {
      thread_.join();
    }
  }

 private:
  void Run(std::chrono::milliseconds period, std::chrono::milliseconds first_delay, const Tick& tick) {
    std::unique_lock lock(mutex_);
    auto delay = first_delay;
    while (!cv_.wait_for(lock, delay, [this]() { return stop_requested_; })) {
      lock.unlock();
      tick();
      lock.lock();
      delay = period;
    }
  }

  std::mutex mutex_;
  std::condition_variable cv_;
  bool stop_requested_ = false;
  std::thread thread_;
};

}  // namespace nvecd::utils
