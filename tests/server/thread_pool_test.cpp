/**
 * @file thread_pool_test.cpp
 * @brief Unit tests for ThreadPool
 */

#include "server/thread_pool.h"

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <thread>
#include <vector>

namespace nvecd::server {

class ThreadPoolTest : public ::testing::Test {
 protected:
  void SetUp() override {
    // Nothing to do
  }

  void TearDown() override {
    // Nothing to do
  }
};

TEST_F(ThreadPoolTest, Construction) {
  // Default construction (CPU count threads)
  ThreadPool pool1;
  EXPECT_GT(pool1.GetThreadCount(), 0);
  EXPECT_FALSE(pool1.IsShutdown());

  // Explicit thread count
  ThreadPool pool2(4);
  EXPECT_EQ(pool2.GetThreadCount(), 4);
  EXPECT_FALSE(pool2.IsShutdown());

  // Explicit thread count with queue size
  ThreadPool pool3(2, 100);
  EXPECT_EQ(pool3.GetThreadCount(), 2);
  EXPECT_FALSE(pool3.IsShutdown());
}

TEST_F(ThreadPoolTest, SubmitAndExecute) {
  ThreadPool pool(2);
  std::atomic<int> counter{0};

  // Submit a simple task
  bool submitted = pool.Submit([&counter]() { counter++; });

  EXPECT_TRUE(submitted);

  // Wait for task to complete
  std::this_thread::sleep_for(std::chrono::milliseconds(100));
  EXPECT_EQ(counter, 1);
}

TEST_F(ThreadPoolTest, RejectsEmptyTasksWithoutChangingActiveWorkerAccounting) {
  ThreadPool pool(1);
  EXPECT_FALSE(pool.Submit({}));
  EXPECT_EQ(pool.GetQueueSize(), 0U);
  EXPECT_EQ(pool.GetActiveWorkerCount(), 0U);

  std::atomic<bool> started{false};
  std::atomic<bool> release{false};
  ASSERT_TRUE(pool.Submit([&started, &release]() {
    started.store(true, std::memory_order_release);
    while (!release.load(std::memory_order_acquire)) {
      std::this_thread::yield();
    }
  }));
  while (!started.load(std::memory_order_acquire)) {
    std::this_thread::yield();
  }
  EXPECT_EQ(pool.GetActiveWorkerCount(), 1U);

  release.store(true, std::memory_order_release);
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(1);
  while (pool.GetActiveWorkerCount() != 0U && std::chrono::steady_clock::now() < deadline) {
    std::this_thread::yield();
  }
  EXPECT_EQ(pool.GetActiveWorkerCount(), 0U);
  pool.Shutdown(500);
  EXPECT_EQ(pool.GetActiveWorkerCount(), 0U);
}

TEST_F(ThreadPoolTest, MultipleTasks) {
  ThreadPool pool(4);
  std::atomic<int> counter{0};
  const int num_tasks = 100;

  // Submit multiple tasks
  for (int i = 0; i < num_tasks; ++i) {
    bool submitted = pool.Submit([&counter]() { counter.fetch_add(1); });
    EXPECT_TRUE(submitted);
  }

  // Wait for all tasks to complete
  std::this_thread::sleep_for(std::chrono::milliseconds(500));
  EXPECT_EQ(counter, num_tasks);
}

TEST_F(ThreadPoolTest, QueueSize) {
  ThreadPool pool(2, 0);  // Unbounded queue
  EXPECT_EQ(pool.GetQueueSize(), 0);

  std::atomic<bool> start_execution{false};
  std::atomic<int> tasks_completed{0};
  std::atomic<int> tasks_started{0};

  // Submit tasks that will block
  for (int i = 0; i < 5; ++i) {
    pool.Submit([&start_execution, &tasks_completed, &tasks_started]() {
      tasks_started++;
      while (!start_execution.load()) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
      }
      tasks_completed++;
    });
  }

  // Wait until both workers are running a blocked task
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
  while (tasks_started.load() < 2 && std::chrono::steady_clock::now() < deadline) {
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  ASSERT_EQ(tasks_started.load(), 2) << "workers never started";

  // 5 tasks - 2 executing = 3 in queue
  EXPECT_EQ(pool.GetQueueSize(), 3U);

  // Allow tasks to complete
  start_execution = true;
  while (tasks_completed.load() < 5 && std::chrono::steady_clock::now() < deadline) {
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  EXPECT_EQ(tasks_completed, 5);
  EXPECT_EQ(pool.GetQueueSize(), 0U);
}

TEST_F(ThreadPoolTest, BoundedQueue) {
  ThreadPool pool(2, 5);  // 2 threads, queue size 5

  std::atomic<bool> start_execution{false};
  std::atomic<int> tasks_completed{0};
  int successful_submissions = 0;

  // Try to submit more tasks than queue size + thread count
  for (int i = 0; i < 10; ++i) {
    bool submitted = pool.Submit([&start_execution, &tasks_completed]() {
      while (!start_execution.load()) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
      }
      tasks_completed++;
    });
    if (submitted) {
      successful_submissions++;
    }
  }

  // Should only accept 7 tasks (2 executing + 5 in queue)
  EXPECT_LE(successful_submissions, 7);

  // Allow tasks to complete
  start_execution = true;
  std::this_thread::sleep_for(std::chrono::milliseconds(200));
  EXPECT_EQ(tasks_completed, successful_submissions);
}

TEST_F(ThreadPoolTest, QueueFullRejectsTasks) {
  ThreadPool pool(1, 2);  // 1 thread, queue size 2

  std::atomic<bool> start_execution{false};
  std::atomic<int> tasks_started{0};
  int successful_submissions = 0;

  // Try to submit more tasks than capacity (1 executing + 2 in queue = 3 total)
  for (int i = 0; i < 5; ++i) {
    bool submitted = pool.Submit([&start_execution, &tasks_started]() {
      tasks_started++;
      while (!start_execution.load()) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
      }
    });
    if (submitted) {
      successful_submissions++;
    }
  }

  // Should only accept 3 tasks (1 executing + 2 in queue)
  EXPECT_LE(successful_submissions, 3);
  EXPECT_GE(successful_submissions, 1);  // At least 1 should be accepted

  // Clean up
  start_execution = true;
  std::this_thread::sleep_for(std::chrono::milliseconds(100));

  // Verify that only accepted tasks executed
  EXPECT_EQ(tasks_started, successful_submissions);
}

TEST_F(ThreadPoolTest, Shutdown) {
  ThreadPool pool(2);
  std::atomic<int> counter{0};

  // Submit some tasks
  for (int i = 0; i < 5; ++i) {
    pool.Submit([&counter]() {
      std::this_thread::sleep_for(std::chrono::milliseconds(50));
      counter++;
    });
  }

  EXPECT_FALSE(pool.IsShutdown());

  // Shutdown and wait for tasks to complete
  pool.Shutdown();
  EXPECT_TRUE(pool.IsShutdown());

  // All tasks should have completed
  EXPECT_EQ(counter, 5);
}

TEST_F(ThreadPoolTest, ShutdownRejectsTasks) {
  ThreadPool pool(2);
  std::atomic<int> counter{0};

  // Submit a task
  bool sub1 = pool.Submit([&counter]() { counter++; });
  EXPECT_TRUE(sub1);

  // Shutdown
  pool.Shutdown();

  // Try to submit after shutdown
  bool sub2 = pool.Submit([&counter]() { counter++; });
  EXPECT_FALSE(sub2);

  // Wait and verify only first task executed
  std::this_thread::sleep_for(std::chrono::milliseconds(100));
  EXPECT_EQ(counter, 1);
}

TEST_F(ThreadPoolTest, ShutdownTimeoutDiscardsQueuedTasksButStillJoinsTheRunningOne) {
  ThreadPool pool(1);
  std::atomic<bool> started{false};
  std::atomic<bool> allow_exit{false};
  std::atomic<bool> running_task_finished{false};
  std::atomic<int> queued_task_runs{0};

  ASSERT_TRUE(pool.Submit([&started, &allow_exit, &running_task_finished]() {
    started = true;
    while (!allow_exit.load()) {
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    running_task_finished = true;
  }));
  while (!started.load()) {
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  for (int i = 0; i < 3; ++i) {
    ASSERT_TRUE(pool.Submit([&queued_task_runs]() { queued_task_runs.fetch_add(1); }));
  }

  // Release the running task well after the shutdown deadline so the discard of
  // the queued work is observed first.
  std::thread releaser([&allow_exit]() {
    std::this_thread::sleep_for(std::chrono::milliseconds(150));
    allow_exit = true;
  });

  pool.Shutdown(25);

  // Shutdown never returns while a worker is still executing: tasks may
  // reference state the caller destroys the moment this call returns.
  EXPECT_TRUE(running_task_finished.load());
  // Work that had not started yet is dropped rather than extending the wait.
  EXPECT_EQ(queued_task_runs.load(), 0);

  releaser.join();
}

TEST_F(ThreadPoolTest, DestructorWaitsForTasks) {
  std::atomic<int> counter{0};

  {
    ThreadPool pool(2);

    // Submit tasks
    for (int i = 0; i < 10; ++i) {
      pool.Submit([&counter]() {
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        counter++;
      });
    }

    // Destructor should wait for all tasks
  }

  // After destructor, all tasks should be complete
  EXPECT_EQ(counter, 10);
}

TEST_F(ThreadPoolTest, ConcurrentSubmissions) {
  ThreadPool pool(4);
  std::atomic<int> counter{0};
  const int num_threads = 10;
  const int tasks_per_thread = 100;

  std::vector<std::thread> submitters;
  for (int i = 0; i < num_threads; ++i) {
    submitters.emplace_back([&pool, &counter]() {
      for (int j = 0; j < tasks_per_thread; ++j) {
        pool.Submit([&counter]() { counter.fetch_add(1); });
      }
    });
  }

  // Wait for all submitters to finish
  for (auto& t : submitters) {
    t.join();
  }

  // Wait for all tasks to execute
  pool.Shutdown();

  EXPECT_EQ(counter, num_threads * tasks_per_thread);
}

TEST_F(ThreadPoolTest, ExceptionHandling) {
  ThreadPool pool(2);
  std::atomic<int> counter{0};

  // Submit a task that throws
  pool.Submit([]() { throw std::runtime_error("Test exception"); });

  // Submit a normal task
  pool.Submit([&counter]() { counter++; });

  // Wait for tasks to complete
  std::this_thread::sleep_for(std::chrono::milliseconds(100));

  // Normal task should still execute despite exception in first task
  EXPECT_EQ(counter, 1);
}

TEST_F(ThreadPoolTest, TaskOrdering) {
  ThreadPool pool(1);  // Single thread to ensure ordering
  std::vector<int> execution_order;
  std::mutex mutex;

  // Submit tasks in order
  for (int i = 0; i < 10; ++i) {
    pool.Submit([i, &execution_order, &mutex]() {
      std::lock_guard<std::mutex> lock(mutex);
      execution_order.push_back(i);
    });
  }

  // Wait for completion
  pool.Shutdown();

  // Verify FIFO ordering
  ASSERT_EQ(execution_order.size(), 10);
  for (int i = 0; i < 10; ++i) {
    EXPECT_EQ(execution_order[i], i);
  }
}

/// Polls @p predicate until it holds or @p timeout passes; the last evaluation.
template <typename Predicate>
bool EventuallyTrue(Predicate predicate, std::chrono::milliseconds timeout = std::chrono::milliseconds(2000)) {
  const auto deadline = std::chrono::steady_clock::now() + timeout;
  while (!predicate()) {
    if (std::chrono::steady_clock::now() >= deadline) {
      return predicate();
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  return true;
}

TEST_F(ThreadPoolTest, GaugesFollowQueuedAndRunningTasks) {
  std::atomic<uint64_t> busy{0};
  std::atomic<uint64_t> queued{0};
  std::atomic<bool> release{false};
  std::atomic<int> finished{0};
  {
    ThreadPool pool(1, 0, ThreadPoolGauges{&busy, &queued});
    for (int i = 0; i < 3; ++i) {
      ASSERT_TRUE(pool.Submit([&release, &finished]() {
        while (!release.load()) {
          std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        finished.fetch_add(1);
      }));
    }

    EXPECT_TRUE(EventuallyTrue([&] { return busy.load() == 1 && queued.load() == 2; }))
        << "busy " << busy.load() << ", queued " << queued.load();

    release = true;
    EXPECT_TRUE(EventuallyTrue([&] { return finished.load() == 3; }));
    EXPECT_TRUE(EventuallyTrue([&] { return busy.load() == 0 && queued.load() == 0; }))
        << "busy " << busy.load() << ", queued " << queued.load();
  }
  EXPECT_EQ(busy.load(), 0U);
  EXPECT_EQ(queued.load(), 0U);
}

TEST_F(ThreadPoolTest, GaugesReturnToZeroWhenShutdownDiscardsTasks) {
  std::atomic<uint64_t> busy{0};
  std::atomic<uint64_t> queued{0};
  std::atomic<bool> started{false};
  std::atomic<bool> allow_exit{false};
  ThreadPool pool(1, 0, ThreadPoolGauges{&busy, &queued});

  ASSERT_TRUE(pool.Submit([&started, &allow_exit]() {
    started = true;
    while (!allow_exit.load()) {
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
  }));
  ASSERT_TRUE(EventuallyTrue([&] { return started.load(); }));
  for (int i = 0; i < 3; ++i) {
    ASSERT_TRUE(pool.Submit([]() {}));
  }
  EXPECT_TRUE(EventuallyTrue([&] { return queued.load() == 3; })) << "queued " << queued.load();

  std::thread releaser([&allow_exit]() {
    std::this_thread::sleep_for(std::chrono::milliseconds(150));
    allow_exit = true;
  });
  pool.Shutdown(25);
  releaser.join();

  EXPECT_EQ(busy.load(), 0U);
  EXPECT_EQ(queued.load(), 0U);
}

}  // namespace nvecd::server
