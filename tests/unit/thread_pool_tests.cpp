#include "server/thread_pool.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <iostream>
#include <latch>
#include <mutex>
#include <stdexcept>
#include <thread>
#include <vector>

namespace {

miniredis::server::ThreadPool::ErrorHandler IgnoreTaskErrors() {
    return [](std::exception_ptr error) {
        if (error == nullptr) {
            std::cerr << "Worker reported an empty task exception.\n";
            return;
        }
        try {
            std::rethrow_exception(error);
        } catch (const std::exception& exception) {
            std::cerr << "Unexpected thread-pool task exception: "
                      << exception.what() << '\n';
        } catch (...) {
            std::cerr << "Unexpected non-standard thread-pool task exception.\n";
        }
    };
}

TEST(ThreadPoolTest, StartsConfiguredWorkerCountAndExecutesSubmittedTasks) {
    miniredis::server::ThreadPool pool(3, 32, IgnoreTaskErrors());
    std::atomic<std::size_t> completed{0};
    constexpr std::size_t kTaskCount = 20;
    std::latch completion{kTaskCount};

    EXPECT_EQ(pool.WorkerCount(), 3);
    for (std::size_t index = 0; index < kTaskCount; ++index) {
        ASSERT_TRUE(pool.Submit([&] {
            completed.fetch_add(1, std::memory_order_relaxed);
            completion.count_down();
        }));
    }

    completion.wait();
    pool.Shutdown();
    EXPECT_EQ(completed.load(std::memory_order_relaxed), kTaskCount);
}

TEST(ThreadPoolTest, RunsTasksConcurrently) {
    miniredis::server::ThreadPool pool(2, 2, IgnoreTaskErrors());
    std::mutex mutex;
    std::condition_variable changed;
    int active_tasks = 0;
    int maximum_active_tasks = 0;
    int started_tasks = 0;
    bool release_tasks = false;

    const auto task = [&] {
        std::unique_lock lock(mutex);
        ++active_tasks;
        ++started_tasks;
        maximum_active_tasks = std::max(maximum_active_tasks, active_tasks);
        changed.notify_all();
        changed.wait(lock, [&] { return release_tasks; });
        --active_tasks;
    };

    ASSERT_TRUE(pool.Submit(task));
    ASSERT_TRUE(pool.Submit(task));
    bool both_started = false;
    {
        std::unique_lock lock(mutex);
        both_started = changed.wait_for(
            lock, std::chrono::seconds{2}, [&] { return started_tasks == 2; });
        release_tasks = true;
    }
    changed.notify_all();
    pool.Shutdown();

    EXPECT_TRUE(both_started);
    EXPECT_EQ(maximum_active_tasks, 2);
}

TEST(ThreadPoolTest, BoundsPendingTasksAndDrainsQueueDuringShutdown) {
    miniredis::server::ThreadPool pool(1, 1, IgnoreTaskErrors());
    std::mutex mutex;
    std::condition_variable changed;
    bool worker_started = false;
    bool release_worker = false;
    std::atomic<int> completed{0};

    ASSERT_TRUE(pool.Submit([&] {
        std::unique_lock lock(mutex);
        worker_started = true;
        changed.notify_all();
        changed.wait(lock, [&] { return release_worker; });
        completed.fetch_add(1, std::memory_order_relaxed);
    }));
    {
        std::unique_lock lock(mutex);
        ASSERT_TRUE(changed.wait_for(lock, std::chrono::seconds{2},
                                     [&] { return worker_started; }));
    }
    ASSERT_TRUE(pool.Submit(
        [&] { completed.fetch_add(1, std::memory_order_relaxed); }));
    EXPECT_FALSE(pool.Submit([] {}));

    {
        const std::lock_guard lock(mutex);
        release_worker = true;
    }
    changed.notify_all();
    pool.Shutdown();

    EXPECT_EQ(completed.load(std::memory_order_relaxed), 2);
    EXPECT_FALSE(pool.Submit([] {}));
}

TEST(ThreadPoolTest, ReportsTaskExceptionsAndContinuesProcessing) {
    std::atomic<int> reported_errors{0};
    miniredis::server::ThreadPool pool(
        1, 2, [&reported_errors](std::exception_ptr error) {
            if (error != nullptr) {
                reported_errors.fetch_add(1, std::memory_order_relaxed);
            }
        });
    std::atomic<bool> later_task_completed{false};

    ASSERT_TRUE(pool.Submit([] { throw std::runtime_error("task failed"); }));
    ASSERT_TRUE(pool.Submit(
        [&] { later_task_completed.store(true, std::memory_order_relaxed); }));
    pool.Shutdown();

    EXPECT_EQ(reported_errors.load(std::memory_order_relaxed), 1);
    EXPECT_TRUE(later_task_completed.load(std::memory_order_relaxed));
}

TEST(ThreadPoolTest, RejectsInvalidCapacities) {
    EXPECT_THROW(
        miniredis::server::ThreadPool(0, 1, IgnoreTaskErrors()),
        std::invalid_argument);
    EXPECT_THROW(
        miniredis::server::ThreadPool(1, 0, IgnoreTaskErrors()),
        std::invalid_argument);
    EXPECT_THROW(
        miniredis::server::ThreadPool(
            miniredis::server::kMaximumWorkerThreads + 1, 1,
            IgnoreTaskErrors()),
        std::invalid_argument);
    EXPECT_THROW(
        miniredis::server::ThreadPool(
            1, miniredis::server::kMaximumPendingTasks + 1,
            IgnoreTaskErrors()),
        std::invalid_argument);
}

}  // namespace
