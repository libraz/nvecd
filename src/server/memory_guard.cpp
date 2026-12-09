/**
 * @file memory_guard.cpp
 * @brief MemoryGuard implementation
 */

#include "server/memory_guard.h"

#include <chrono>
#include <utility>

#include "utils/memory_utils.h"
#include "utils/structured_log.h"

#if defined(__GLIBC__)
#include <malloc.h>
#endif

namespace nvecd::server {

namespace {

std::optional<uint64_t> DefaultSample() {
  auto info = utils::GetProcessMemoryInfo();
  if (!info) {
    return std::nullopt;
  }
  return info->rss_bytes;
}

void DefaultTrim() {
#if defined(__GLIBC__)
  malloc_trim(0);
#endif
}

}  // namespace

MemoryGuard::MemoryGuard(std::atomic<bool>* limited_flag, Sampler sampler, Trimmer trimmer)
    : limited_flag_(limited_flag), sampler_(std::move(sampler)), trimmer_(std::move(trimmer)) {
  if (!sampler_) {
    sampler_ = DefaultSample;
  }
  if (!trimmer_) {
    trimmer_ = DefaultTrim;
  }
}

MemoryGuard::~MemoryGuard() {
  Stop();
}

void MemoryGuard::SetLimitBytes(uint64_t bytes) {
  limit_bytes_.store(bytes, std::memory_order_relaxed);
}

void MemoryGuard::Start() {
  if (running_) {
    return;
  }
  running_ = true;
  worker_.Start(kSamplePeriod, [this]() { Evaluate(); }, std::chrono::milliseconds(0));
  utils::StructuredLog().Event(utils::kLogComponentStarted).Component(utils::kLogComponentMemoryLimit).Info();
}

void MemoryGuard::Stop() {
  if (!running_) {
    return;
  }
  running_ = false;
  worker_.Stop();
  utils::StructuredLog().Event(utils::kLogComponentStopped).Component(utils::kLogComponentMemoryLimit).Info();
}

void MemoryGuard::TickForTest() {
  Evaluate();
}

void MemoryGuard::Evaluate() {
  std::lock_guard lock(eval_mutex_);

  const uint64_t limit = limit_bytes_.load(std::memory_order_relaxed);
  if (limit == 0) {
    limited_flag_->store(false, std::memory_order_release);
    ticks_since_trim_ = 0;
    return;
  }

  const std::optional<uint64_t> rss = sampler_();
  if (!rss) {
    return;
  }

  const bool limited = limited_flag_->load(std::memory_order_relaxed);
  if (!limited) {
    if (*rss < limit) {
      return;
    }
    limited_flag_->store(true, std::memory_order_release);
    ticks_since_trim_ = 0;
    trimmer_();
    return;
  }

  // Hysteresis: clear only at or below kClearPercent of the limit.
  if (*rss * 100 <= limit * kClearPercent) {
    limited_flag_->store(false, std::memory_order_release);
    ticks_since_trim_ = 0;
    return;
  }

  if (++ticks_since_trim_ >= kTrimEveryTicks) {
    ticks_since_trim_ = 0;
    trimmer_();
  }
}

}  // namespace nvecd::server
