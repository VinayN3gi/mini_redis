#include "server/thread_pool.h"

#include <iostream>
#include <stdexcept>
#include <utility>

namespace miniredis::server {

ThreadPool::ThreadPool(std::size_t worker_count,
                       std::size_t max_pending_tasks,
                       ErrorHandler error_handler)
    : max_pending_tasks_(max_pending_tasks),
      error_handler_(std::move(error_handler)) {
    if (worker_count == 0) {
        throw std::invalid_argument("Thread pool worker count must be positive.");
    }
    if (worker_count > kMaximumWorkerThreads) {
        throw std::invalid_argument("Thread pool worker count exceeds the limit.");
    }
    if (max_pending_tasks_ == 0) {
        throw std::invalid_argument(
            "Thread pool pending task limit must be positive.");
    }
    if (max_pending_tasks_ > kMaximumPendingTasks) {
        throw std::invalid_argument(
            "Thread pool pending task limit exceeds the limit.");
    }
    if (!error_handler_) {
        throw std::invalid_argument("Thread pool error handler is required.");
    }

    workers_.reserve(worker_count);
    try {
        for (std::size_t index = 0; index < worker_count; ++index) {
            workers_.emplace_back(&ThreadPool::Worker, this);
        }
    } catch (...) {
        Shutdown();
        throw;
    }
}

ThreadPool::~ThreadPool() {
    Shutdown();
}

bool ThreadPool::Submit(Task task) {
    if (!task) {
        throw std::invalid_argument("Cannot submit an empty task.");
    }

    {
        const std::lock_guard lock(queue_mutex_);
        if (stopping_ || tasks_.size() >= max_pending_tasks_) {
            return false;
        }
        tasks_.push_back(std::move(task));
    }
    task_available_.notify_one();
    return true;
}

void ThreadPool::Shutdown() {
    const std::lock_guard shutdown_lock(shutdown_mutex_);
    {
        const std::lock_guard queue_lock(queue_mutex_);
        stopping_ = true;
    }
    task_available_.notify_all();
    for (std::thread& worker : workers_) {
        if (worker.joinable()) {
            worker.join();
        }
    }
}

std::size_t ThreadPool::WorkerCount() const noexcept {
    return workers_.size();
}

void ThreadPool::Worker() {
    while (true) {
        Task task;
        {
            std::unique_lock lock(queue_mutex_);
            task_available_.wait(
                lock, [this] { return stopping_ || !tasks_.empty(); });
            if (tasks_.empty()) {
                return;
            }
            task = std::move(tasks_.front());
            tasks_.pop_front();
        }

        try {
            task();
        } catch (...) {
            try {
                error_handler_(std::current_exception());
            } catch (const std::exception& error) {
                std::cerr << "Thread-pool error handler failed: " << error.what()
                          << '\n';
            } catch (...) {
                std::cerr << "Thread-pool error handler failed unexpectedly.\n";
            }
        }
    }
}

}  // namespace miniredis::server
