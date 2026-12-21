#include "stuttometer/internal/async_report_writer.hpp"
#include "test_common.hpp"
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <iostream>
#include <mutex>
#include <stdexcept>
#include <thread>
#include <vector>

static void test_enqueue_and_drain_on_stop() {
    std::cout << "[TEST] AsyncReportWriter: enqueue and clean drain on stop...\n";
    std::atomic<int> executed{0};
    {
        stuttometer::session_helpers::AsyncReportWriter writer(16);
        for (int i = 0; i < 10; ++i) {
            STUTTO_ASSERT(writer.enqueue([&executed, i]() {
                if (i == 0) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(15));
                }
                executed.fetch_add(1, std::memory_order_relaxed);
            }));
        }
        writer.stop();
        STUTTO_ASSERT(executed.load(std::memory_order_relaxed) == 10);
        STUTTO_ASSERT(writer.dropped_tasks() == 0);
        // Enqueue after stop must be rejected cleanly
        STUTTO_ASSERT(!writer.enqueue([]() {}));
    }
    std::cout << "  -> Enqueue and drain PASSED.\n";
}

static void test_bounded_queue_drops_when_full() {
    std::cout << "[TEST] AsyncReportWriter: bounded queue drops overflow tasks...\n";
    std::mutex gate_mtx;
    std::condition_variable gate_cv;
    bool worker_entered = false;
    bool release_worker = false;
    std::atomic<int> executed{0};

    stuttometer::session_helpers::AsyncReportWriter writer(3);

    // Task 0 blocks the worker thread so tasks 1..3 fill the 3-slot queue
    STUTTO_ASSERT(writer.enqueue([&]() {
        {
            std::lock_guard<std::mutex> lk(gate_mtx);
            worker_entered = true;
        }
        gate_cv.notify_all();
        std::unique_lock<std::mutex> lk(gate_mtx);
        gate_cv.wait(lk, [&]() { return release_worker; });
        executed.fetch_add(1, std::memory_order_relaxed);
    }));

    {
        std::unique_lock<std::mutex> lk(gate_mtx);
        gate_cv.wait(lk, [&]() { return worker_entered; });
    }

    STUTTO_ASSERT(writer.enqueue([&]() { executed.fetch_add(1, std::memory_order_relaxed); }));
    STUTTO_ASSERT(writer.enqueue([&]() { executed.fetch_add(1, std::memory_order_relaxed); }));
    STUTTO_ASSERT(writer.enqueue([&]() { executed.fetch_add(1, std::memory_order_relaxed); }));

    // Queue is now at capacity (3); 4th queued task must be dropped without blocking
    STUTTO_ASSERT(!writer.enqueue([&]() { executed.fetch_add(1, std::memory_order_relaxed); }));
    STUTTO_ASSERT(writer.dropped_tasks() == 1);

    {
        std::lock_guard<std::mutex> lk(gate_mtx);
        release_worker = true;
    }
    gate_cv.notify_all();

    writer.stop();
    STUTTO_ASSERT(executed.load(std::memory_order_relaxed) == 4);
    std::cout << "  -> Bounded queue overflow PASSED.\n";
}

static void test_exception_resilience() {
    std::cout << "[TEST] AsyncReportWriter: worker survives throwing task...\n";
    std::atomic<bool> second_ran{false};
    stuttometer::session_helpers::AsyncReportWriter writer(8);

    STUTTO_ASSERT(writer.enqueue([]() {
        throw std::runtime_error("intentional test exception");
    }));
    STUTTO_ASSERT(writer.enqueue([&second_ran]() {
        second_ran.store(true, std::memory_order_relaxed);
    }));

    writer.stop();
    STUTTO_ASSERT(second_ran.load(std::memory_order_relaxed));
    std::cout << "  -> Exception resilience PASSED.\n";
}

static void test_concurrent_stop_is_safe() {
    std::cout << "[TEST] AsyncReportWriter: concurrent stop() calls are safe (C3-7)...\n";
    for (int iter = 0; iter < 20; ++iter) {
        std::atomic<int> executed{0};
        stuttometer::session_helpers::AsyncReportWriter writer(8);
        STUTTO_ASSERT(writer.enqueue([&executed]() {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
            executed.fetch_add(1, std::memory_order_relaxed);
        }));

        std::atomic<bool> go{false};
        std::vector<std::thread> stoppers;
        stoppers.reserve(4);
        for (int t = 0; t < 4; ++t) {
            stoppers.emplace_back([&]() {
                while (!go.load(std::memory_order_acquire)) {
                    std::this_thread::yield();
                }
                writer.stop();
            });
        }
        go.store(true, std::memory_order_release);
        for (auto& th : stoppers) th.join();
        STUTTO_ASSERT(executed.load(std::memory_order_relaxed) == 1);
    }
    std::cout << "  -> Concurrent stop() safety (C3-7) PASSED.\n";
}

static void test_concurrent_stop_waits_for_join() {
    std::cout << "[TEST] AsyncReportWriter: all concurrent stop() callers wait for join (L-11)...\n";
    std::atomic<bool> task_done{false};
    std::atomic<bool> all_saw_done{true};
    stuttometer::session_helpers::AsyncReportWriter writer(8);
    STUTTO_ASSERT(writer.enqueue([&task_done]() {
        std::this_thread::sleep_for(std::chrono::milliseconds(30));
        task_done.store(true, std::memory_order_release);
    }));

    std::atomic<bool> go{false};
    std::vector<std::thread> stoppers;
    for (int t = 0; t < 4; ++t) {
        stoppers.emplace_back([&]() {
            while (!go.load(std::memory_order_acquire)) std::this_thread::yield();
            writer.stop();
            if (!task_done.load(std::memory_order_acquire)) {
                all_saw_done.store(false, std::memory_order_release);
            }
        });
    }
    go.store(true, std::memory_order_release);
    for (auto& th : stoppers) th.join();
    STUTTO_ASSERT(all_saw_done.load(std::memory_order_acquire));
    std::cout << "  -> Concurrent stop() join completion (L-11) PASSED.\n";
}

int main() {
    std::cout << "=== Stuttometer AsyncReportWriter Tests ===\n";
    try {
        test_enqueue_and_drain_on_stop();
        test_bounded_queue_drops_when_full();
        test_exception_resilience();
        test_concurrent_stop_is_safe();
        test_concurrent_stop_waits_for_join();
        std::cout << ">>> All AsyncReportWriter tests PASSED! <<<\n\n";
        return 0;
    } catch (const std::exception& e) {
        std::cerr << "\n[TEST FAILED] Exception: " << e.what() << "\n";
        return 1;
    }
}
