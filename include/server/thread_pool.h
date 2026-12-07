#pragma once

#include <condition_variable>
#include <cstddef>
#include <deque>
#include <exception>
#include <functional>
#include <mutex>
#include <thread>
#include <vector>

namespace miniredis::server {

inline constexpr std::size_t kMaximumWorkerThreads = 64;
inline constexpr std::size_t kMaximumPendingTasks = 10000;

class ThreadPool {
public:
    using Task = std::function<void()>;
    using ErrorHandler = std::function<void(std::exception_ptr)>;

    ThreadPool(std::size_t worker_count, std::size_t max_pending_tasks,
               ErrorHandler error_handler);
    ~ThreadPool();

    ThreadPool(const ThreadPool&) = delete;
    ThreadPool& operator=(const ThreadPool&) = delete;
    ThreadPool(ThreadPool&&) = delete;
    ThreadPool& operator=(ThreadPool&&) = delete;

    [[nodiscard]] bool Submit(Task task);
    void Shutdown();

    [[nodiscard]] std::size_t WorkerCount() const noexcept;

private:
    void Worker();

    const std::size_t max_pending_tasks_;
    ErrorHandler error_handler_;
    mutable std::mutex shutdown_mutex_;
    std::mutex queue_mutex_;
    std::condition_variable task_available_;
    std::deque<Task> tasks_;
    std::vector<std::thread> workers_;
    bool stopping_{false};
};

}  // namespace miniredis::server
