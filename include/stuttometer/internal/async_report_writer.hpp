#pragma once

#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <deque>
#include <exception>
#include <functional>
#include <iostream>
#include <mutex>
#include <thread>
#include <utility>

namespace stuttometer::session_helpers {

// Bounded-queue background writer for offloading synchronous report serialization and disk I/O
// off the main/controller polling loop. Drains all queued tasks cleanly on stop().
class AsyncReportWriter {
public:
    static constexpr size_t DEFAULT_MAX_QUEUE_SIZE = 64;

    explicit AsyncReportWriter(size_t max_queue_size = DEFAULT_MAX_QUEUE_SIZE)
        : max_queue_size_(max_queue_size > 0 ? max_queue_size : 1)
    {
        worker_ = std::thread(&AsyncReportWriter::worker_loop, this);
    }

    ~AsyncReportWriter() {
        stop();
    }

    AsyncReportWriter(const AsyncReportWriter&) = delete;
    AsyncReportWriter& operator=(const AsyncReportWriter&) = delete;

    // Enqueues a write task. Returns false (and increments dropped_count) if stopping or queue is full.
    bool enqueue(std::function<void()> task) {
        if (!task) {
            return false;
        }
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (stopping_ || queue_.size() >= max_queue_size_) {
                dropped_tasks_.fetch_add(1, std::memory_order_relaxed);
                return false;
            }
            queue_.push_back(std::move(task));
        }
        cv_.notify_one();
        return true;
    }

    // Signals the worker to stop after draining all currently queued tasks, and joins it.
    void stop() {
        std::lock_guard<std::mutex> stop_lock(stop_mutex_);
        std::thread worker_to_join;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            stopping_ = true;
            if (worker_.joinable()) {
                worker_to_join = std::move(worker_);
            }
        }
        cv_.notify_all();
        if (worker_to_join.joinable()) {
            worker_to_join.join();
        }
    }

    [[nodiscard]] uint64_t dropped_tasks() const noexcept {
        return dropped_tasks_.load(std::memory_order_relaxed);
    }

private:
    void worker_loop() {
        while (true) {
            std::function<void()> task;
            {
                std::unique_lock<std::mutex> lock(mutex_);
                cv_.wait(lock, [this]() { return stopping_ || !queue_.empty(); });
                if (queue_.empty()) {
                    if (stopping_) {
                        break;
                    }
                    continue;
                }
                task = std::move(queue_.front());
                queue_.pop_front();
            }

            try {
                task();
            } catch (const std::exception& ex) {
                std::cerr << "[STUTTOMETER] Exception in background report writer: " << ex.what() << "\n";
            } catch (...) {
                std::cerr << "[STUTTOMETER] Unknown exception in background report writer.\n";
            }
        }
    }

    size_t max_queue_size_;
    std::mutex stop_mutex_;
    std::mutex mutex_;
    std::condition_variable cv_;
    std::deque<std::function<void()>> queue_;
    bool stopping_{false};
    std::atomic<uint64_t> dropped_tasks_{0};
    std::thread worker_;
};

} // namespace stuttometer::session_helpers
