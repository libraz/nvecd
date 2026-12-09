/**
 * @file http_task_queue.h
 * @brief httplib task queue that keeps a busy-worker gauge current
 */

#pragma once

#include <atomic>
#include <cstdint>
#include <exception>
#include <functional>
#include <utility>

#include "server/httplib_compat.h"
#include "utils/structured_log.h"

namespace nvecd::server {

/**
 * @brief httplib::ThreadPool behind a gauge of the jobs it is running
 *
 * A job that throws is logged and dropped, as nvecd's own ThreadPool does:
 * httplib's pool calls jobs without a catch, so an escaping exception would
 * end the process.
 */
class HttpTaskQueue final : public httplib::TaskQueue {
 public:
  /// Starts @p threads workers that grow to @p max_threads; @p busy counts running jobs.
  HttpTaskQueue(size_t threads, size_t max_threads, std::atomic<uint64_t>& busy)
      : pool_(threads, max_threads, 0), busy_(busy) {}

  bool enqueue(std::function<void()> job) override {
    return pool_.enqueue([this, job = std::move(job)]() {
      busy_.fetch_add(1, std::memory_order_relaxed);
      try {
        job();
      } catch (const std::exception& e) {
        utils::StructuredLog()
            .Event(utils::kLogServerError)
            .Type(utils::kLogException)
            .Field(utils::kLogFieldError, e.what())
            .Error();
      } catch (...) {
        utils::StructuredLog()
            .Event(utils::kLogServerError)
            .Type(utils::kLogException)
            .Field(utils::kLogFieldError, "unknown exception")
            .Error();
      }
      busy_.fetch_sub(1, std::memory_order_relaxed);
    });
  }

  void shutdown() override { pool_.shutdown(); }

 private:
  httplib::ThreadPool pool_;
  std::atomic<uint64_t>& busy_;
};

}  // namespace nvecd::server
