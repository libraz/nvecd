/**
 * @file thread_pool.cpp
 * @brief Thread pool implementation
 */

#include "thread_pool.h"

#include <chrono>

#include "utils/structured_log.h"

namespace nvecd::server {

namespace {

void AddTo(std::atomic<uint64_t>* gauge, uint64_t amount) {
  if (gauge != nullptr) {
    gauge->fetch_add(amount, std::memory_order_relaxed);
  }
}

void SubtractFrom(std::atomic<uint64_t>* gauge, uint64_t amount) {
  if (gauge != nullptr) {
    gauge->fetch_sub(amount, std::memory_order_relaxed);
  }
}

}  // namespace

ThreadPool::ThreadPool(size_t num_threads, size_t queue_size, ThreadPoolGauges gauges)
    : state_(std::make_shared<State>()) {
  state_->max_queue_size = queue_size;
  state_->gauges = gauges;
  // Default to CPU count if not specified
  if (num_threads == 0) {
    num_threads = std::thread::hardware_concurrency();
    if (num_threads == 0) {
      num_threads = 4;  // Fallback
    }
  }

  utils::StructuredLog started;
  started.Event(utils::kLogComponentStarted)
      .Component(utils::kLogComponentThreadPool)
      .Field(utils::kLogFieldThreadPoolSize, static_cast<uint64_t>(num_threads));
  if (queue_size > 0) {  // 0 is an unbounded queue
    started.Field(utils::kLogFieldQueueSize, static_cast<uint64_t>(queue_size));
  }
  started.Info();

  // Start worker threads
  workers_.reserve(num_threads);
  for (size_t i = 0; i < num_threads; ++i) {
    workers_.emplace_back(&ThreadPool::WorkerThread, state_);
  }
}

ThreadPool::~ThreadPool() {
  Shutdown();
}

bool ThreadPool::Submit(Task task) {
  if (!task) {
    return false;
  }

  {
    std::unique_lock<std::mutex> lock(state_->queue_mutex);

    // Check if shutting down
    if (state_->shutdown) {
      return false;
    }

    // Check queue size limit
    if (state_->max_queue_size > 0 && state_->tasks.size() >= state_->max_queue_size) {
      return false;  // Queue is full
    }

    // Add task to queue
    state_->tasks.push(std::move(task));
    AddTo(state_->gauges.queued, 1);
  }

  // Notify one worker
  state_->condition.notify_one();
  return true;
}

size_t ThreadPool::GetQueueSize() const {
  std::scoped_lock lock(state_->queue_mutex);
  return state_->tasks.size();
}

bool ThreadPool::IsShutdown() const {
  return state_->shutdown.load();
}

void ThreadPool::Shutdown(uint32_t timeout_ms) {
  std::scoped_lock lifecycle_lock(shutdown_mutex_);

  bool first_shutdown = false;
  {
    // Publish under the queue lock so a worker that just evaluated its wait
    // predicate cannot miss the notification below.
    std::scoped_lock lock(state_->queue_mutex);
    first_shutdown = !state_->shutdown.exchange(true);
  }

  // Wake up all workers
  state_->condition.notify_all();

  if (timeout_ms > 0) {
    std::unique_lock<std::mutex> lock(state_->queue_mutex);
    const bool drained = state_->idle_condition.wait_for(lock, std::chrono::milliseconds(timeout_ms), [this] {
      return state_->tasks.empty() && state_->active_workers.load() == 0;
    });
    if (!drained) {
      // Discard work that has not started so the join below cannot be extended
      // indefinitely by the backlog. A task already running is still waited
      // for: it may reference state the caller destroys once Shutdown returns.
      const size_t queued = state_->tasks.size();
      while (!state_->tasks.empty()) {
        state_->tasks.pop();
      }
      SubtractFrom(state_->gauges.queued, queued);
      lock.unlock();
      state_->condition.notify_all();

      nvecd::utils::StructuredLog()
          .Event(utils::kLogServerWarning)
          .Operation(utils::kLogOpThreadPoolShutdown)
          .Type(utils::kLogTimeoutReached)
          .Field(utils::kLogFieldDiscardedTasks, static_cast<uint64_t>(queued))
          .Field(utils::kLogFieldActiveWorkers, static_cast<uint64_t>(state_->active_workers.load()))
          .Warn();
    }
  }

  // Joining is the only exit. Detaching would let a worker keep running against
  // state the caller frees immediately after this returns.
  for (auto& worker : workers_) {
    if (worker.joinable()) {
      worker.join();
    }
  }
  // The destructor shuts down again after an explicit Shutdown(); the pool stops once.
  if (first_shutdown) {
    utils::StructuredLog().Event(utils::kLogComponentStopped).Component(utils::kLogComponentThreadPool).Info();
  }
}

void ThreadPool::WorkerThread(std::shared_ptr<State> state) {
  while (true) {
    Task task;

    {
      std::unique_lock<std::mutex> lock(state->queue_mutex);

      // Wait for task or shutdown
      state->condition.wait(lock, [&state] { return state->shutdown || !state->tasks.empty(); });

      // Exit if shutting down and no more tasks
      if (state->shutdown && state->tasks.empty()) {
        return;
      }

      // The wait predicate and the exit check above leave the queue non-empty.
      state->active_workers++;  // Increment while holding lock to prevent premature shutdown detection
      task = std::move(state->tasks.front());
      state->tasks.pop();
      SubtractFrom(state->gauges.queued, 1);
      AddTo(state->gauges.busy, 1);
    }

    // Execute task (outside lock); Submit() never queues an empty task.
    try {
      task();
    } catch (const std::exception& e) {
      nvecd::utils::StructuredLog()
          .Event(utils::kLogServerError)
          .Type(utils::kLogException)
          .Field(utils::kLogFieldError, e.what())
          .Error();
    } catch (...) {
      nvecd::utils::StructuredLog()
          .Event(utils::kLogServerError)
          .Type(utils::kLogException)
          .Field(utils::kLogFieldError, "unknown exception")
          .Error();
    }
    SubtractFrom(state->gauges.busy, 1);
    state->active_workers--;  // Decrement after task completes
    state->idle_condition.notify_all();
  }
}

}  // namespace nvecd::server
