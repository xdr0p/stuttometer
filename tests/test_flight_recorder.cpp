#include "test_common.hpp"
#include "stuttometer/flight_recorder.hpp"
#include "stuttometer/constants.hpp"
#include "stuttometer/fixed_table.hpp"
#include "stuttometer/internal/set_associative_cache.hpp"
#include "stuttometer/internal/wait_free_seqlock_table.hpp"
#include "stuttometer/privilege_utils.hpp"
#include "stuttometer/trigger_engine.hpp"
#include <iostream>
#include <thread>
#include <vector>
#include <chrono>
#if defined(_WIN32)
#include <windows.h>
#include <psapi.h>
#endif

static void test_struct_size() {
    std::cout << "[TEST] Validating EtwEventRecord & Slot memory layout...\n";
    static_assert(sizeof(stuttometer::EtwEventRecord) == 56, "EtwEventRecord must be exactly 56 bytes");
    static_assert(sizeof(stuttometer::FlightRecorder::Slot) == 64, "Slot must be strictly 64 bytes");
    static_assert(alignof(stuttometer::FlightRecorder::Slot) == 64, "Slot must be 64-byte aligned");
    STUTTO_ASSERT(sizeof(stuttometer::EtwEventRecord) == 56);
    STUTTO_ASSERT(sizeof(stuttometer::FlightRecorder::Slot) == 64);
    std::cout << "  -> EtwEventRecord is 56 bytes, Slot is strictly 64 bytes (Zero implicit padding, 1 L1 cache line).\n";
}

static void test_fixed_in_flight_table_and_eviction() {
    std::cout << "[TEST] Running FixedInFlightTable concurrency & background eviction test...\n";

    struct DummyVal {
        uint64_t timestamp;
        uint32_t pid;
        uint32_t tid;
    };

    stuttometer::FixedInFlightTable<DummyVal, 2048> table;
    constexpr int NUM_THREADS = 8;
    constexpr int OPS_PER_THREAD = 10000;

    std::vector<std::thread> workers;
    workers.reserve(NUM_THREADS);
    std::atomic<bool> worker_error{false};

    for (int t = 0; t < NUM_THREADS; ++t) {
        workers.emplace_back([&table, &worker_error, t]() {
            for (int i = 0; i < OPS_PER_THREAD; ++i) {
                const uint64_t key = (static_cast<uint64_t>(t + 1) << 32) | (i + 1);
                DummyVal val{ 1000ULL + i, static_cast<uint32_t>(t), static_cast<uint32_t>(i) };

                table.insert(key, val);

                DummyVal out{};
                if (table.find_and_erase(key, out)) {
                    if (out.pid != static_cast<uint32_t>(t) ||
                        out.tid != static_cast<uint32_t>(i)) {
                        worker_error.store(true, std::memory_order_relaxed);
                    }
                }
            }
        });
    }

    for (auto& w : workers) {
        w.join();
    }
    STUTTO_ASSERT(!worker_error.load(std::memory_order_relaxed));

    // Insert 50 stale items
    for (int i = 1; i <= 50; ++i) {
        DummyVal val{ 100ULL, 999, static_cast<uint32_t>(i) };
        table.insert(i, val);
    }

    // Evict entries older than 200 units (current is 500)
    size_t evicted = table.evict_stale(500, 200, [](const DummyVal& d) { return d.timestamp; });
    STUTTO_ASSERT(evicted == 50);
    STUTTO_ASSERT(table.unpaired_evictions() == 50);

    std::cout << "  -> FixedInFlightTable concurrency and eviction PASSED (50 stale items evicted).\n";
}

static void test_fixed_table_same_key_contention() {
    std::cout << "[TEST] Running FixedInFlightTable same-key heavy contention test...\n";

    struct DummyVal {
        uint64_t timestamp;
        uint32_t thread_id;
    };

    stuttometer::FixedInFlightTable<DummyVal, 512> table;
    constexpr int NUM_THREADS = 8;
    constexpr int OPS = 2000;
    static constexpr uint64_t SHARED_KEYS[] = { 101, 102, 103, 104 };

    std::vector<std::thread> workers;
    workers.reserve(NUM_THREADS);

    for (int t = 0; t < NUM_THREADS; ++t) {
        workers.emplace_back([&table, t]() {
            for (int i = 0; i < OPS; ++i) {
                const uint64_t key = SHARED_KEYS[i % 4];
                DummyVal val{ static_cast<uint64_t>(i), static_cast<uint32_t>(t) };

                table.insert(key, val);

                DummyVal out{};
                table.find_and_erase(key, out);
            }
        });
    }

    for (auto& w : workers) {
        w.join();
    }

    std::cout << "  -> FixedInFlightTable same-key contention PASSED (no deadlocks or state corruption).\n";
}

static void test_trigger_engine_concurrency_and_claimed_state() {
    std::cout << "[TEST] Running TriggerEngine 3-step CLAIMED concurrency test (8 threads)...\n";

    const uint64_t qpc_freq = stuttometer::get_qpc_frequency();
    stuttometer::TriggerConfig config;
    config.present_threshold_ms = 10.0;
    config.frame_trigger_mode = stuttometer::FrameTriggerMode::STATIC_ONLY;
    config.window_post_ms = 0.0; // Freeze immediately

    stuttometer::TriggerEngine engine(config, qpc_freq);
    const uint64_t base_qpc = stuttometer::get_current_qpc();

    std::atomic<int> trigger_initiators{0};
    constexpr int NUM_THREADS = 8;
    std::vector<std::thread> workers;

    for (int t = 0; t < NUM_THREADS; ++t) {
        workers.emplace_back([&engine, &trigger_initiators, t, base_qpc]() {
            bool initiated = engine.on_dxgi_present(1000 + t, 2000 + t, 14.0, base_qpc, static_cast<uint8_t>(t));
            if (initiated) {
                trigger_initiators.fetch_add(1, std::memory_order_relaxed);
            }
        });
    }

    for (auto& w : workers) {
        w.join();
    }

    // Strictly 1 thread must win the CLAIMED race, other 7 must be suppressed
    STUTTO_ASSERT(trigger_initiators.load() == 1);
    STUTTO_ASSERT(engine.suppressed_trigger_count() == 7);
    STUTTO_ASSERT(engine.current_state() == stuttometer::TriggerState::FROZEN);

    stuttometer::TriggerInfo info;
    uint64_t from = 0, to = 0;
    STUTTO_ASSERT(engine.poll_state(base_qpc, info, from, to) == true);
    STUTTO_ASSERT(info.duration_ms == 14.0);

    std::cout << "  -> Exactly 1 thread claimed trigger; 7 threads cleanly suppressed. CLAIMED lifecycle PASSED.\n";
}

static void test_trigger_engine_watchdog_zero_post_window() {
    std::cout << "[TEST] Running TriggerEngine Watchdog recovery test with window_post_ms == 0.0...\n";

    const uint64_t qpc_freq = stuttometer::get_qpc_frequency();
    stuttometer::TriggerConfig config;
    config.present_threshold_ms = 10.0;
    config.frame_trigger_mode = stuttometer::FrameTriggerMode::STATIC_ONLY;
    config.window_post_ms = 0.0;
    config.cooldown_ms = 100.0;

    stuttometer::TriggerEngine engine(config, qpc_freq);
    const uint64_t base_qpc = stuttometer::get_current_qpc();

    bool ok = engine.on_dxgi_present(100, 200, 14.0, base_qpc, 1);
    STUTTO_ASSERT(ok == true);
    STUTTO_ASSERT(engine.current_state() == stuttometer::TriggerState::FROZEN);

    stuttometer::TriggerInfo info;
    uint64_t from = 0, to = 0;
    // Before watchdog timeout: poll returns true
    STUTTO_ASSERT(engine.poll_state(base_qpc + stuttometer::ms_to_qpc_delta(1000.0, qpc_freq), info, from, to) == true);

    // Advance past 5.0 second watchdog timeout (e.g. 5.5s) without calling on_report_completed
    const uint64_t timeout_qpc = base_qpc + stuttometer::ms_to_qpc_delta(5500.0, qpc_freq);
    bool polled = engine.poll_state(timeout_qpc, info, from, to);
    STUTTO_ASSERT(polled == false);
    STUTTO_ASSERT(engine.current_state() == stuttometer::TriggerState::COOLDOWN);

    // After cooldown expiration, transitions back to ARMED
    const uint64_t after_cooldown = timeout_qpc + stuttometer::ms_to_qpc_delta(150.0, qpc_freq);
    engine.poll_state(after_cooldown, info, from, to);
    STUTTO_ASSERT(engine.current_state() == stuttometer::TriggerState::ARMED);

    std::cout << "  -> Zero post-window watchdog recovery PASSED.\n";
}

static void test_fixed_table_concurrent_lookup_seqlock() {
    std::cout << "[TEST] Running FixedInFlightTable Single-Inserter + concurrent evict_stale() + lookup() seqlock test...\n";

    struct DummyVal {
        uint64_t timestamp;
        uint32_t pid;
        uint32_t tid;
        uint64_t checksum; // pid ^ tid ^ timestamp
    };

    stuttometer::FixedInFlightTable<DummyVal, 1024> table;
    std::atomic<bool> stop_flag{false};
    std::atomic<uint64_t> successful_lookups{0};
    std::atomic<uint64_t> torn_reads_detected{0};
    std::atomic<uint64_t> writer_clock{1000};

    constexpr int NUM_READERS = 4;
    constexpr uint64_t MIN_OPS = 5000;
    constexpr uint64_t TARGET_LOOKUPS = 1000;

    // Single-Inserter writer stays active until both MIN_OPS and TARGET_LOOKUPS are reached (fixes Issue #13 flakiness)
    std::thread writer([&]() {
        uint64_t i = 0;
        while (i < MIN_OPS || successful_lookups.load(std::memory_order_acquire) < TARGET_LOOKUPS) {
            const uint64_t key = (i % 64) + 1;
            const uint64_t ts = 1000ULL + i;
            writer_clock.store(ts, std::memory_order_release);
            const uint32_t pid = static_cast<uint32_t>(1000 + (i % 100));
            const uint32_t tid = static_cast<uint32_t>(i & 0xFFFFFFFFU);
            DummyVal val{ ts, pid, tid, ts ^ pid ^ tid };

            table.insert(key, val);

            if (i % 5 == 0) {
                DummyVal out{};
                table.find_and_erase(key, out);
            }
            ++i;
            if (i >= 500000) {
                break;
            }
        }
    });

    // Concurrent tombstone-only evictor (Single-Inserter + Evictor contract)
    std::thread evictor([&]() {
        while (!stop_flag.load(std::memory_order_acquire)) {
            const uint64_t now = writer_clock.load(std::memory_order_acquire);
            table.evict_stale(now, 128, [](const DummyVal& v) { return v.timestamp; });
            std::this_thread::yield();
        }
    });

    // Concurrent readers continuously call lookup() and verify checksum integrity
    std::vector<std::thread> readers;
    readers.reserve(NUM_READERS);
    for (int r = 0; r < NUM_READERS; ++r) {
        readers.emplace_back([&]() {
            while (!stop_flag.load(std::memory_order_acquire)) {
                for (uint64_t k = 1; k <= 64; ++k) {
                    DummyVal out{};
                    if (table.lookup(k, out)) {
                        if (out.checksum != (out.timestamp ^ out.pid ^ out.tid)) {
                            torn_reads_detected.fetch_add(1, std::memory_order_relaxed);
                        } else {
                            successful_lookups.fetch_add(1, std::memory_order_relaxed);
                        }
                    }
                }
            }
        });
    }

    writer.join();
    stop_flag.store(true, std::memory_order_release);
    evictor.join();
    for (auto& rd : readers) {
        rd.join();
    }

    STUTTO_ASSERT(torn_reads_detected.load() == 0);
    STUTTO_ASSERT(successful_lookups.load() >= TARGET_LOOKUPS);
    std::cout << "  -> FixedInFlightTable seqlock lookup() PASSED ("
              << successful_lookups.load() << " atomic reads verified, 0 torn reads).\n";
}

static void test_flight_recorder_wraparound() {
    std::cout << "[TEST] Running FlightRecorder wrap-around test...\n";

    constexpr size_t CAPACITY = 16;
    stuttometer::FlightRecorder recorder(CAPACITY);

    // Push 32 items (2 full buffer cycles)
    for (uint64_t i = 0; i < 32; ++i) {
        stuttometer::EtwEventRecord rec{};
        rec.qpc_timestamp = 1000 + i;
        rec.duration_us = static_cast<uint32_t>(i);
        recorder.push(rec);
    }

    STUTTO_ASSERT(recorder.current_head() == 32);

    uint64_t drops = 0;
    auto snapshot = recorder.snapshot(1000, 2000, &drops);
    STUTTO_ASSERT(snapshot.size() == CAPACITY);
    STUTTO_ASSERT(snapshot.front().qpc_timestamp == 1000 + 16);
    STUTTO_ASSERT(snapshot.back().qpc_timestamp == 1000 + 31);

    std::cout << "  -> FlightRecorder wrap-around PASSED.\n";
}

static void test_multithreaded_flight_recorder() {
    std::cout << "[TEST] Running multi-producer concurrency test (8 threads, 400,000 events)...\n";
    
    constexpr size_t CAPACITY = 65536;
    stuttometer::FlightRecorder recorder(CAPACITY);

    const uint64_t qpc_freq = stuttometer::get_qpc_frequency();
    const uint64_t base_qpc = stuttometer::get_current_qpc();

    constexpr int NUM_THREADS = 8;
    constexpr int EVENTS_PER_THREAD = 50000;

    std::vector<std::thread> producers;
    producers.reserve(NUM_THREADS);

    for (int t = 0; t < NUM_THREADS; ++t) {
        producers.emplace_back([&recorder, t, base_qpc, qpc_freq]() {
            for (int i = 0; i < EVENTS_PER_THREAD; ++i) {
                stuttometer::EtwEventRecord rec{};
                rec.category = static_cast<uint16_t>(stuttometer::EventCategory::DPC);
                rec.qpc_timestamp = base_qpc + stuttometer::ms_to_qpc_delta((t * 1000) + (i * 0.1), qpc_freq);
                rec.pid = static_cast<uint32_t>(1000 + t);
                rec.tid = static_cast<uint32_t>(2000 + i);
                rec.duration_us = static_cast<uint32_t>(100 + i);
                rec.cpu_index = static_cast<uint8_t>(t % 8);
                recorder.push(rec);
            }
        });
    }

    for (auto& p : producers) {
        p.join();
    }

    STUTTO_ASSERT(recorder.current_head() == (NUM_THREADS * EVENTS_PER_THREAD));
    std::cout << "  -> All " << (NUM_THREADS * EVENTS_PER_THREAD) << " events successfully pushed.\n";

    std::cout << "[TEST] Testing snapshot extraction and chronological sorting...\n";
    const uint64_t from_qpc = base_qpc;
    const uint64_t to_qpc = base_qpc + stuttometer::ms_to_qpc_delta(10000.0, qpc_freq);

    uint64_t dropped = 0;
    auto snapshot = recorder.snapshot(from_qpc, to_qpc, &dropped);
    std::cout << "  -> Extracted snapshot size: " << snapshot.size() << " records (drops: " << dropped << ")\n";
    STUTTO_ASSERT(!snapshot.empty());

    for (size_t i = 0; i < snapshot.size(); ++i) {
        if (i > 0) {
            STUTTO_ASSERT(snapshot[i].qpc_timestamp >= snapshot[i - 1].qpc_timestamp);
        }
        // Verify valid payload fields
        STUTTO_ASSERT(snapshot[i].category == static_cast<uint16_t>(stuttometer::EventCategory::DPC));
        STUTTO_ASSERT(snapshot[i].pid >= 1000 && snapshot[i].pid < 1008);
        STUTTO_ASSERT(snapshot[i].duration_us >= 100);
    }
    std::cout << "  -> Verified strict chronological ordering and payload integrity of snapshot records.\n";
}

static void test_driver_symbol_resolver_thread_safety() {
    std::cout << "[TEST] Testing DriverSymbolResolver C++20 atomic copy-on-write resolution...\n";

    stuttometer::DriverSymbolResolver resolver;
    resolver.refresh(true);
    const std::string invalid_name = resolver.resolve_driver_name(0x1ULL);
    STUTTO_ASSERT(invalid_name == "unknown_kernel_address");

    uint64_t real_addr = 0;
    std::string expected_name;
#if defined(_WIN32)
    LPVOID drivers[1024]{};
    DWORD cb_needed = 0;
    if (EnumDeviceDrivers(drivers, sizeof(drivers), &cb_needed) && cb_needed >= sizeof(LPVOID)) {
        const size_t count = std::min<size_t>(cb_needed / sizeof(LPVOID), 1024);
        for (size_t i = 0; i < count; ++i) {
            if (!drivers[i]) {
                continue;
            }
            wchar_t base_name[260]{};
            if (GetDeviceDriverBaseNameW(drivers[i], base_name, 260) > 0) {
                std::string name_utf8 = stuttometer::utf16_to_utf8(base_name);
                if (!name_utf8.empty()) {
                    real_addr = reinterpret_cast<uint64_t>(drivers[i]) + 0x10ULL;
                    expected_name = name_utf8;
                    break;
                }
            }
        }
    }
#endif
    const bool have_real_driver = (real_addr != 0 && !expected_name.empty());
    if (have_real_driver) {
        const std::string initial_resolved = resolver.resolve_driver_name(real_addr);
        STUTTO_ASSERT(initial_resolved == expected_name);
    } else {
        std::cout << "  -> Note: EnumDeviceDrivers base addresses hidden (non-elevated); skipping live-driver assertion.\n";
    }

    const uint64_t query_addr = have_real_driver ? real_addr : 0xFFFFF80012340000ULL;
    std::atomic<bool> stop_refresher{false};
    std::atomic<bool> reader_error{false};
    std::thread refresher([&resolver, &stop_refresher]() {
        while (!stop_refresher.load(std::memory_order_relaxed)) {
            resolver.refresh(true);
            std::this_thread::yield();
        }
    });

    std::vector<std::thread> threads;
    for (int i = 0; i < 4; ++i) {
        threads.emplace_back([&resolver, &reader_error, query_addr, have_real_driver, &expected_name]() {
            for (int j = 0; j < 500; ++j) {
                const std::string resolved = resolver.resolve_driver_name(query_addr);
                if (resolved.empty()) {
                    reader_error.store(true, std::memory_order_relaxed);
                } else if (have_real_driver &&
                           (resolved == "unknown_kernel_address" ||
                            resolved == "unknown_module" ||
                            resolved != expected_name)) {
                    reader_error.store(true, std::memory_order_relaxed);
                }
            }
        });
    }
    for (auto& th : threads) {
        th.join();
    }
    stop_refresher.store(true, std::memory_order_release);
    refresher.join();
    STUTTO_ASSERT(!reader_error.load(std::memory_order_relaxed));
    if (have_real_driver) {
        std::cout << "  -> DriverSymbolResolver resolved real driver '" << expected_name
                  << "' under concurrent refresh. PASSED.\n";
    } else {
        std::cout << "  -> DriverSymbolResolver concurrent refresh + invalid-address check PASSED.\n";
    }
}

static void test_fixed_table_aba_turnover_safety() {
    std::cout << "[TEST] Running FixedInFlightTable Single-Inserter ABA turnover + concurrent evictor/readers test...\n";

    stuttometer::FixedInFlightTable<uint64_t, 64> table;
    constexpr int ITERS = 10000;
    std::atomic<bool> stop{false};
    std::atomic<uint64_t> cur_ts{1};

    std::thread evictor([&]() {
        while (!stop.load(std::memory_order_acquire)) {
            table.evict_stale(cur_ts.load(std::memory_order_acquire), 16, [](const uint64_t& v) { return v; });
            std::this_thread::yield();
        }
    });

    std::vector<std::thread> readers;
    for (int r = 0; r < 3; ++r) {
        readers.emplace_back([&]() {
            while (!stop.load(std::memory_order_acquire)) {
                for (uint64_t k = 1; k <= 32; ++k) {
                    uint64_t out = 0;
                    (void)table.lookup(k * 64, out);
                }
            }
        });
    }

    for (int i = 1; i <= ITERS; ++i) {
        const uint64_t key = ((i % 16) + 1) * 64ULL;
        cur_ts.store(static_cast<uint64_t>(i), std::memory_order_release);
        table.insert(key, static_cast<uint64_t>(i));
        uint64_t out = 0;
        table.find_and_erase(key, out);
    }

    stop.store(true, std::memory_order_release);
    evictor.join();
    for (auto& rd : readers) {
        rd.join();
    }

    std::cout << "  -> FixedInFlightTable ABA turnover & probe collision recovery PASSED.\n";
}

static void test_flight_recorder_reverse_snapshot_bounds() {
    std::cout << "[TEST] Running FlightRecorder reverse snapshot bounds & underflow safety test...\n";

    stuttometer::FlightRecorder recorder(1024); // Small capacity: 1024 slots

    // Test 1: start_seq == 0 boundary (few events, underflow safety)
    for (uint64_t i = 1; i <= 20; ++i) {
        stuttometer::EtwEventRecord rec{};
        rec.qpc_timestamp = 1000 + (i * 10);
        rec.category = static_cast<uint16_t>(stuttometer::EventCategory::DXGI);
        rec.pid = 1234;
        rec.tid = static_cast<uint32_t>(i);
        recorder.push(rec);
    }

    uint64_t dropped = 0;
    // Snapshot window: [1050, 1150] (events with timestamps 1050..1150)
    auto snap1 = recorder.snapshot(1050, 1150, &dropped);
    STUTTO_ASSERT(snap1.size() == 11); // 1050, 1060, ..., 1150
    STUTTO_ASSERT(dropped == 0);
    // Verify chronological ordering
    for (size_t i = 0; i < snap1.size(); ++i) {
        STUTTO_ASSERT(snap1[i].qpc_timestamp == 1050 + (i * 10));
        if (i > 0) {
            STUTTO_ASSERT(snap1[i - 1].qpc_timestamp <= snap1[i].qpc_timestamp);
        }
    }

    // Test 2: Large volume exceeding capacity (start_seq > 0) with out-of-window early exit
    for (uint64_t i = 21; i <= 3000; ++i) {
        stuttometer::EtwEventRecord rec{};
        rec.qpc_timestamp = 1000 + (i * 10);
        rec.category = static_cast<uint16_t>(stuttometer::EventCategory::CSWITCH);
        rec.pid = 5678;
        rec.tid = static_cast<uint32_t>(i);
        recorder.push(rec);
    }

    // Target recent window [29000, 30500]
    auto snap2 = recorder.snapshot(29000, 30500, &dropped);
    STUTTO_ASSERT(!snap2.empty());
    // Verify all items fall within [29000, 30500] and are strictly chronological
    for (size_t i = 0; i < snap2.size(); ++i) {
        STUTTO_ASSERT(snap2[i].qpc_timestamp >= 29000);
        STUTTO_ASSERT(snap2[i].qpc_timestamp <= 30500);
        if (i > 0) {
            STUTTO_ASSERT(snap2[i - 1].qpc_timestamp <= snap2[i].qpc_timestamp);
        }
    }

    std::cout << "  -> FlightRecorder reverse snapshot bounds, chronological sort & underflow safety PASSED.\n";
}

static void test_flight_recorder_capacity_extremes() {
    std::cout << "[TEST] Validating FlightRecorder Capacity Extremes (64 slots & 1,048,576 slots)...\n";

    // 1. Small capacity: 64 slots
    {
        stuttometer::FlightRecorder fr_small(64);
        STUTTO_ASSERT(fr_small.capacity() == 64);

        // Fill exactly to capacity
        for (uint64_t i = 0; i < 64; ++i) {
            stuttometer::EtwEventRecord rec{};
            rec.qpc_timestamp = 1000 + (i * 10);
            rec.category = static_cast<uint16_t>(stuttometer::EventCategory::DXGI);
            rec.pid = 1234;
            rec.tid = static_cast<uint32_t>(i);
            fr_small.push(rec);
        }

        uint64_t drops = 0;
        auto snap = fr_small.snapshot(1000, 2000, &drops);
        STUTTO_ASSERT(drops == 0);
        STUTTO_ASSERT(snap.size() == 64);

        // Exact wrap boundary: push 1 more event (head = 65, seq = 64)
        // start_seq becomes 65 - 64 = 1.
        // The slot for seq 0 (ts 1000) was overwritten by seq 64 (ts 1640).
        stuttometer::EtwEventRecord rec64{};
        rec64.qpc_timestamp = 1000 + (64 * 10); // 1640
        rec64.category = static_cast<uint16_t>(stuttometer::EventCategory::DXGI);
        rec64.pid = 1234;
        rec64.tid = 64;
        fr_small.push(rec64);

        // Snapshot covering [1010, 2000] - all 64 active tickets are within window
        drops = 0;
        auto snap2 = fr_small.snapshot(1010, 2000, &drops);
        STUTTO_ASSERT(drops == 0);
        STUTTO_ASSERT(snap2.size() == 64);
        STUTTO_ASSERT(snap2.front().qpc_timestamp == 1010);
        STUTTO_ASSERT(snap2.back().qpc_timestamp == 1640);

        // Multiple complete wraps: push 63 more to complete 2 full laps (head = 128)
        for (uint64_t i = 65; i < 128; ++i) {
            stuttometer::EtwEventRecord r{};
            r.qpc_timestamp = 1000 + (i * 10);
            r.category = static_cast<uint16_t>(stuttometer::EventCategory::DXGI);
            r.pid = 1234;
            r.tid = static_cast<uint32_t>(i);
            fr_small.push(r);
        }
        STUTTO_ASSERT(fr_small.current_head() == 128);

        drops = 0;
        auto snap3 = fr_small.snapshot(1000 + (64 * 10), 3000, &drops);
        STUTTO_ASSERT(drops == 0);
        STUTTO_ASSERT(snap3.size() == 64);
        STUTTO_ASSERT(snap3.front().qpc_timestamp == 1000 + (64 * 10));
        STUTTO_ASSERT(snap3.back().qpc_timestamp == 1000 + (127 * 10));
    }

    // 2. Large capacity: 1,048,576 slots (maximum supported capacity)
    {
        stuttometer::FlightRecorder fr_large(stuttometer::MAX_BUFFER_SLOTS);
        STUTTO_ASSERT(fr_large.capacity() == stuttometer::MAX_BUFFER_SLOTS);

        constexpr size_t TEST_EVENTS = 10000;
        for (size_t i = 0; i < TEST_EVENTS; ++i) {
            stuttometer::EtwEventRecord rec{};
            rec.qpc_timestamp = 5000000 + (i * 100);
            rec.category = static_cast<uint16_t>(stuttometer::EventCategory::CSWITCH);
            rec.pid = 5000;
            rec.tid = static_cast<uint32_t>(i);
            fr_large.push(rec);
        }

        uint64_t drops = 0;
        auto snap = fr_large.snapshot(5000000, 5000000 + (TEST_EVENTS * 100), &drops);
        STUTTO_ASSERT(drops == 0);
        STUTTO_ASSERT(snap.size() == TEST_EVENTS);
        for (size_t i = 0; i < snap.size(); ++i) {
            STUTTO_ASSERT(snap[i].qpc_timestamp == 5000000 + (i * 100));
            if (i > 0) {
                STUTTO_ASSERT(snap[i - 1].qpc_timestamp <= snap[i].qpc_timestamp);
            }
        }
    }

    std::cout << "  -> FlightRecorder capacity extremes (64 and "
              << stuttometer::MAX_BUFFER_SLOTS << " slots) PASSED.\n";
}

static void test_flight_recorder_in_place_capacity_retention() {
    std::cout << "[TEST] Running FlightRecorder in-place capacity retention test...\n";
    stuttometer::FlightRecorder recorder(4096);
    for (uint64_t i = 0; i < 600; ++i) {
        stuttometer::EtwEventRecord rec{};
        rec.qpc_timestamp = 1000 + i;
        rec.category = static_cast<uint16_t>(stuttometer::EventCategory::DXGI);
        rec.pid = 1000;
        rec.tid = static_cast<uint32_t>(i);
        recorder.push(rec);
    }

    std::vector<stuttometer::EtwEventRecord> buffer;
    buffer.reserve(8192);
    const size_t initial_cap = buffer.capacity();
    STUTTO_ASSERT(initial_cap >= 8192);

    for (int call = 0; call < 3; ++call) {
        uint64_t drops = 0;
        const uint64_t from = 1000 + (call * 150);
        const uint64_t to = from + 199;
        recorder.snapshot(from, to, buffer, &drops);
        STUTTO_ASSERT(drops == 0);
        STUTTO_ASSERT(buffer.size() == 200);
        STUTTO_ASSERT(buffer.capacity() == initial_cap);
        STUTTO_ASSERT(buffer.front().qpc_timestamp == from);
        STUTTO_ASSERT(buffer.back().qpc_timestamp == to);
    }
    std::cout << "  -> In-place capacity retention across 3 snapshot calls PASSED.\n";
}

static void test_flight_recorder_in_place_prepopulated_reset() {
    std::cout << "[TEST] Running FlightRecorder in-place prepopulated reset test...\n";
    stuttometer::FlightRecorder recorder(1024);
    for (uint64_t i = 0; i < 50; ++i) {
        stuttometer::EtwEventRecord rec{};
        rec.qpc_timestamp = 2000 + i;
        rec.category = static_cast<uint16_t>(stuttometer::EventCategory::DXGI);
        rec.pid = 2000;
        rec.tid = static_cast<uint32_t>(i);
        recorder.push(rec);
    }

    // Pre-populate buffer with 100 dummy elements
    std::vector<stuttometer::EtwEventRecord> buffer(100);
    for (auto& item : buffer) {
        item.qpc_timestamp = 999999;
        item.pid = 0xDEAD;
    }
    STUTTO_ASSERT(buffer.size() == 100);

    uint64_t drops = 0;
    recorder.snapshot(2000, 2049, buffer, &drops);
    STUTTO_ASSERT(drops == 0);
    STUTTO_ASSERT(buffer.size() == 50); // Exactly 50 elements from window, no stale elements leaked
    for (size_t i = 0; i < buffer.size(); ++i) {
        STUTTO_ASSERT(buffer[i].qpc_timestamp == 2000 + i);
        STUTTO_ASSERT(buffer[i].pid == 2000);
    }
    std::cout << "  -> In-place pre-populated buffer reset PASSED.\n";
}

static void test_flight_recorder_hybrid_cushion_early_break() {
    std::cout << "[TEST] Running FlightRecorder hybrid cushion early-break test...\n";

    // 1. Time-skew break at MIN_OUT_OF_WINDOW_SLOTS (64)
    // qpc_freq = 1000 Hz -> 1500 ms (1.5 * ETW_FLUSH_TIMER_SEC) = 1500 ticks. Window [3500, 4500].
    {
        stuttometer::FlightRecorder recorder(1024, 1000);
        for (uint64_t i = 0; i < 500; ++i) {
            stuttometer::EtwEventRecord rec{};
            rec.qpc_timestamp = 1000 + i; // All <= 1499, delta to 3500 is >= 2001 ticks (> 1500 skew)
            recorder.push(rec);
        }

        std::vector<stuttometer::EtwEventRecord> buffer;
        uint64_t drops = 0;
        recorder.snapshot(3500, 4500, buffer, &drops);
        STUTTO_ASSERT(buffer.empty());
        STUTTO_ASSERT(drops == 0);
        // Traversal terminates exactly after MIN_OUT_OF_WINDOW_SLOTS (64) slots
        STUTTO_ASSERT(recorder.last_snapshot_scanned_count_for_test() == 64);
    }

    // 1b. Cross-session skew within 1500 ms (e.g., 1000 ms passive kernel batch arriving after
    //     in-window user events) must NOT abort the backward scan prematurely.
    {
        stuttometer::FlightRecorder recorder(1024, 1000);
        stuttometer::EtwEventRecord in_win{};
        in_win.qpc_timestamp = 2500;
        in_win.pid = 4242;
        recorder.push(in_win);
        for (uint64_t i = 0; i < 100; ++i) {
            stuttometer::EtwEventRecord rec{};
            rec.qpc_timestamp = 1000; // delta to 2000 is 1000 ticks (<= 1500 skew)
            recorder.push(rec);
        }

        std::vector<stuttometer::EtwEventRecord> buffer;
        uint64_t drops = 0;
        recorder.snapshot(2000, 3000, buffer, &drops);
        STUTTO_ASSERT(buffer.size() == 1);
        STUTTO_ASSERT(buffer[0].pid == 4242);
        STUTTO_ASSERT(drops == 0);
    }

    // 2. Fallback break at MAX_OUT_OF_WINDOW_SLOTS (2048) — the time-based skew
    //    threshold cannot fire because the synthetic ts delta (1000 ticks) is far
    //    below ms_to_qpc_delta(1500.0, get_qpc_frequency()) on real hardware.
    {
        stuttometer::FlightRecorder recorder_fallback(4096, 0);
        for (uint64_t i = 0; i < 3000; ++i) {
            stuttometer::EtwEventRecord rec{};
            rec.qpc_timestamp = 1000; // Outside window [2000, 3000]
            recorder_fallback.push(rec);
        }

        std::vector<stuttometer::EtwEventRecord> buffer;
        uint64_t drops = 0;
        recorder_fallback.snapshot(2000, 3000, buffer, &drops);
        STUTTO_ASSERT(buffer.empty());
        STUTTO_ASSERT(drops == 0);
        // Traversal terminates exactly at MAX_OUT_OF_WINDOW_SLOTS (2048) slots
        STUTTO_ASSERT(recorder_fallback.last_snapshot_scanned_count_for_test() == 2048);
    }

    std::cout << "  -> Hybrid cushion early-break thresholds (64 and 2048) PASSED.\n";
}

static void test_flight_recorder_stable_sort_ticket_ordering() {
    std::cout << "[TEST] Running FlightRecorder ticket-arrival tie-breaking order test...\n";
    stuttometer::FlightRecorder recorder(1024);
    const uint64_t same_ts = 1000000;
    for (uint64_t i = 0; i < 10; ++i) {
        stuttometer::EtwEventRecord rec{};
        rec.qpc_timestamp = same_ts;
        rec.event_id = static_cast<uint16_t>(i); // ticket-arrival ID
        rec.pid = static_cast<uint32_t>(1000 + i);
        recorder.push(rec);
    }

    std::vector<stuttometer::EtwEventRecord> buffer;
    uint64_t drops = 0;
    recorder.snapshot(same_ts - 100, same_ts + 100, buffer, &drops);
    STUTTO_ASSERT(drops == 0);
    STUTTO_ASSERT(buffer.size() == 10);
    for (size_t i = 0; i < buffer.size(); ++i) {
        STUTTO_ASSERT(buffer[i].event_id == static_cast<uint16_t>(i)); // earlier ticket first
    }
    std::cout << "  -> Stable sort ticket-arrival tie-breaking order PASSED.\n";
}

static void test_flight_recorder_lapped_slot_drop_count() {
    std::cout << "[TEST] Running FlightRecorder lapped-slot drop count test...\n";
    constexpr size_t CAPACITY = 64;
    stuttometer::FlightRecorder recorder(CAPACITY);

    for (uint64_t i = 0; i < CAPACITY; ++i) {
        stuttometer::EtwEventRecord rec{};
        rec.qpc_timestamp = 1000 + i;
        recorder.push(rec);
    }

    std::atomic<bool> stop_writer{false};
    std::atomic<bool> reader_ready{false};
    std::atomic<uint64_t> writer_pushed{0};
    uint64_t total_drops_observed = 0;

    std::thread writer([&recorder, &stop_writer, &reader_ready, &writer_pushed]() {
        while (!reader_ready.load(std::memory_order_acquire)) {
            std::this_thread::yield();
        }
        uint64_t counter = 2000;
        while (!stop_writer.load(std::memory_order_relaxed)) {
            stuttometer::EtwEventRecord rec{};
            rec.qpc_timestamp = counter++;
            recorder.push(rec);
            writer_pushed.fetch_add(1, std::memory_order_relaxed);
        }
    });

    std::vector<stuttometer::EtwEventRecord> buffer;
    reader_ready.store(true, std::memory_order_release);

    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (std::chrono::steady_clock::now() < deadline) {
        uint64_t drops = 0;
        recorder.snapshot(1000, 1000000, buffer, &drops);
        if (drops > 0) {
            total_drops_observed += drops;
            STUTTO_ASSERT(recorder.last_snapshot_dropped_for_test() == drops);
            break;
        }
        if (writer_pushed.load(std::memory_order_relaxed) < CAPACITY) {
            std::this_thread::yield();
        }
    }
    stop_writer.store(true, std::memory_order_relaxed);
    writer.join();

    STUTTO_ASSERT(total_drops_observed > 0);
    std::cout << "  -> Lapped slot drop accounting PASSED (detected " 
              << total_drops_observed << " drops, accessor verified).\n";
}

static void test_driver_symbol_resolver_span_cap_and_overflow() {
    std::cout << "[TEST] Validating DriverSymbolResolver 128MB KASLR span cap & UINT64_MAX overflow guard (C4-9)...\n";
    using Entry = stuttometer::DriverSymbolResolver::DriverEntry;
    constexpr uint64_t SPAN = stuttometer::privilege_tuning::MAX_DRIVER_SPAN_BYTES;

    // Descending by base_address (matching DriverSymbolResolver::refresh sort order)
    const std::vector<Entry> drivers = {
        {0xFFFFFFFFFFFF0000ULL, "high.sys"},   // index 0: within 128MB of UINT64_MAX (tests overflow guard)
        {0xFFFFF80040000000ULL, "upper.sys"},  // index 1
        {0xFFFFF80000000000ULL, "lower.sys"}   // index 2: 1 GB gap below upper.sys (index > 0)
    };

    // Valid hits inside lower.sys (< 128 MB span)
    STUTTO_ASSERT(stuttometer::DriverSymbolResolver::resolve_driver_name_in_table(0xFFFFF80000001000ULL, drivers) == "lower.sys");
    STUTTO_ASSERT(stuttometer::DriverSymbolResolver::resolve_driver_name_in_table(0xFFFFF80000000000ULL + SPAN - 1, drivers) == "lower.sys");

    // Address in KASLR gap beyond 128 MB span of lower.sys (still below upper.sys): must NOT misattribute to lower.sys
    STUTTO_ASSERT(stuttometer::DriverSymbolResolver::resolve_driver_name_in_table(0xFFFFF80000000000ULL + SPAN, drivers).empty());

    // Valid hit inside high.sys near UINT64_MAX (must not wrap upper_bound)
    STUTTO_ASSERT(stuttometer::DriverSymbolResolver::resolve_driver_name_in_table(0xFFFFFFFFFFFF0100ULL, drivers) == "high.sys");

    // Zero address returns empty from table helper and "unknown_module" from resolver
    STUTTO_ASSERT(stuttometer::DriverSymbolResolver::resolve_driver_name_in_table(0, drivers).empty());
    stuttometer::DriverSymbolResolver resolver;
    STUTTO_ASSERT(resolver.resolve_driver_name(0) == "unknown_module");

    std::cout << "  -> DriverSymbolResolver 128MB span cap & overflow guard (C4-9) PASSED.\n";
}

static void test_flight_recorder_capacity_scaled_cushion() {
    std::cout << "[TEST] Running FlightRecorder capacity-scaled cushion test (capacity=65536 -> cap=4096)...\n";

    // 1. In-window record preceded in backward scan by 3000 older-than-window records
    //    (exceeds legacy 2048 cap, within scaled 65536/16 = 4096 cap) must be recovered.
    {
        stuttometer::FlightRecorder recorder(65536, 0);
        stuttometer::EtwEventRecord in_win{};
        in_win.qpc_timestamp = 2500;
        in_win.pid = 7777;
        recorder.push(in_win);

        for (uint64_t i = 0; i < 3000; ++i) {
            stuttometer::EtwEventRecord rec{};
            rec.qpc_timestamp = 1000; // Outside [2000, 3000], delta 1000 ticks << max_skew_qpc
            recorder.push(rec);
        }

        std::vector<stuttometer::EtwEventRecord> buffer;
        uint64_t drops = 0;
        recorder.snapshot(2000, 3000, buffer, &drops);
        STUTTO_ASSERT(drops == 0);
        STUTTO_ASSERT(buffer.size() == 1);
        STUTTO_ASSERT(buffer[0].pid == 7777);
    }

    // 2. Hard cap still terminates scan at capacity / 16 == 4096 when no in-window records exist.
    {
        stuttometer::FlightRecorder recorder(65536, 0);
        for (uint64_t i = 0; i < 5000; ++i) {
            stuttometer::EtwEventRecord rec{};
            rec.qpc_timestamp = 1000;
            recorder.push(rec);
        }

        std::vector<stuttometer::EtwEventRecord> buffer;
        uint64_t drops = 0;
        recorder.snapshot(2000, 3000, buffer, &drops);
        STUTTO_ASSERT(drops == 0);
        STUTTO_ASSERT(buffer.empty());
        STUTTO_ASSERT(recorder.last_snapshot_scanned_count_for_test() == 4096);
    }

    std::cout << "  -> Capacity-scaled cushion (4096 at 65536 slots) PASSED.\n";
}

static void test_flight_recorder_dual_lane_cross_session_flush() {
    std::cout << "[TEST] Running FlightRecorder dual-lane cross-session kernel-flush test...\n";
    constexpr uint64_t QPC_FREQ = 10000000ULL; // 10 MHz (1 ms = 10,000 ticks)
    stuttometer::FlightRecorder recorder(65536, QPC_FREQ);

    const uint64_t from_qpc = 20000000ULL;
    const uint64_t to_qpc   = 20300000ULL;

    // 1. Push in-window USER events (including two with identical timestamps to verify ticket ordering)
    for (uint16_t i = 0; i < 10; ++i) {
        stuttometer::EtwEventRecord rec{};
        rec.qpc_timestamp = (i == 1 || i == 2) ? (from_qpc + 50000ULL) : (from_qpc + i * 20000ULL);
        rec.pid = 4321;
        rec.event_id = static_cast<uint16_t>(100 + i);
        recorder.push(rec, stuttometer::RingLane::USER);
    }

    // 2. Simulate a 1s kernel flush: 25,000 out-of-window KERNEL records (>16,384 cushion AND >1500ms skew)
    //    written AFTER the user events, followed by 2 in-window KERNEL records.
    for (uint64_t i = 0; i < 25000; ++i) {
        stuttometer::EtwEventRecord rec{};
        rec.qpc_timestamp = 1000000ULL; // 1900 ms older than from_qpc
        rec.pid = 4;
        recorder.push(rec, stuttometer::RingLane::KERNEL);
    }
    for (uint16_t i = 0; i < 2; ++i) {
        stuttometer::EtwEventRecord rec{};
        rec.qpc_timestamp = from_qpc + 100000ULL + i * 50000ULL;
        rec.pid = 4;
        rec.event_id = static_cast<uint16_t>(200 + i);
        recorder.push(rec, stuttometer::RingLane::KERNEL);
    }

    std::vector<stuttometer::EtwEventRecord> buffer;
    uint64_t drops = 0;
    recorder.snapshot(from_qpc, to_qpc, buffer, &drops);

    STUTTO_ASSERT(drops == 0);
    STUTTO_ASSERT(buffer.size() == 12);

    size_t user_count = 0;
    size_t kernel_count = 0;
    uint16_t first_tie_id = 0;
    uint16_t second_tie_id = 0;
    for (size_t i = 0; i < buffer.size(); ++i) {
        if (i > 0) {
            STUTTO_ASSERT(buffer[i].qpc_timestamp >= buffer[i - 1].qpc_timestamp);
        }
        if (buffer[i].pid == 4321) ++user_count;
        if (buffer[i].pid == 4) ++kernel_count;
        if (buffer[i].qpc_timestamp == from_qpc + 50000ULL) {
            if (first_tie_id == 0) first_tie_id = buffer[i].event_id;
            else second_tie_id = buffer[i].event_id;
        }
    }
    STUTTO_ASSERT(user_count == 10);
    STUTTO_ASSERT(kernel_count == 2);
    STUTTO_ASSERT(first_tie_id == 101 && second_tie_id == 102);

    std::cout << "  -> Dual-lane cross-session kernel-flush isolation PASSED.\n";
}

static void test_flight_recorder_exact_capacity_and_zero_guard() {
    std::cout << "[TEST] Running FlightRecorder exact-capacity & zero-capacity guard test...\n";
    stuttometer::FlightRecorder rec_zero(0);
    STUTTO_ASSERT(rec_zero.capacity() == 1);

    stuttometer::FlightRecorder rec_four(4);
    STUTTO_ASSERT(rec_four.capacity() == 4);
    for (uint64_t i = 0; i < 4; ++i) {
        stuttometer::EtwEventRecord ev{};
        ev.qpc_timestamp = 1000 + i;
        rec_four.push(ev);
    }
    STUTTO_ASSERT(rec_four.total_dropped_events() == 0);
    std::cout << "  -> Exact-capacity & zero-capacity guard PASSED.\n";
}

static void test_fixed_table_tombstone_reclamation_and_bounded_lookup() {
    std::cout << "[TEST] Running FixedInFlightTable tombstone reclamation & bounded lookup test...\n";
    stuttometer::FixedInFlightTable<uint64_t, 64> table;

    // Churn 10x capacity through insert + find_and_erase
    for (uint64_t k = 1; k <= 640; ++k) {
        STUTTO_ASSERT(table.insert(k, k * 10));
        uint64_t out = 0;
        STUTTO_ASSERT(table.find_and_erase(k, out));
        STUTTO_ASSERT(out == k * 10);
    }

    // Churn through insert + evict_stale down to 0 active entries (exercises quiescent sweep)
    for (uint64_t round = 0; round < 3; ++round) {
        for (uint64_t k = 1; k <= 32; ++k) {
            STUTTO_ASSERT(table.insert(1000 + round * 100 + k, 100));
        }
        const size_t evicted = table.evict_stale(5000, 100, [](const uint64_t& ts) { return ts; });
        STUTTO_ASSERT(evicted == 32);
    }

    // Insert 48 fresh keys and verify zero insertion failures and full lookup
    for (uint64_t k = 1; k <= 48; ++k) {
        STUTTO_ASSERT(table.insert(2000 + k, k));
    }
    STUTTO_ASSERT(table.insertion_failures() == 0);
    for (uint64_t k = 1; k <= 48; ++k) {
        uint64_t out = 0;
        STUTTO_ASSERT(table.lookup(2000 + k, out));
        STUTTO_ASSERT(out == k);
    }

    // Bounded lookup under continuous same-key updates
    stuttometer::FixedInFlightTable<uint64_t, 64> hot_table;
    STUTTO_ASSERT(hot_table.insert(42, 1));
    std::atomic<bool> done{false};
    std::thread updater([&]() {
        for (uint64_t i = 2; i <= 50000; ++i) {
            hot_table.insert(42, i);
        }
        done.store(true, std::memory_order_release);
    });
    uint64_t last_seen = 0;
    while (!done.load(std::memory_order_acquire)) {
        uint64_t val = 0;
        if (hot_table.lookup(42, val)) {
            STUTTO_ASSERT(val >= last_seen);
            last_seen = val;
        }
    }
    updater.join();

    std::cout << "  -> FixedInFlightTable tombstone reclamation & bounded lookup PASSED.\n";
}

static void test_fixed_table_active_pin_and_zero_empty_recovery() {
    std::cout << "[TEST] Running FixedInFlightTable pinned-active tombstone sweep & concurrent lookup (M-3)...\n";
    stuttometer::FixedInFlightTable<uint64_t, 64> table;

    // Pin 4 active fresh keys (timestamp = 10000) so active_count_ never drops to 0
    for (uint64_t pk = 1; pk <= 4; ++pk) {
        STUTTO_ASSERT(table.insert(900000 + pk, 10000));
    }

    // Fill remaining 60 slots with stale keys, evict them to tombstones (zero STATE_EMPTY left),
    // and repeat across multiple rounds while a reader concurrently looks up the pinned keys.
    std::atomic<bool> stop{false};
    std::atomic<bool> lost_pin{false};
    std::thread reader([&]() {
        while (!stop.load(std::memory_order_acquire)) {
            for (uint64_t pk = 1; pk <= 4; ++pk) {
                uint64_t val = 0;
                if (!table.lookup(900000 + pk, val) || val != 10000) {
                    lost_pin.store(true, std::memory_order_release);
                    return;
                }
            }
        }
    });

    for (uint64_t round = 0; round < 5; ++round) {
        for (uint64_t k = 1; k <= 60; ++k) {
            STUTTO_ASSERT(table.insert(1000 + round * 1000 + k, 100));
        }
        const size_t evicted = table.evict_stale(5000, 100, [](const uint64_t& ts) { return ts; });
        STUTTO_ASSERT(evicted == 60);
    }
    stop.store(true, std::memory_order_release);
    reader.join();

    STUTTO_ASSERT(!lost_pin.load(std::memory_order_acquire));
    STUTTO_ASSERT(table.insertion_failures() == 0);
    for (uint64_t pk = 1; pk <= 4; ++pk) {
        uint64_t val = 0;
        STUTTO_ASSERT(table.lookup(900000 + pk, val) && val == 10000);
    }
    std::cout << "  -> Pinned-active tombstone sweep & zero-empty ring recovery PASSED.\n";
}

static void test_flight_recorder_concurrent_lapping_checksum() {
    std::cout << "[TEST] Running FlightRecorder concurrent lapping Boehm seqlock checksum & drop-count test...\n";

    stuttometer::FlightRecorder recorder(64, 10000000ULL);
    std::atomic<bool> stop{false};
    std::atomic<uint64_t> global_seq{1};

    auto writer_fn = [&]() {
        while (!stop.load(std::memory_order_relaxed)) {
            const uint64_t s = global_seq.fetch_add(1, std::memory_order_relaxed);
            stuttometer::EtwEventRecord rec{};
            rec.qpc_timestamp = 1000000ULL + s;
            rec.auxiliary_data = s ^ 0xA5A5A5A55A5A5A5AULL;
            rec.payload.routine_addr = (s * 0x9E3779B97F4A7C15ULL) ^ 0xCAFEBABEDEADBEEFULL;
            rec.duration_us = static_cast<uint32_t>(s ^ 0x13579BDFU);
            rec.pid = static_cast<uint32_t>((s * 3) & 0xFFFFFFFFU);
            rec.tid = static_cast<uint32_t>((s * 7) & 0xFFFFFFFFU);
            rec.category = static_cast<uint16_t>((s % 20) + 1);
            rec.flags = static_cast<uint16_t>((s * 13) & 0xFFFFU);
            rec.event_id = static_cast<uint16_t>((s * 17) & 0xFFFFU);
            rec.cpu_index = static_cast<uint8_t>(s & 0xFFU);
            rec.opcode = static_cast<uint8_t>((s >> 8) & 0xFFU);
            recorder.push(rec);
        }
    };

    std::thread w1(writer_fn);
    std::thread w2(writer_fn);

    // Wait for writers to start populating the ring before taking concurrent snapshots
    while (global_seq.load(std::memory_order_acquire) < 128) {
        std::this_thread::yield();
    }

    uint64_t total_verified = 0;
    uint64_t total_drops = 0;
    std::vector<stuttometer::EtwEventRecord> snap;
    for (int iter = 0; iter < 500; ++iter) {
        const uint64_t cur = global_seq.load(std::memory_order_relaxed);
        const uint64_t hi = 1000000ULL + cur + 1000ULL;
        const uint64_t lo = (hi > 2000ULL) ? (hi - 2000ULL) : 0ULL;
        uint64_t drops = 0;
        recorder.snapshot(lo, hi, snap, &drops);
        total_drops += drops;
        for (const auto& rec : snap) {
            STUTTO_ASSERT(rec.qpc_timestamp >= 1000000ULL);
            const uint64_t s = rec.qpc_timestamp - 1000000ULL;
            STUTTO_ASSERT(rec.auxiliary_data == (s ^ 0xA5A5A5A55A5A5A5AULL));
            STUTTO_ASSERT(rec.payload.routine_addr == ((s * 0x9E3779B97F4A7C15ULL) ^ 0xCAFEBABEDEADBEEFULL));
            STUTTO_ASSERT(rec.duration_us == static_cast<uint32_t>(s ^ 0x13579BDFU));
            STUTTO_ASSERT(rec.pid == static_cast<uint32_t>((s * 3) & 0xFFFFFFFFU));
            STUTTO_ASSERT(rec.tid == static_cast<uint32_t>((s * 7) & 0xFFFFFFFFU));
            STUTTO_ASSERT(rec.category == static_cast<uint16_t>((s % 20) + 1));
            STUTTO_ASSERT(rec.flags == static_cast<uint16_t>((s * 13) & 0xFFFFU));
            STUTTO_ASSERT(rec.event_id == static_cast<uint16_t>((s * 17) & 0xFFFFU));
            STUTTO_ASSERT(rec.cpu_index == static_cast<uint8_t>(s & 0xFFU));
            STUTTO_ASSERT(rec.opcode == static_cast<uint8_t>((s >> 8) & 0xFFU));
            ++total_verified;
        }
    }

    stop.store(true, std::memory_order_release);
    w1.join();
    w2.join();

    STUTTO_ASSERT(total_verified > 0 || total_drops > 0);
    std::cout << "  -> Concurrent lapping checksum PASSED (verified=" << total_verified
              << ", reader_drops=" << total_drops << ", producer_drops="
              << recorder.total_dropped_events() << ").\n";
}

static void test_wait_free_seqlock_table_checksum_stress() {
    std::cout << "[TEST] Running WaitFreeSeqlockTable Boehm C++20 concurrent checksum stress test...\n";

    struct Payload64 {
        uint64_t seq{0};
        uint64_t w1{0};
        uint64_t w2{0};
        uint64_t w3{0};
        uint64_t w4{0};
        uint64_t w5{0};
        uint64_t w6{0};
        uint64_t checksum{0};
    };
    static_assert(sizeof(Payload64) == 64);

    stuttometer::internal::WaitFreeSeqlockTable<Payload64, 64, 4> table;
    STUTTO_ASSERT(!table.insert(0, Payload64{}));
    STUTTO_ASSERT(table.insertion_failures() == 1);
    Payload64 dummy{};
    STUTTO_ASSERT(!table.lookup(0, dummy));

    std::atomic<bool> stop{false};
    std::atomic<uint64_t> verified{0};
    std::atomic<uint64_t> torn{0};

    std::thread writer([&]() {
        for (uint64_t i = 1; i <= 40000 || verified.load(std::memory_order_acquire) < 2000; ++i) {
            const uint64_t key = (i % 48) + 1;
            Payload64 p{};
            p.seq = i;
            p.w1 = i * 3ULL;
            p.w2 = i * 7ULL;
            p.w3 = i ^ 0xA5A5A5A55A5A5A5AULL;
            p.w4 = i * 13ULL;
            p.w5 = i * 17ULL;
            p.w6 = key;
            p.checksum = p.seq ^ p.w1 ^ p.w2 ^ p.w3 ^ p.w4 ^ p.w5 ^ p.w6;
            STUTTO_ASSERT(table.insert(key, p));
            if (i >= 300000) break;
        }
    });

    std::vector<std::thread> readers;
    for (int r = 0; r < 4; ++r) {
        readers.emplace_back([&]() {
            while (!stop.load(std::memory_order_acquire)) {
                for (uint64_t k = 1; k <= 48; ++k) {
                    Payload64 out{};
                    if (table.lookup(k, out)) {
                        const uint64_t expected = out.seq ^ out.w1 ^ out.w2 ^ out.w3 ^ out.w4 ^ out.w5 ^ out.w6;
                        if (out.checksum != expected || out.w6 != k) {
                            torn.fetch_add(1, std::memory_order_relaxed);
                        } else {
                            verified.fetch_add(1, std::memory_order_relaxed);
                        }
                    }
                }
            }
        });
    }

    writer.join();
    stop.store(true, std::memory_order_release);
    for (auto& rd : readers) rd.join();

    STUTTO_ASSERT(torn.load() == 0);
    STUTTO_ASSERT(verified.load() >= 2000);

    // Post-quiescence clear() resets all entries and insertion_failures
    table.clear();
    STUTTO_ASSERT(table.insertion_failures() == 0);
    for (uint64_t k = 1; k <= 48; ++k) {
        STUTTO_ASSERT(!table.lookup(k, dummy));
    }

    std::cout << "  -> WaitFreeSeqlockTable checksum stress PASSED ("
              << verified.load() << " reads verified, 0 torn).\n";
}

static void test_fixed_table_pinned_active_find_and_erase_tombstone_saturation() {
    std::cout << "[TEST] Running FixedInFlightTable pinned-active find_and_erase() tombstone saturation test (AUDIT-05)...\n";
    stuttometer::FixedInFlightTable<uint64_t, 64> table;

    // Pin 4 active keys so active_count_ never reaches 0
    for (uint64_t pk = 1; pk <= 4; ++pk) {
        STUTTO_ASSERT(table.insert(900000 + pk, pk * 100));
    }

    // Repeatedly insert + find_and_erase transient keys WITHOUT ever calling evict_stale().
    // tombstones_created_ must trigger maybe_sweep_tombstones() so the table never wedges.
    for (uint64_t round = 0; round < 20; ++round) {
        for (uint64_t k = 1; k <= 50; ++k) {
            const uint64_t key = 1000 + round * 100 + k;
            STUTTO_ASSERT(table.insert(key, key));
        }
        for (uint64_t k = 1; k <= 50; ++k) {
            const uint64_t key = 1000 + round * 100 + k;
            uint64_t out = 0;
            STUTTO_ASSERT(table.find_and_erase(key, out) && out == key);
        }
    }

    STUTTO_ASSERT(table.insertion_failures() == 0);
    for (uint64_t pk = 1; pk <= 4; ++pk) {
        uint64_t val = 0;
        STUTTO_ASSERT(table.lookup(900000 + pk, val) && val == pk * 100);
    }
    std::cout << "  -> Pinned-active find_and_erase() tombstone saturation PASSED.\n";
}

static void test_set_associative_cache_upsert_peek_erase_if_for_each() {
    std::cout << "[TEST] Running SetAssociativeCache upsert/peek/erase_if/for_each unit tests...\n";
    stuttometer::internal::SetAssociativeCache<uint64_t, 16, 4> cache;

    // Key 0 rejected
    STUTTO_ASSERT(!cache.upsert(0, 42, [](uint64_t& v) { v += 1; }));
    STUTTO_ASSERT(cache.insertion_failures() == 1);

    // Upsert new key + in-place update existing key
    STUTTO_ASSERT(cache.upsert(10, 100, [](uint64_t& v) { v += 5; }));
    uint64_t val = 0;
    STUTTO_ASSERT(cache.peek(10, val) && val == 105);
    STUTTO_ASSERT(cache.upsert(10, 999, [](uint64_t& v) { v += 10; }));
    STUTTO_ASSERT(cache.peek(10, val) && val == 115);

    // for_each visits all occupied entries
    STUTTO_ASSERT(cache.insert(20, 200));
    STUTTO_ASSERT(cache.insert(30, 300));
    uint64_t sum = 0;
    size_t count = 0;
    cache.for_each([&](uint64_t /*k*/, uint64_t& v) {
        sum += v;
        ++count;
    });
    STUTTO_ASSERT(count == 3 && sum == 615);

    // erase_if removes matching entries only
    const size_t erased = cache.erase_if([](const uint64_t& v) { return v >= 200; });
    STUTTO_ASSERT(erased == 2);
    STUTTO_ASSERT(cache.peek(10, val) && val == 115);
    STUTTO_ASSERT(!cache.peek(20, val));
    STUTTO_ASSERT(!cache.peek(30, val));

    std::cout << "  -> SetAssociativeCache upsert/peek/erase_if/for_each PASSED.\n";
}

static void test_fixed_table_atomic_words_non_aligned_pod() {
    std::cout << "[TEST] Audit Finding 4: FixedInFlightTable Boehm atomic-word seqlock (non-8-byte-multiple POD)...\n";
    struct OddPod {
        uint64_t a{0};
        uint64_t b{0};
        uint32_t c{0};
        uint8_t  tag{0};
        // sizeof == 21 (padded to 24), non-8-byte-multiple data fields
    };
    static_assert(std::is_trivially_copyable_v<OddPod>);

    stuttometer::FixedInFlightTable<OddPod, 64> table;
    constexpr uint64_t SENTINEL_A = 0xDEADBEEFCAFEBABEULL;
    constexpr uint64_t SENTINEL_B = 0x1122334455667788ULL;

    // Verify lookup() leaves out_val untouched on miss
    OddPod miss_out{SENTINEL_A, SENTINEL_B, 0x12345678U, 0xAB};
    STUTTO_ASSERT(!table.lookup(999, miss_out));
    STUTTO_ASSERT(miss_out.a == SENTINEL_A && miss_out.b == SENTINEL_B &&
                  miss_out.c == 0x12345678U && miss_out.tag == 0xAB);

    // Concurrent single-inserter (insert + update + upsert) + evict_stale + multiple lookup readers
    std::atomic<bool> stop{false};
    std::atomic<bool> torn_detected{false};
    constexpr uint64_t BASE_KEY = 42;
    table.insert(BASE_KEY, OddPod{1, ~1ULL, 1U, 1});

    std::thread writer([&]() {
        for (uint64_t i = 2; i <= 20000; ++i) {
            if (i % 3 == 0) {
                table.update(BASE_KEY, [i](OddPod& v) {
                    v.a = i;
                    v.b = ~i;
                    v.c = static_cast<uint32_t>(i & 0xFFFFFFFFULL);
                    v.tag = static_cast<uint8_t>(i & 0xFFU);
                });
            } else if (i % 3 == 1) {
                table.upsert(BASE_KEY, OddPod{0, 0, 0, 0}, [i](OddPod& v) {
                    v.a = i;
                    v.b = ~i;
                    v.c = static_cast<uint32_t>(i & 0xFFFFFFFFULL);
                    v.tag = static_cast<uint8_t>(i & 0xFFU);
                });
            } else {
                table.insert(BASE_KEY, OddPod{i, ~i, static_cast<uint32_t>(i & 0xFFFFFFFFULL), static_cast<uint8_t>(i & 0xFFU)});
            }
        }
        stop.store(true, std::memory_order_release);
    });

    std::thread evictor([&]() {
        while (!stop.load(std::memory_order_acquire)) {
            table.evict_stale(1000000ULL, 999999ULL, [](const OddPod& v) { return v.a; });
        }
    });

    std::vector<std::thread> readers;
    for (int r = 0; r < 2; ++r) {
        readers.emplace_back([&]() {
            while (!stop.load(std::memory_order_acquire)) {
                OddPod out{SENTINEL_A, SENTINEL_B, 0xCAFEBABEU, 0xCD};
                if (table.lookup(BASE_KEY, out)) {
                    if (out.b != ~out.a ||
                        out.c != static_cast<uint32_t>(out.a & 0xFFFFFFFFULL) ||
                        out.tag != static_cast<uint8_t>(out.a & 0xFFU)) {
                        torn_detected.store(true, std::memory_order_relaxed);
                    }
                } else {
                    if (out.a != SENTINEL_A || out.b != SENTINEL_B ||
                        out.c != 0xCAFEBABEU || out.tag != 0xCD) {
                        torn_detected.store(true, std::memory_order_relaxed);
                    }
                }
            }
        });
    }

    writer.join();
    evictor.join();
    for (auto& t : readers) t.join();
    STUTTO_ASSERT(!torn_detected.load());
    std::cout << "  -> FixedInFlightTable Boehm atomic-word seqlock PASSED.\n";
}

int main() {
    std::cout << "=== Stuttometer Flight Recorder & Concurrency Tests ===\n";
    try {
        test_struct_size();
        test_fixed_in_flight_table_and_eviction();
        test_fixed_table_same_key_contention();
        test_fixed_table_aba_turnover_safety();
        test_fixed_table_concurrent_lookup_seqlock();
        test_trigger_engine_concurrency_and_claimed_state();
        test_trigger_engine_watchdog_zero_post_window();
        test_flight_recorder_wraparound();
        test_flight_recorder_reverse_snapshot_bounds();
        test_flight_recorder_capacity_extremes();
        test_flight_recorder_in_place_capacity_retention();
        test_flight_recorder_in_place_prepopulated_reset();
        test_flight_recorder_hybrid_cushion_early_break();
        test_flight_recorder_stable_sort_ticket_ordering();
        test_flight_recorder_lapped_slot_drop_count();
        test_multithreaded_flight_recorder();
        test_driver_symbol_resolver_thread_safety();
        test_driver_symbol_resolver_span_cap_and_overflow();
        test_flight_recorder_capacity_scaled_cushion();
        test_flight_recorder_dual_lane_cross_session_flush();
        test_flight_recorder_exact_capacity_and_zero_guard();
        test_fixed_table_tombstone_reclamation_and_bounded_lookup();
        test_fixed_table_active_pin_and_zero_empty_recovery();
        test_flight_recorder_concurrent_lapping_checksum();
        test_wait_free_seqlock_table_checksum_stress();
        test_fixed_table_pinned_active_find_and_erase_tombstone_saturation();
        test_set_associative_cache_upsert_peek_erase_if_for_each();
        test_fixed_table_atomic_words_non_aligned_pod();
        std::cout << ">>> All Flight Recorder tests PASSED! <<<\n\n";
        return 0;
    } catch (const std::exception& e) {
        std::cerr << "\n[TEST FAILED] Exception: " << e.what() << "\n";
        return 1;
    }
}
