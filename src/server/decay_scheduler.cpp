/**
 * @file decay_scheduler.cpp
 * @brief Implementation of DecayScheduler
 */

#include "server/decay_scheduler.h"

#include <chrono>
#include <cmath>
#include <utility>

#include "utils/structured_log.h"

namespace nvecd::server {

namespace {
/// Sweep slices run 2 ms out of every 200 ms (1% duty).
constexpr std::chrono::milliseconds kSweepPeriod{200};
constexpr std::chrono::microseconds kSweepBudget{2000};
}  // namespace

DecayScheduler::DecayScheduler(events::CoOccurrenceIndex* co_index, int interval_sec, double alpha,
                               MaintenanceCallback callback, std::function<uint64_t()> now_sec,
                               std::function<bool()> sweep_paused)
    : co_index_(co_index),
      interval_sec_(interval_sec),
      alpha_(alpha),
      callback_(std::move(callback)),
      now_sec_(std::move(now_sec)),
      sweep_paused_(std::move(sweep_paused)) {}

DecayScheduler::~DecayScheduler() {
  Stop();
}

void DecayScheduler::Start() {
  if (running_) {
    utils::StructuredLog()
        .Event(utils::kLogServerWarning)
        .Component(utils::kLogComponentDecayScheduler)
        .Type(utils::kLogAlreadyRunning)
        .Warn();
    return;
  }

  if (co_index_ == nullptr) {
    utils::StructuredLog()
        .Event(utils::kLogComponentDisabled)
        .Component(utils::kLogComponentDecayScheduler)
        .Reason(utils::kLogReasonCooccurrenceIndexNotAvailable)
        .Info();
    return;
  }

  running_ = true;
  sweep_worker_.Start(kSweepPeriod, [this]() { RunSweepTick(); });

  if (interval_sec_ <= 0) {
    utils::StructuredLog()
        .Event(utils::kLogComponentDisabled)
        .Component(utils::kLogComponentDecayScheduler)
        .Reason(utils::kLogReasonDecayIntervalSecZero)
        .Info();
    return;
  }

  RunDecayTick();
  first_delay_sec_ = NextDelaySec();
  utils::StructuredLog()
      .Event(utils::kLogComponentStarted)
      .Component(utils::kLogComponentDecayScheduler)
      .Field(utils::kLogFieldDecayIntervalSec, static_cast<uint64_t>(interval_sec_))
      .Field(utils::kLogFieldAlpha, alpha_)
      .Field(utils::kLogFieldFirstDelaySec, first_delay_sec_)
      .Info();
  decay_worker_.Start(
      std::chrono::seconds(interval_sec_), [this]() { RunDecayTick(); }, std::chrono::seconds(first_delay_sec_));
}

void DecayScheduler::Stop() {
  if (!running_) {
    return;
  }

  running_ = false;

  decay_worker_.Stop();
  sweep_worker_.Stop();

  utils::StructuredLog().Event(utils::kLogComponentStopped).Component(utils::kLogComponentDecayScheduler).Info();
}

uint64_t DecayScheduler::FirstDelaySecForTest() const {
  return first_delay_sec_;
}

uint64_t DecayScheduler::NowSec() const {
  if (now_sec_) {
    return now_sec_();
  }
  const auto since_epoch = std::chrono::system_clock::now().time_since_epoch();
  return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::seconds>(since_epoch).count());
}

void DecayScheduler::RunDecayTick() {
  if (!decay_enabled_.load(std::memory_order_acquire)) {
    return;
  }
  const uint64_t now = NowSec();
  const uint64_t last = co_index_->GetLastDecayTime();
  double alpha = 1.0;
  uint64_t decay_time = now;

  if (last != 0) {
    if (now < last || now - last > kMaxDecayCatchUpSec) {
      // Retried on the next tick; last_decay_time is left as it is.
      utils::StructuredLog()
          .Event(utils::kLogDecayClockUntrusted)
          .Field(utils::kLogFieldNow, now)
          .Field(utils::kLogFieldLast, last)
          .Error();
      return;
    }
    const auto interval = static_cast<uint64_t>(interval_sec_);
    const uint64_t missed = (now - last) / interval;
    if (missed == 0) {
      return;
    }
    alpha = std::pow(alpha_, static_cast<double>(missed));
    decay_time = last + missed * interval;
  }

  auto maintained = callback_(alpha, decay_time);
  if (!maintained) {
    utils::StructuredLog()
        .Event(utils::kLogDecayMaintenanceFailed)
        .Field(utils::kLogFieldError, maintained.error().message())
        .Error();
  }
}

uint64_t DecayScheduler::NextDelaySec() const {
  const auto interval = static_cast<uint64_t>(interval_sec_);
  const uint64_t now = NowSec();
  const uint64_t last = co_index_->GetLastDecayTime();
  if (last == 0 || now < last || now - last > kMaxDecayCatchUpSec) {
    return interval;
  }
  const uint64_t elapsed = now - last;
  return elapsed >= interval ? 1 : interval - elapsed;
}

void DecayScheduler::RunSweepTick() {
  if (sweep_paused_ && sweep_paused_()) {
    return;
  }
  co_index_->SweepSlice(kSweepBudget);
}

}  // namespace nvecd::server
