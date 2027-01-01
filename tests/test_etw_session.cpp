#include "test_common.hpp"
#include "test_alloc_guard.hpp"
#include "stuttometer/etw_session.hpp"
#include "stuttometer/internal/set_associative_cache.hpp"
#include "stuttometer/flight_recorder.hpp"
#include "stuttometer/trigger_engine.hpp"
#include "stuttometer/privilege_utils.hpp"
#include "stuttometer/ndjson_writer.hpp"
#include "stuttometer/internal/timebase.hpp"
#include "stuttometer/internal/etw_kernel_opcodes.hpp"
#include "stuttometer/internal/session_helpers.hpp"
#include <tdh.h>
#include <unordered_set>
#include <vector>
#include <filesystem>
#include <sstream>
#include <fstream>

using namespace stuttometer;

static void push_present_start(
    stuttometer::EtwSessionManager& mgr,
    uint16_t event_id,
    uint32_t pid,
    uint32_t tid,
    uint64_t timestamp_qpc,
    uint64_t swapchain_ptr)
{
    EVENT_RECORD ev{};
    ev.UserContext = &mgr;
    ev.EventHeader.ProviderId = stuttometer::DXGI_PROVIDER_GUID;
    ev.EventHeader.EventDescriptor.Id = event_id;
    ev.EventHeader.ProcessId = pid;
    ev.EventHeader.ThreadId = tid;
    ev.EventHeader.TimeStamp.QuadPart = static_cast<LONGLONG>(timestamp_qpc);
    ev.UserData = &swapchain_ptr;
    ev.UserDataLength = sizeof(swapchain_ptr);
    stuttometer::EtwSessionManager::on_event_record(&ev);
}

static void push_present_stop(
    stuttometer::EtwSessionManager& mgr,
    uint16_t event_id,
    uint32_t pid,
    uint32_t tid,
    uint64_t timestamp_qpc)
{
    uint32_t result_ok = 0;
    EVENT_RECORD ev{};
    ev.UserContext = &mgr;
    ev.EventHeader.ProviderId = stuttometer::DXGI_PROVIDER_GUID;
    ev.EventHeader.EventDescriptor.Id = event_id;
    ev.EventHeader.ProcessId = pid;
    ev.EventHeader.ThreadId = tid;
    ev.EventHeader.TimeStamp.QuadPart = static_cast<LONGLONG>(timestamp_qpc);
    ev.UserData = &result_ok;
    ev.UserDataLength = sizeof(result_ok);
    stuttometer::EtwSessionManager::on_event_record(&ev);
}

static void test_session_manager_initial_state() {
    std::cout << "[TEST] EtwSessionManager initial state and default config...\n";

    FlightRecorder recorder(1024);
    TriggerConfig trig_cfg;
    TriggerEngine engine(trig_cfg, get_qpc_frequency());

    EtwSessionConfig cfg;
    cfg.enable_dxgi = true;
    cfg.enable_audio = false;
    cfg.enable_kernel_dpc = false;
    cfg.enable_kernel_disk = false;
    cfg.enable_kernel_cswitch = false;

    EtwSessionManager mgr(recorder, engine, cfg);

    STUTTO_ASSERT(!mgr.is_running());
    STUTTO_ASSERT(!mgr.consumer_failed());
    STUTTO_ASSERT(!mgr.user_consumer_failed());
    STUTTO_ASSERT(!mgr.kernel_consumer_failed());
    STUTTO_ASSERT(mgr.events_lost() == 0);
    STUTTO_ASSERT(mgr.buffers_lost() == 0);
    STUTTO_ASSERT(mgr.unpaired_evictions() == 0);
    STUTTO_ASSERT(mgr.kernel_start_error() == 0);
    STUTTO_ASSERT(mgr.user_start_error() == 0);

    std::cout << "  -> Initial state assertions PASSED.\n";
}

static void test_swapchain_key_and_thread_key_uniqueness() {
    std::cout << "[TEST] Validating DXGI swapchain key & thread key injectivity and uniqueness...\n";

    // 1. Swapchain key injectivity across (pid, ptr)
    std::unordered_set<uint64_t> swapchain_hashes;
    const size_t num_pids = 100;
    const size_t num_ptrs = 100;

    for (uint32_t pid = 1; pid <= num_pids; ++pid) {
        for (uint64_t ptr_idx = 0; ptr_idx < num_ptrs; ++ptr_idx) {
            uint64_t ptr = (ptr_idx == 0) ? 0 : (0x00007FF700000000ULL + (ptr_idx * 0x1000));
            uint64_t h = stuttometer::make_swapchain_key(pid, ptr);

            STUTTO_ASSERT(h != 0);
            auto [it, inserted] = swapchain_hashes.insert(h);
            STUTTO_ASSERT(inserted); // Zero collisions
        }
    }

    // Explicit test for null swapchain and 0x1ULL sentinel fallback
    uint64_t h_null = stuttometer::make_swapchain_key(1234, 0);
    uint64_t h_sentinel = stuttometer::make_swapchain_key(1234, 0x1ULL);
    STUTTO_ASSERT(h_null == h_sentinel);

    // 2. Thread key injectivity across (pid, tid)
    std::unordered_set<uint64_t> thread_hashes;
    for (uint32_t pid = 1; pid <= num_pids; ++pid) {
        for (uint32_t tid = 1; tid <= 100; ++tid) {
            uint64_t tk = stuttometer::make_thread_key(pid, tid);
            STUTTO_ASSERT(tk != 0);
            auto [it, inserted] = thread_hashes.insert(tk);
            STUTTO_ASSERT(inserted);
        }
    }

    STUTTO_ASSERT(stuttometer::make_thread_key(0x12345678, 0x9ABCDEF0) != 0);
    STUTTO_ASSERT(stuttometer::make_thread_key(0x12345678, 0x9ABCDEF0) != stuttometer::make_thread_key(0x9ABCDEF0, 0x12345678));

    std::cout << "  -> Generated " << swapchain_hashes.size() << " unique swapchain keys and "
              << thread_hashes.size() << " thread keys with 0 collisions. PASSED.\n";
}

static void test_multithreaded_dxgi_present_pacing() {
    std::cout << "[TEST] Validating multi-threaded DXGI present pacing across worker threads...\n";

    const uint64_t qpc_freq = get_qpc_frequency();
    FlightRecorder recorder(1024);
    TriggerConfig trig_cfg;
    trig_cfg.target_pid = 5000;
    TriggerEngine engine(trig_cfg, qpc_freq);

    EtwSessionConfig cfg;
    cfg.enable_dxgi = true;

    EtwSessionManager mgr(recorder, engine, cfg);
    mgr.set_running_for_test(true);

    const uint64_t swapchain_ptr = 0x00007FF7ABCD0000ULL;
    const uint32_t pid = 5000;

    const uint64_t t1_start = 10000000ULL;
    const uint64_t t1_stop  = t1_start + ms_to_qpc_delta(0.5, qpc_freq);
    const uint64_t t2_start = t1_stop + ms_to_qpc_delta(16.0, qpc_freq);
    const uint64_t t2_stop  = t2_start + ms_to_qpc_delta(0.666, qpc_freq);

    // Frame 1 presented from Worker Thread 100
    // Event 42 (Present_Start) on Thread 100 at T=t1_start
    EVENT_RECORD ev42_t1{};
    ev42_t1.UserContext = &mgr;
    ev42_t1.EventHeader.ProviderId = DXGI_PROVIDER_GUID;
    ev42_t1.EventHeader.EventDescriptor.Id = 42;
    ev42_t1.EventHeader.ProcessId = pid;
    ev42_t1.EventHeader.ThreadId = 100;
    ev42_t1.EventHeader.TimeStamp.QuadPart = static_cast<LONGLONG>(t1_start);
    ev42_t1.UserData = const_cast<uint64_t*>(&swapchain_ptr);
    ev42_t1.UserDataLength = sizeof(swapchain_ptr);
    EtwSessionManager::on_event_record(&ev42_t1);

    // Event 43 (Present_Stop) on Thread 100 at T=t1_stop (0.5ms API duration)
    EVENT_RECORD ev43_t1{};
    ev43_t1.UserContext = &mgr;
    ev43_t1.EventHeader.ProviderId = DXGI_PROVIDER_GUID;
    ev43_t1.EventHeader.EventDescriptor.Id = 43;
    ev43_t1.EventHeader.ProcessId = pid;
    ev43_t1.EventHeader.ThreadId = 100;
    ev43_t1.EventHeader.TimeStamp.QuadPart = static_cast<LONGLONG>(t1_stop);
    uint32_t result_ok = 0;
    ev43_t1.UserData = &result_ok;
    ev43_t1.UserDataLength = sizeof(result_ok);
    EtwSessionManager::on_event_record(&ev43_t1);

    // Frame 2 presented from Worker Thread 200 (different thread, SAME swapchain)
    // Event 42 (Present_Start) on Thread 200 at T=t2_start
    EVENT_RECORD ev42_t2{};
    ev42_t2.UserContext = &mgr;
    ev42_t2.EventHeader.ProviderId = DXGI_PROVIDER_GUID;
    ev42_t2.EventHeader.EventDescriptor.Id = 42;
    ev42_t2.EventHeader.ProcessId = pid;
    ev42_t2.EventHeader.ThreadId = 200;
    ev42_t2.EventHeader.TimeStamp.QuadPart = static_cast<LONGLONG>(t2_start);
    ev42_t2.UserData = const_cast<uint64_t*>(&swapchain_ptr);
    ev42_t2.UserDataLength = sizeof(swapchain_ptr);
    EtwSessionManager::on_event_record(&ev42_t2);

    // Event 43 (Present_Stop) on Thread 200 at T=t2_stop
    EVENT_RECORD ev43_t2{};
    ev43_t2.UserContext = &mgr;
    ev43_t2.EventHeader.ProviderId = DXGI_PROVIDER_GUID;
    ev43_t2.EventHeader.EventDescriptor.Id = 43;
    ev43_t2.EventHeader.ProcessId = pid;
    ev43_t2.EventHeader.ThreadId = 200;
    ev43_t2.EventHeader.TimeStamp.QuadPart = static_cast<LONGLONG>(t2_stop);
    ev43_t2.UserData = &result_ok;
    ev43_t2.UserDataLength = sizeof(result_ok);
    EtwSessionManager::on_event_record(&ev43_t2);

    // Verify flight recorder has both Present_Stop completion events recorded
    uint64_t drops = 0;
    auto snap = recorder.snapshot(t1_start, t2_stop, &drops);
    STUTTO_ASSERT(drops == 0);
    STUTTO_ASSERT(snap.size() == 2);

    // Verify Event 43 completion on Thread 100 has auxiliary_data == 0 and API duration (~500us)
    STUTTO_ASSERT(snap[0].auxiliary_data == 0);
    STUTTO_ASSERT(snap[0].tid == 100);
    STUTTO_ASSERT(snap[0].duration_us >= 450 && snap[0].duration_us <= 550);

    // Verify Event 43 completion on Thread 200 has auxiliary_data == 0 and true inter-frame duration (~16666us = ~16.67ms)
    STUTTO_ASSERT(snap[1].auxiliary_data == 0);
    STUTTO_ASSERT(snap[1].tid == 200);
    STUTTO_ASSERT(snap[1].duration_us >= 16000 && snap[1].duration_us <= 17500);

    mgr.set_running_for_test(false);
    std::cout << "  -> Multi-threaded DXGI present pacing across worker threads PASSED.\n";
}

static void test_orphaned_present_stop_fallback() {
    std::cout << "[TEST] Validating orphaned Event 43 (Present_Stop without Start) fallback...\n";

    FlightRecorder recorder(1024);
    TriggerConfig trig_cfg;
    trig_cfg.target_pid = 5000;
    TriggerEngine engine(trig_cfg, 10000000);

    EtwSessionConfig cfg;
    cfg.enable_dxgi = true;

    EtwSessionManager mgr(recorder, engine, cfg);
    mgr.set_running_for_test(true);

    // Orphaned Event 43 on Thread 300 with no prior Event 42
    EVENT_RECORD ev43{};
    ev43.UserContext = &mgr;
    ev43.EventHeader.ProviderId = DXGI_PROVIDER_GUID;
    ev43.EventHeader.EventDescriptor.Id = 43;
    ev43.EventHeader.ProcessId = 5000;
    ev43.EventHeader.ThreadId = 300;
    ev43.EventHeader.TimeStamp.QuadPart = 10000000;
    uint32_t result_ok = 0;
    ev43.UserData = &result_ok;
    ev43.UserDataLength = sizeof(result_ok);
    EtwSessionManager::on_event_record(&ev43);

    // Verify Event 43 is pushed to flight recorder with auxiliary_data == 0
    uint64_t drops = 0;
    auto snap = recorder.snapshot(10000000, 10000000, &drops);
    STUTTO_ASSERT(drops == 0);
    STUTTO_ASSERT(snap.size() == 1);
    STUTTO_ASSERT(snap[0].auxiliary_data == 0);
    STUTTO_ASSERT(snap[0].category == static_cast<uint16_t>(EventCategory::DXGI));

    // Verify engine was NOT triggered and baseline was NOT polluted
    STUTTO_ASSERT(engine.current_state() == TriggerState::ARMED);
    STUTTO_ASSERT(engine.suppressed_trigger_count() == 0);

    mgr.set_running_for_test(false);
    std::cout << "  -> Orphaned Present_Stop fallback PASSED.\n";
}

static void test_session_manager_lifecycle_stop() {
    std::cout << "[TEST] EtwSessionManager safe stop and cleanup on unstarted session...\n";

    FlightRecorder recorder(1024);
    TriggerConfig trig_cfg;
    TriggerEngine engine(trig_cfg, get_qpc_frequency());
    EtwSessionConfig cfg;

    EtwSessionManager mgr(recorder, engine, cfg);
    // Calling stop() on unstarted session should be a safe no-op
    mgr.stop();
    STUTTO_ASSERT(!mgr.is_running());

    std::cout << "  -> Unstarted session stop() PASSED.\n";
}

static void test_fixed_table_tombstone_collision_and_update() {
    std::cout << "[TEST] Validating FixedInFlightTable open-addressing tombstone reuse & duplicate prevention...\n";

    FixedInFlightTable<uint64_t, 64> table;

    // Step 1: Insert key 100 and key 200
    STUTTO_ASSERT(table.insert(100, 1000));
    STUTTO_ASSERT(table.insert(200, 2000));

    // Step 2: Erase key 100 -> converts slot for key 100 to TOMBSTONE
    uint64_t val = 0;
    STUTTO_ASSERT(table.find_and_erase(100, val));
    STUTTO_ASSERT(val == 1000);

    // Step 3: Re-insert key 200 with new value 2500
    // Under open-addressing, it MUST update existing key 200 and NOT create a duplicate in slot 0
    STUTTO_ASSERT(table.insert(200, 2500));

    // Step 4: Verify lookup of key 200 gets 2500
    uint64_t val_lookup = 0;
    STUTTO_ASSERT(table.lookup(200, val_lookup));
    STUTTO_ASSERT(val_lookup == 2500);

    // Step 5: Erase key 200
    STUTTO_ASSERT(table.find_and_erase(200, val));
    STUTTO_ASSERT(val == 2500);

    // Step 6: Verify table no longer has key 200 (no duplicate was left behind)
    STUTTO_ASSERT(!table.lookup(200, val_lookup));
    STUTTO_ASSERT(!table.find_and_erase(200, val));

    // Step 7: Test multiple insertions and deletions with tombstone recycling
    for (uint64_t i = 1; i <= 30; ++i) {
        STUTTO_ASSERT(table.insert(i, i * 10));
    }
    for (uint64_t i = 1; i <= 15; ++i) {
        STUTTO_ASSERT(table.find_and_erase(i, val));
        STUTTO_ASSERT(val == i * 10);
    }
    for (uint64_t i = 31; i <= 45; ++i) {
        STUTTO_ASSERT(table.insert(i, i * 10)); // Re-uses tombstones
    }
    for (uint64_t i = 16; i <= 45; ++i) {
        STUTTO_ASSERT(table.find_and_erase(i, val));
        STUTTO_ASSERT(val == i * 10);
    }
    for (uint64_t i = 1; i <= 45; ++i) {
        STUTTO_ASSERT(!table.lookup(i, val_lookup));
    }

    std::cout << "  -> FixedInFlightTable tombstone reuse & collision assertions PASSED.\n";
}

static void test_packed_atomic_target_state() {
    std::cout << "[TEST] Running TriggerEngine packed 64-bit atomic target filtering test...\n";

    stuttometer::TriggerConfig cfg;
    cfg.target_pid = 1234;
    cfg.target_process_name = "game.exe";

    stuttometer::TriggerEngine engine(cfg, 10000000);
    STUTTO_ASSERT(engine.active_target_pid() == 1234);
    STUTTO_ASSERT(!engine.is_target_waiting());

    // Test transition to waiting state
    engine.update_target_pid(0, true);
    STUTTO_ASSERT(engine.active_target_pid() == 0);
    STUTTO_ASSERT(engine.is_target_waiting());

    // Test transition back to active PID
    engine.update_target_pid(5678, false);
    STUTTO_ASSERT(engine.active_target_pid() == 5678);
    STUTTO_ASSERT(!engine.is_target_waiting());

    // Test dynamic vblank interval accessor: unset vblank_interval_ms falls back to 60Hz (not present_threshold_ms)
    STUTTO_ASSERT(engine.vblank_interval_ms() > 0.0);
    cfg.present_threshold_ms = 8.33; // 120 FPS manual floor
    cfg.vblank_interval_ms = 0.0;
    stuttometer::TriggerEngine engine120(cfg, 10000000);
    STUTTO_ASSERT(std::abs(engine120.vblank_interval_ms() - stuttometer::DEFAULT_60HZ_VBLANK_MS) < 0.01);

    // Explicit vblank_interval_ms overrides present_threshold_ms
    cfg.present_threshold_ms = 16.67;
    cfg.vblank_interval_ms = 4.167; // 240 Hz
    stuttometer::TriggerEngine engine240(cfg, 10000000);
    STUTTO_ASSERT(std::abs(engine240.vblank_interval_ms() - 4.167) < 0.001);

    std::cout << "  -> TriggerEngine packed 64-bit atomic state and vblank interval tests PASSED.\n";
}

static void test_thread_switch_out_table() {
    std::cout << "[TEST] Validating FixedInFlightTable with ThreadSwitchOut struct...\n";

    FixedInFlightTable<ThreadSwitchOut, 64> table;
    const uint32_t tid_voluntary = 1001;
    const uint32_t tid_involuntary = 1002;

    // Insert switch-out state for voluntary sleep (state 5 = Waiting)
    ThreadSwitchOut so_vol{ 1000000ULL, 4000, 5 };
    STUTTO_ASSERT(table.insert(tid_voluntary, so_vol));

    // Insert switch-out state for involuntary preemption (state 2 = Running/Ready)
    ThreadSwitchOut so_invol{ 2000000ULL, 4000, 2 };
    STUTTO_ASSERT(table.insert(tid_involuntary, so_invol));

    // Retrieve voluntary thread
    ThreadSwitchOut out{};
    STUTTO_ASSERT(table.find_and_erase(tid_voluntary, out));
    STUTTO_ASSERT(out.qpc == 1000000ULL);
    STUTTO_ASSERT(out.pid == 4000);
    STUTTO_ASSERT(out.wait_state == 5);

    // Retrieve involuntary thread
    STUTTO_ASSERT(table.find_and_erase(tid_involuntary, out));
    STUTTO_ASSERT(out.qpc == 2000000ULL);
    STUTTO_ASSERT(out.pid == 4000);
    STUTTO_ASSERT(out.wait_state == 2);

    std::cout << "  -> ThreadSwitchOut table insertion and retrieval PASSED.\n";
}

static void test_session_manager_insertion_failures() {
    std::cout << "[TEST] Validating table insertion failure aggregation...\n";

    FlightRecorder recorder(1024);
    TriggerConfig trig_cfg;
    TriggerEngine engine(trig_cfg, get_qpc_frequency());
    EtwSessionConfig cfg;

    EtwSessionManager mgr(recorder, engine, cfg);
    STUTTO_ASSERT(mgr.insertion_failures() == 0);
    STUTTO_ASSERT(mgr.unpaired_evictions() == 0);
    const ProviderStatus ps = mgr.provider_status();
    STUTTO_ASSERT(!ps.dxgi_enabled);
    STUTTO_ASSERT(!ps.kernel_dpc_enabled);

    std::cout << "  -> Insertion failure initial zero assertions and ProviderStatus smoke test PASSED.\n";
}

static void test_fixed_table_concurrent_tombstone_stress() {
    std::cout << "[TEST] Stress testing FixedInFlightTable concurrent insert/erase tombstone reuse...\n";

    FixedInFlightTable<uint64_t, 128> table;
    constexpr int NUM_THREADS = 8;
    constexpr int ITERS_PER_THREAD = 5000;
    std::atomic<bool> start_flag{false};
    std::atomic<uint64_t> successful_pairs{0};

    std::vector<std::thread> workers;
    for (int t = 0; t < NUM_THREADS; ++t) {
        workers.emplace_back([&, t]() {
            while (!start_flag.load(std::memory_order_acquire)) {
                std::this_thread::yield();
            }
            for (int i = 1; i <= ITERS_PER_THREAD; ++i) {
                // Use overlapping keys to force heavy collision and tombstone reuse
                uint64_t key = (static_cast<uint64_t>((t % 4) * 1000) + (i % 32)) + 1;
                uint64_t val = (static_cast<uint64_t>(t) << 32) | static_cast<uint64_t>(i);
                if (table.insert(key, val)) {
                    uint64_t out_val = 0;
                    if (table.find_and_erase(key, out_val)) {
                        successful_pairs.fetch_add(1, std::memory_order_relaxed);
                    }
                }
            }
        });
    }

    start_flag.store(true, std::memory_order_release);
    for (auto& w : workers) {
        w.join();
    }

    std::cout << "  -> Completed " << successful_pairs.load() << " atomic insert/erase cycles under heavy concurrency. PASSED.\n";
}

static void test_fixed_table_in_place_update() {
    std::cout << "[TEST] Validating FixedInFlightTable in-place update() under multi-threaded concurrency...\n";

    struct CounterVal {
        uint64_t counter{0};
    };

    FixedInFlightTable<CounterVal, 64> table;
    STUTTO_ASSERT(table.insert(100, CounterVal{0}));

    constexpr int NUM_THREADS = 4;
    constexpr int ITERS_PER_THREAD = 2500;
    std::atomic<bool> start_flag{false};

    std::vector<std::thread> workers;
    workers.reserve(NUM_THREADS);
    for (int t = 0; t < NUM_THREADS; ++t) {
        workers.emplace_back([&]() {
            while (!start_flag.load(std::memory_order_acquire)) {
                std::this_thread::yield();
            }
            for (int i = 0; i < ITERS_PER_THREAD; ++i) {
                while (!table.update(100, [](CounterVal& val) {
                    ++val.counter;
                })) {
                    std::this_thread::yield();
                }
            }
        });
    }

    start_flag.store(true, std::memory_order_release);
    for (auto& w : workers) {
        w.join();
    }

    CounterVal final_val{};
    STUTTO_ASSERT(table.lookup(100, final_val));
    STUTTO_ASSERT(final_val.counter == static_cast<uint64_t>(NUM_THREADS * ITERS_PER_THREAD));

    // Verify key 0 rejection and non-existent key handling
    STUTTO_ASSERT(!table.update(0, [](CounterVal& val) { ++val.counter; }));
    STUTTO_ASSERT(!table.update(999, [](CounterVal& val) { ++val.counter; }));

    std::cout << "  -> FixedInFlightTable update() atomic increment concurrency (" << final_val.counter << " ops) PASSED.\n";
}

static void test_fixed_table_key_zero_rejection() {
    std::cout << "[TEST] Validating FixedInFlightTable key 0 rejection...\n";
    FixedInFlightTable<uint64_t, 64> table;
    STUTTO_ASSERT(!table.insert(0, 12345));
    STUTTO_ASSERT(table.insertion_failures() == 1);
    std::cout << "  -> Key 0 rejection PASSED.\n";
}

static void test_calculate_effective_present_duration() {
    std::cout << "[TEST] Validating calculate_effective_present_duration inter-frame delta logic...\n";

    const uint64_t qpc_freq = get_qpc_frequency();

    // 1. First Frame on Swapchain (Baseline Initialization)
    uint64_t t1 = ms_to_qpc_delta(1000.0, qpc_freq);
    uint64_t t1_start = t1 - ms_to_qpc_delta(0.2, qpc_freq);
    PresentDeltaResult r1 = calculate_effective_present_duration(t1, 0, t1_start, qpc_freq);
    STUTTO_ASSERT(r1.is_baseline_reset == true);
    STUTTO_ASSERT(r1.effective_dur_us == 200); // 0.2ms API duration

    // 2. Normal 200 FPS Frame (5.0ms delta)
    uint64_t t2 = t1 + ms_to_qpc_delta(5.0, qpc_freq);
    uint64_t t2_start = t2 - ms_to_qpc_delta(0.2, qpc_freq);
    PresentDeltaResult r2 = calculate_effective_present_duration(t2, t1, t2_start, qpc_freq);
    STUTTO_ASSERT(r2.is_baseline_reset == false);
    STUTTO_ASSERT(r2.effective_dur_us == 5000); // 5.0ms delta

    // 3. In-Game Stutter Frame (50.0ms delta / 20 FPS drop)
    uint64_t t3 = t2 + ms_to_qpc_delta(50.0, qpc_freq);
    uint64_t t3_start = t3 - ms_to_qpc_delta(0.3, qpc_freq);
    PresentDeltaResult r3 = calculate_effective_present_duration(t3, t2, t3_start, qpc_freq);
    STUTTO_ASSERT(r3.is_baseline_reset == false);
    STUTTO_ASSERT(r3.effective_dur_us == 50000); // 50.0ms true stutter duration

    // 4. Alt-Tab / Long Pause Ceiling (> 2.0s pause)
    uint64_t t4 = t3 + ms_to_qpc_delta(3000.0, qpc_freq); // 3 seconds later (exceeds 2s ceiling)
    uint64_t t4_start = t4 - ms_to_qpc_delta(0.2, qpc_freq);
    PresentDeltaResult r4 = calculate_effective_present_duration(t4, t3, t4_start, qpc_freq);
    STUTTO_ASSERT(r4.is_baseline_reset == true); // Must re-seed baseline without triggering false stutter

    // 4b. 1.5s delta (does NOT exceed 2.0s ceiling -> is_baseline_reset == false)
    uint64_t t4b = t3 + ms_to_qpc_delta(1500.0, qpc_freq);
    uint64_t t4b_start = t4b - ms_to_qpc_delta(0.2, qpc_freq);
    PresentDeltaResult r4b = calculate_effective_present_duration(t4b, t3, t4b_start, qpc_freq);
    STUTTO_ASSERT(r4b.is_baseline_reset == false);

    // 5. API Duration Precedence (e.g. VSync wait took 25ms, delta was 5ms)
    uint64_t t5 = t4 + ms_to_qpc_delta(5.0, qpc_freq);
    uint64_t t5_start = t5 - ms_to_qpc_delta(25.0, qpc_freq);
    PresentDeltaResult r5 = calculate_effective_present_duration(t5, t4, t5_start, qpc_freq);
    STUTTO_ASSERT(r5.is_baseline_reset == false);
    STUTTO_ASSERT(r5.effective_dur_us == 25000); // Max(5ms, 25ms) = 25ms

    std::cout << "  -> calculate_effective_present_duration delta, ceiling, and baseline tests PASSED.\n";
}

static void test_guid_activity_id_validation() {
    std::cout << "[TEST] Validating activity_id_to_key() and D3D12/Antimalware ActivityId pairing...\n";

    // 1. Direct unit check on activity_id_to_key() (0 is reserved for empty table slots)
    const uint64_t null_key = activity_id_to_key(GUID_NULL);
    STUTTO_ASSERT(null_key != 0);
    STUTTO_ASSERT(null_key == activity_id_to_key(GUID_NULL)); // deterministic

    GUID g_data4_end{};
    g_data4_end.Data4[7] = 0x01;
    const uint64_t k_end = activity_id_to_key(g_data4_end);
    STUTTO_ASSERT(k_end != 0);
    STUTTO_ASSERT(k_end != null_key);
    STUTTO_ASSERT(k_end == activity_id_to_key(g_data4_end)); // deterministic

    GUID g_data4_mid{};
    g_data4_mid.Data4[1] = 0xFF;
    const uint64_t k_mid = activity_id_to_key(g_data4_mid);
    STUTTO_ASSERT(k_mid != 0);
    STUTTO_ASSERT(k_mid != null_key);
    STUTTO_ASSERT(k_mid != k_end);

    // 2. Real D3D12 PSO Create (Task 66) & Antimalware Scan (Task 1) through on_event_record()
    const uint64_t qpc_freq = get_qpc_frequency();
    FlightRecorder recorder(1024);
    TriggerConfig trig_cfg{};
    TriggerEngine engine(trig_cfg, qpc_freq);
    EtwSessionConfig sess_cfg{};
    sess_cfg.enable_d3d12 = true;
    sess_cfg.enable_antimalware = true;
    EtwSessionManager mgr(recorder, engine, sess_cfg);
    mgr.set_running_for_test(true);

    auto emit_ev = [&](const GUID& prov, uint16_t task, uint16_t id, uint8_t op,
                       const GUID& act, uint32_t tid, uint64_t qpc) {
        EVENT_RECORD ev{};
        ev.UserContext = &mgr;
        ev.EventHeader.ProviderId = prov;
        ev.EventHeader.ActivityId = act;
        ev.EventHeader.EventDescriptor.Task = task;
        ev.EventHeader.EventDescriptor.Id = id;
        ev.EventHeader.EventDescriptor.Opcode = op;
        ev.EventHeader.ProcessId = 4000;
        ev.EventHeader.ThreadId = tid;
        ev.EventHeader.TimeStamp.QuadPart = static_cast<LONGLONG>(qpc);
        EtwSessionManager::on_event_record(&ev);
    };

    const uint64_t t0 = 10000000ULL;
    // D3D12 Task 66 paired across different TIDs via non-null ActivityId (4 ms)
    const GUID d3d_act = { 0x11223344, 0x5566, 0x7788, { 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08 } };
    emit_ev(DIRECT3D12_PROVIDER_GUID, 66, 155, 1, d3d_act, 101, t0);
    emit_ev(DIRECT3D12_PROVIDER_GUID, 66, 156, 2, d3d_act, 202, t0 + ms_to_qpc_delta(4.0, qpc_freq));
    // D3D12 Task 66 fallback pairing by PID/TID when ActivityId is GUID_NULL (3 ms)
    emit_ev(DIRECT3D12_PROVIDER_GUID, 66, 155, 1, GUID_NULL, 303, t0 + ms_to_qpc_delta(10.0, qpc_freq));
    emit_ev(DIRECT3D12_PROVIDER_GUID, 66, 156, 2, GUID_NULL, 303, t0 + ms_to_qpc_delta(13.0, qpc_freq));
    // Antimalware Task 1 paired across different TIDs via non-null ActivityId (7 ms)
    const GUID am_act = { 0xAABBCCDD, 0x1234, 0x5678, { 0x90, 0xAB, 0xCD, 0xEF, 0x01, 0x23, 0x45, 0x67 } };
    emit_ev(ANTIMALWARE_ENGINE_GUID, 1, 1116, 1, am_act, 401, t0 + ms_to_qpc_delta(20.0, qpc_freq));
    emit_ev(ANTIMALWARE_ENGINE_GUID, 1, 1117, 2, am_act, 402, t0 + ms_to_qpc_delta(27.0, qpc_freq));

    mgr.set_running_for_test(false);
    auto snap = recorder.snapshot(t0, t0 + ms_to_qpc_delta(40.0, qpc_freq));
    STUTTO_ASSERT(snap.size() == 3);
    STUTTO_ASSERT(snap[0].category == static_cast<uint16_t>(EventCategory::D3D12_PSO_CREATE));
    STUTTO_ASSERT(snap[0].duration_us >= 3950 && snap[0].duration_us <= 4050);
    STUTTO_ASSERT(snap[1].category == static_cast<uint16_t>(EventCategory::D3D12_PSO_CREATE));
    STUTTO_ASSERT(snap[1].duration_us >= 2950 && snap[1].duration_us <= 3050);
    STUTTO_ASSERT(snap[2].category == static_cast<uint16_t>(EventCategory::ANTIMALWARE_SCAN));
    STUTTO_ASSERT(snap[2].duration_us >= 6950 && snap[2].duration_us <= 7050);

    std::cout << "  -> ActivityId GUID key & cross-TID/GUID_NULL pairing PASSED.\n";
}

static void test_out_of_order_dwm_debounce_logic() {
    std::cout << "[TEST] Validating out-of-order DWM glitch debounce via on_event_record()...\n";

    const uint64_t qpc_freq = get_qpc_frequency();
    FlightRecorder recorder(1024);
    TriggerConfig trig_cfg{};
    trig_cfg.target_pid = 1234;
    TriggerEngine engine(trig_cfg, qpc_freq);
    EtwSessionConfig sess_cfg{};
    EtwSessionManager mgr(recorder, engine, sess_cfg);
    mgr.set_running_for_test(true);

    auto make_dwm_payload = [&](uint8_t (&buf)[96], uint32_t missed, uint32_t induced) {
        std::memset(buf, 0, sizeof(buf));
        const uint64_t ev_qpc_freq = 10000000ULL;
        const uint64_t ev_qpc_period = 166667ULL;
        const uint64_t t_glitch = ev_qpc_period * missed;
        std::memcpy(buf + dwm_layout::schedule_glitch::OFFSET_INDUCED, &induced, sizeof(induced));
        std::memcpy(buf + dwm_layout::schedule_glitch::OFFSET_TGLITCH, &t_glitch, sizeof(t_glitch));
        std::memcpy(buf + dwm_layout::schedule_glitch::OFFSET_QPC_FREQUENCY, &ev_qpc_freq, sizeof(ev_qpc_freq));
        std::memcpy(buf + dwm_layout::schedule_glitch::OFFSET_QPC_PERIOD, &ev_qpc_period, sizeof(ev_qpc_period));
    };

    auto emit_dwm = [&](uint8_t* payload, uint64_t ts) {
        EVENT_RECORD ev{};
        ev.UserContext = &mgr;
        ev.EventHeader.ProviderId = DWM_CORE_PROVIDER_GUID;
        ev.EventHeader.EventDescriptor.Task = dwm_layout::schedule_glitch::TASK_ID;
        ev.EventHeader.EventDescriptor.Id = dwm_layout::schedule_glitch::EVENT_ID;
        ev.EventHeader.EventDescriptor.Opcode = dwm_layout::schedule_glitch::OPCODE;
        ev.EventHeader.EventDescriptor.Version = dwm_layout::schedule_glitch::VERSION;
        ev.EventHeader.ProcessId = 1234;
        ev.EventHeader.ThreadId = 5678;
        ev.BufferContext.ProcessorNumber = 1;
        ev.EventHeader.TimeStamp.QuadPart = static_cast<LONGLONG>(ts);
        ev.UserData = payload;
        ev.UserDataLength = 96;
        EtwSessionManager::on_event_record(&ev);
    };

    uint8_t p_a[96]{}, p_b[96]{}, p_c[96]{};
    make_dwm_payload(p_a, 1, 0); // ~16.7 ms
    make_dwm_payload(p_b, 1, 0); // ~16.7 ms (earlier timestamp, same severity -> deduplicated)
    make_dwm_payload(p_c, 2, 0); // ~33.3 ms (within 50 ms window, worse severity -> escalates)

    const uint64_t t0 = 10000000ULL;
    emit_dwm(p_a, t0 + ms_to_qpc_delta(20.0, qpc_freq));
    emit_dwm(p_b, t0);
    emit_dwm(p_c, t0 + ms_to_qpc_delta(5.0, qpc_freq));

    mgr.set_running_for_test(false);
    auto snap = recorder.snapshot(t0, t0 + ms_to_qpc_delta(50.0, qpc_freq));
    STUTTO_ASSERT(snap.size() == 2);
    STUTTO_ASSERT(snap[0].category == static_cast<uint16_t>(EventCategory::DWM_GLITCH));
    STUTTO_ASSERT(snap[1].category == static_cast<uint16_t>(EventCategory::DWM_GLITCH));
    STUTTO_ASSERT(snap[0].duration_us >= 33000 && snap[0].duration_us <= 34000);
    STUTTO_ASSERT(snap[1].duration_us >= 16500 && snap[1].duration_us <= 17000);

    std::cout << "  -> Out-of-order DWM glitch debounce & escalation PASSED.\n";
}

static void test_cswitch_tid_recycling_pid_check() {
    std::cout << "[TEST] Validating CSwitch TID recycling cross-PID rejection via on_event_record()...\n";

    const uint64_t qpc_freq = get_qpc_frequency();
    FlightRecorder recorder(1024);
    TriggerConfig trig_cfg{};
    TriggerEngine engine(trig_cfg, qpc_freq);
    EtwSessionConfig sess_cfg{};
    sess_cfg.enable_kernel_cswitch = true;
    EtwSessionManager mgr(recorder, engine, sess_cfg);
    mgr.set_running_for_test(true);

    #pragma pack(push, 1)
    struct ThreadMofPayload {
        uint32_t process_id{0};
        uint32_t thread_id{0};
    };
    struct CSwitchPayload {
        uint32_t new_tid{0};
        uint32_t old_tid{0};
        uint8_t  dummy[6]{};
        uint8_t  old_state{2};
    };
    #pragma pack(pop)

    auto emit_thread = [&](uint8_t opcode, uint32_t pid, uint32_t tid, uint64_t qpc) {
        ThreadMofPayload p{pid, tid};
        EVENT_RECORD ev{};
        ev.UserContext = &mgr;
        ev.EventHeader.ProviderId = THREAD_GUID;
        ev.EventHeader.EventDescriptor.Opcode = opcode;
        ev.EventHeader.ProcessId = 0xFFFFFFFFU;
        ev.EventHeader.TimeStamp.QuadPart = static_cast<LONGLONG>(qpc);
        ev.UserData = &p;
        ev.UserDataLength = sizeof(p);
        EtwSessionManager::on_event_record(&ev);
    };

    auto emit_cswitch = [&](uint32_t new_tid, uint32_t old_tid, uint64_t qpc) {
        CSwitchPayload p{};
        p.new_tid = new_tid;
        p.old_tid = old_tid;
        EVENT_RECORD ev{};
        ev.UserContext = &mgr;
        ev.EventHeader.ProviderId = THREAD_GUID;
        ev.EventHeader.EventDescriptor.Opcode = KERNEL_OPCODE_CSWITCH;
        ev.EventHeader.ProcessId = 0xFFFFFFFFU;
        ev.EventHeader.TimeStamp.QuadPart = static_cast<LONGLONG>(qpc);
        ev.UserData = &p;
        ev.UserDataLength = sizeof(p);
        EtwSessionManager::on_event_record(&ev);
    };

    const uint64_t t0 = 500000000ULL;
    // Map tid=500 -> pid=1000, switch it out at t0
    emit_thread(KERNEL_OPCODE_THREAD_DCSTART, 1000, 500, t0);
    emit_cswitch(999, 500, t0 + ms_to_qpc_delta(1.0, qpc_freq));
    // Recycle tid=500 -> pid=2000, switch it in 50 ms later -> cross-PID duration MUST be dropped
    emit_thread(KERNEL_OPCODE_THREAD_START, 2000, 500, t0 + ms_to_qpc_delta(10.0, qpc_freq));
    emit_cswitch(500, 999, t0 + ms_to_qpc_delta(51.0, qpc_freq));
    // Now switch out tid=500 (pid=2000) and switch it back in 15 ms later -> same-PID duration MUST be ~15000 us
    emit_cswitch(999, 500, t0 + ms_to_qpc_delta(60.0, qpc_freq));
    emit_cswitch(500, 999, t0 + ms_to_qpc_delta(75.0, qpc_freq));

    mgr.set_running_for_test(false);
    auto snap = recorder.snapshot(t0, t0 + ms_to_qpc_delta(100.0, qpc_freq));
    STUTTO_ASSERT(snap.size() == 4);
    STUTTO_ASSERT(snap[1].category == static_cast<uint16_t>(EventCategory::CSWITCH));
    STUTTO_ASSERT(snap[1].pid == 2000);
    STUTTO_ASSERT(snap[1].tid == 500);
    STUTTO_ASSERT(snap[1].duration_us == 0);
    STUTTO_ASSERT(snap[3].category == static_cast<uint16_t>(EventCategory::CSWITCH));
    STUTTO_ASSERT(snap[3].pid == 2000);
    STUTTO_ASSERT(snap[3].tid == 500);
    STUTTO_ASSERT(snap[3].duration_us >= 14900 && snap[3].duration_us <= 15100);

    std::cout << "  -> CSwitch TID recycling cross-PID rejection & same-PID duration PASSED.\n";
}

static void test_provider_permutation_config() {
    std::cout << "[TEST] Validating ETW provider configuration permutations...\n";

    // 1. Minimal, standard, and full tier presets via session_helpers::make_etw_config
    {
        const EtwSessionConfig min_cfg = session_helpers::make_etw_config("minimal", true);
        STUTTO_ASSERT(min_cfg.enable_dxgi);
        STUTTO_ASSERT(!min_cfg.enable_audio);
        STUTTO_ASSERT(!min_cfg.enable_kernel_dpc);
        STUTTO_ASSERT(!min_cfg.enable_kernel_cswitch);
        STUTTO_ASSERT(min_cfg.enable_kernel_process_events);

        const EtwSessionConfig std_cfg = session_helpers::make_etw_config("standard", true);
        STUTTO_ASSERT(std_cfg.enable_dxgi);
        STUTTO_ASSERT(std_cfg.enable_audio);
        STUTTO_ASSERT(std_cfg.enable_kernel_dpc);
        STUTTO_ASSERT(std_cfg.enable_kernel_disk);
        STUTTO_ASSERT(!std_cfg.enable_kernel_cswitch);
        STUTTO_ASSERT(std_cfg.enable_kernel_process_events);

        const EtwSessionConfig full_cfg = session_helpers::make_etw_config("full", true);
        STUTTO_ASSERT(full_cfg.enable_kernel_cswitch);
        STUTTO_ASSERT(full_cfg.enable_d3d12);
        STUTTO_ASSERT(full_cfg.enable_kernel_memory);
        STUTTO_ASSERT(full_cfg.enable_kernel_process_events);
    }

    // 2. compute_recommended_buffer_slots scaling
    {
        EtwSessionConfig quiet{};
        quiet.enable_dxgkrnl = false;
        quiet.enable_dwm_core = false;
        quiet.enable_kernel_cswitch = false;
        STUTTO_ASSERT(compute_recommended_buffer_slots(quiet, 65536U) == 65536U);

        quiet.enable_kernel_cswitch = true;
        STUTTO_ASSERT(compute_recommended_buffer_slots(quiet, 65536U) == 262144U);
    }

    // 3. All-disabled config fails cleanly in start() without touching OS sessions
    {
        EtwSessionConfig empty_cfg{};
        empty_cfg.enable_dxgi = false;
        empty_cfg.enable_audio = false;
        empty_cfg.enable_dxgkrnl = false;
        empty_cfg.enable_dwm_core = false;
        empty_cfg.enable_processor_power = false;
        empty_cfg.enable_antimalware = false;
        empty_cfg.enable_d3d12 = false;
        empty_cfg.enable_kernel_memory = false;
        empty_cfg.enable_kernel_process_events = false;
        empty_cfg.enable_kernel_dpc = false;
        empty_cfg.enable_kernel_disk = false;
        empty_cfg.enable_kernel_cswitch = false;
        empty_cfg.enable_kernel_profile = false;
        empty_cfg.enable_kernel_pagefault = false;

        FlightRecorder recorder(256);
        TriggerConfig tcfg{};
        TriggerEngine engine(tcfg, get_qpc_frequency());
        EtwSessionManager mgr(recorder, engine, empty_cfg);
        STUTTO_ASSERT(mgr.start() == SessionStartResult::FAILED);
        STUTTO_ASSERT(!mgr.is_running());
        mgr.stop();
    }

    std::cout << "  -> Provider configuration permutations PASSED.\n";
}

static void test_granular_session_teardown() {
    std::cout << "[TEST] Validating granular stop_user_session and stop_kernel_session idempotency...\n";

    FlightRecorder recorder(1024);
    TriggerConfig trig_cfg;
    TriggerEngine engine(trig_cfg, get_qpc_frequency());
    EtwSessionConfig cfg;

    EtwSessionManager mgr(recorder, engine, cfg);

    // Calling granular stops on unstarted session must be safe no-ops
    mgr.stop_user_session();
    mgr.stop_kernel_session();
    STUTTO_ASSERT(!mgr.is_running());

    // Calling again must remain idempotent
    mgr.stop_user_session();
    mgr.stop_kernel_session();
    mgr.stop();
    STUTTO_ASSERT(!mgr.is_running());

    std::cout << "  -> Granular session teardown idempotency PASSED.\n";
}

static void test_resolve_process_name_caching() {
    std::cout << "[TEST] Validating resolve_process_name_to_pid fast caching and resolution...\n";

    // Resolving empty string returns 0
    uint32_t pid_empty = resolve_process_name_to_pid("");
    STUTTO_ASSERT(pid_empty == 0);

    // Resolving self (current test executable)
    DWORD current_pid = GetCurrentProcessId();
    wchar_t exe_path[MAX_PATH];
    DWORD len = GetModuleFileNameW(NULL, exe_path, MAX_PATH);
    STUTTO_ASSERT(len > 0);

    std::filesystem::path p(exe_path);
    std::string exe_filename = p.filename().string();

    uint32_t resolved_pid = resolve_process_name_to_pid(exe_filename);
    STUTTO_ASSERT(resolved_pid == current_pid);

    // Second call should hit the fast PID image verification cache
    uint32_t cached_pid = resolve_process_name_to_pid(exe_filename);
    STUTTO_ASSERT(cached_pid == current_pid);

    std::cout << "  -> Process name fast resolution & caching PASSED.\n";
}

static void test_trigger_engine_cas_process_attachment() {
    std::cout << "[TEST] Validating TriggerEngine CAS process attachment, string matching & concurrency...\n";

    // 1. Validate matches_process_name logic
    STUTTO_ASSERT(stuttometer::matches_process_name("Game.exe", "game"));
    STUTTO_ASSERT(stuttometer::matches_process_name("Game.exe", "Game.exe"));
    STUTTO_ASSERT(stuttometer::matches_process_name("Game.exe", "GAME.EXE"));
    STUTTO_ASSERT(stuttometer::matches_process_name("Cyberpunk2077.exe", "cyberpunk2077"));
    STUTTO_ASSERT(!stuttometer::matches_process_name("gamebar.exe", "game"));
    STUTTO_ASSERT(!stuttometer::matches_process_name("gameguard.exe", "game"));
    STUTTO_ASSERT(!stuttometer::matches_process_name("MyGame.exe", "game"));
    STUTTO_ASSERT(!stuttometer::matches_process_name("", "game"));
    STUTTO_ASSERT(!stuttometer::matches_process_name("Game.exe", ""));

    // 2. Monitor-All Mode (no target process name, target_pid = 0)
    {
        stuttometer::TriggerConfig all_cfg;
        all_cfg.target_pid = 0;
        all_cfg.target_process_name = "";
        stuttometer::TriggerEngine all_engine(all_cfg, 10000000);

        STUTTO_ASSERT(!all_engine.is_target_waiting());
        STUTTO_ASSERT(all_engine.active_target_pid() == 0);
        STUTTO_ASSERT(!all_engine.try_attach_pid(1234));
        STUTTO_ASSERT(!all_engine.try_detach_pid(1234));
        STUTTO_ASSERT(!all_engine.on_process_launched(1234, "Game.exe"));
    }

    // 3. Waiting Mode (target process name set, target_pid = 0)
    {
        stuttometer::TriggerConfig wait_cfg;
        wait_cfg.target_pid = 0;
        wait_cfg.target_process_name = "Cyberpunk2077.exe";
        stuttometer::TriggerEngine wait_engine(wait_cfg, 10000000);

        STUTTO_ASSERT(wait_engine.is_target_waiting());
        STUTTO_ASSERT(wait_engine.active_target_pid() == 0);

        // Non-matching process launch is ignored
        STUTTO_ASSERT(!wait_engine.on_process_launched(5555, "Discord.exe"));
        STUTTO_ASSERT(wait_engine.is_target_waiting());
        STUTTO_ASSERT(wait_engine.active_target_pid() == 0);

        // Matching process launch attaches via CAS
        STUTTO_ASSERT(wait_engine.on_process_launched(9999, "cyberpunk2077.exe"));
        STUTTO_ASSERT(!wait_engine.is_target_waiting());
        STUTTO_ASSERT(wait_engine.active_target_pid() == 9999);

        // Second launch while attached is ignored
        STUTTO_ASSERT(!wait_engine.on_process_launched(8888, "Cyberpunk2077.exe"));
        STUTTO_ASSERT(wait_engine.active_target_pid() == 9999);

        // Terminating wrong PID is ignored
        wait_engine.on_process_terminated(7777);
        STUTTO_ASSERT(!wait_engine.is_target_waiting());
        STUTTO_ASSERT(wait_engine.active_target_pid() == 9999);

        // Terminating attached PID transitions back to waiting
        wait_engine.on_process_terminated(9999);
        STUTTO_ASSERT(wait_engine.is_target_waiting());
        STUTTO_ASSERT(wait_engine.active_target_pid() == 0);
    }

    // 4. Multi-Threaded CAS Contention (8 threads, 10,000 racing cycles)
    {
        stuttometer::TriggerConfig stress_cfg;
        stress_cfg.target_pid = 0;
        stress_cfg.target_process_name = "StressGame.exe";
        stuttometer::TriggerEngine stress_engine(stress_cfg, 10000000);

        constexpr int NUM_THREADS = 8;
        constexpr int ITERS_PER_THREAD = 1250;
        std::atomic<bool> start_flag{false};
        std::atomic<uint32_t> attach_wins{0};
        std::atomic<uint32_t> detach_wins{0};

        std::vector<std::thread> workers;
        for (int t = 0; t < NUM_THREADS; ++t) {
            workers.emplace_back([&, t]() {
                while (!start_flag.load(std::memory_order_acquire)) {
                    std::this_thread::yield();
                }
                for (int i = 1; i <= ITERS_PER_THREAD; ++i) {
                    const uint32_t fake_pid = static_cast<uint32_t>((t + 1) * 10000 + i);
                    if (stress_engine.try_attach_pid(fake_pid)) {
                        attach_wins.fetch_add(1, std::memory_order_relaxed);
                        // Immediately try to detach the same PID
                        if (stress_engine.try_detach_pid(fake_pid)) {
                            detach_wins.fetch_add(1, std::memory_order_relaxed);
                        }
                    } else {
                        // If attach failed, attempt detach on active PID
                        const uint32_t active = stress_engine.active_target_pid();
                        if (active != 0 && stress_engine.try_detach_pid(active)) {
                            detach_wins.fetch_add(1, std::memory_order_relaxed);
                        }
                    }
                }
            });
        }

        start_flag.store(true, std::memory_order_release);
        for (auto& w : workers) {
            w.join();
        }

        // Final state must be cleanly either attached or waiting (never corrupted)
        const bool waiting_final = stress_engine.is_target_waiting();
        const uint32_t pid_final = stress_engine.active_target_pid();
        if (waiting_final) {
            STUTTO_ASSERT(pid_final == 0);
        } else {
            STUTTO_ASSERT(pid_final > 0);
        }
        std::cout << "  -> CAS attach wins: " << attach_wins.load() 
                  << ", detach wins: " << detach_wins.load() << "\n";
    }

    // 5. Idempotent Target Attach and Detach (Race Invariant Validation)
    {
        stuttometer::TriggerConfig idemp_cfg;
        idemp_cfg.target_pid = 0;
        idemp_cfg.target_process_name = "test_target.exe";
        stuttometer::TriggerEngine idemp_engine(idemp_cfg, 10000000);

        // 1. First attach transitions waiting -> attached
        STUTTO_ASSERT(idemp_engine.try_attach_pid(1234));
        STUTTO_ASSERT(idemp_engine.active_target_pid() == 1234);

        // 2. Duplicate attach to same PID succeeds idempotently
        STUTTO_ASSERT(idemp_engine.try_attach_pid(1234));

        // 3. Attach to different PID fails while attached
        STUTTO_ASSERT(!idemp_engine.try_attach_pid(5678));

        // 4. First detach transitions attached -> waiting
        STUTTO_ASSERT(idemp_engine.try_detach_pid(1234));
        STUTTO_ASSERT(idemp_engine.is_target_waiting());

        // 5. Duplicate detach for same PID succeeds idempotently
        STUTTO_ASSERT(idemp_engine.try_detach_pid(1234));

        // 6. Detach for different PID fails while waiting
        STUTTO_ASSERT(!idemp_engine.try_detach_pid(5678));
    }

    std::cout << "  -> TriggerEngine CAS process attachment & concurrency tests PASSED.\n";
}

static void test_environment_self_check_in_memory() {
    std::cout << "[TEST] Validating run_environment_self_check with in-memory stream...\n";
    std::ostringstream ss;
    bool result = run_environment_self_check(ss);
    std::string out_str = ss.str();
    STUTTO_ASSERT(out_str.find("STUTTOMETER ENVIRONMENT & ETW PROVIDER SELF-CHECK") != std::string::npos);
    STUTTO_ASSERT(out_str.find("QPC Clock Resolution:") != std::string::npos);
    STUTTO_ASSERT(out_str.find("ETW Provider (Required):") != std::string::npos);
    STUTTO_ASSERT(out_str.find("Kernel System Logger:") != std::string::npos);
    STUTTO_ASSERT(out_str.find("\xE2\x80\x94") == std::string::npos);
    STUTTO_ASSERT(result == true);
    std::cout << "  -> run_environment_self_check in-memory test PASSED.\n";
}

static void test_etw_session_ndjson_streaming() {
    std::cout << "[TEST] Validating EtwSessionManager streaming to NdjsonWriter...\n";

    const std::string test_dir = (std::filesystem::temp_directory_path() / "stuttometer_test_etw_ndjson_stream").string();
    std::error_code ec;
    std::filesystem::remove_all(test_dir, ec);
    std::filesystem::create_directories(test_dir, ec);

    std::filesystem::path ndjson_path = std::filesystem::path(test_dir) / "stream.ndjson";
    auto writer = NdjsonWriter::create_for_file(ndjson_path, 1024 * 1024, 3);
    STUTTO_ASSERT(writer != nullptr);

    FlightRecorder recorder(1024);
    TriggerConfig trig_cfg{};
    trig_cfg.target_pid = 1234;
    const uint64_t qpc_freq = get_qpc_frequency();
    TriggerEngine engine(trig_cfg, qpc_freq);

    EtwSessionConfig sess_cfg{};
    EtwSessionManager mgr(recorder, engine, sess_cfg);
    mgr.set_ndjson_writer(writer.get());
    mgr.set_running_for_test(true);

    // 1. DWM SCHEDULE_GLITCH event (Task 17, Id 24, Ver 0, 96-byte fixed prefix)
    uint8_t dwm_data[96]{};
    const uint32_t induced = 0;
    const uint64_t ev_qpc_freq = 10000000ULL;
    const uint64_t ev_qpc_period = 166667ULL; // ~60 Hz (16.6667 ms)
    const uint64_t t_glitch = ev_qpc_period * 7ULL; // 7 missed vblanks
    std::memcpy(dwm_data + dwm_layout::schedule_glitch::OFFSET_INDUCED, &induced, sizeof(induced));
    std::memcpy(dwm_data + dwm_layout::schedule_glitch::OFFSET_TGLITCH, &t_glitch, sizeof(t_glitch));
    std::memcpy(dwm_data + dwm_layout::schedule_glitch::OFFSET_QPC_FREQUENCY, &ev_qpc_freq, sizeof(ev_qpc_freq));
    std::memcpy(dwm_data + dwm_layout::schedule_glitch::OFFSET_QPC_PERIOD, &ev_qpc_period, sizeof(ev_qpc_period));

    EVENT_RECORD ev_dwm{};
    ev_dwm.UserContext = &mgr;
    ev_dwm.EventHeader.ProviderId = DWM_CORE_PROVIDER_GUID;
    ev_dwm.EventHeader.EventDescriptor.Task = dwm_layout::schedule_glitch::TASK_ID;
    ev_dwm.EventHeader.EventDescriptor.Id = dwm_layout::schedule_glitch::EVENT_ID;
    ev_dwm.EventHeader.EventDescriptor.Opcode = dwm_layout::schedule_glitch::OPCODE;
    ev_dwm.EventHeader.EventDescriptor.Version = dwm_layout::schedule_glitch::VERSION;
    ev_dwm.EventHeader.ProcessId = 1234;
    ev_dwm.EventHeader.ThreadId = 5678;
    ev_dwm.BufferContext.ProcessorNumber = 2;
    ev_dwm.EventHeader.TimeStamp.QuadPart = 10000000;
    ev_dwm.UserData = dwm_data;
    ev_dwm.UserDataLength = sizeof(dwm_data);

    EtwSessionManager::on_event_record(&ev_dwm);

    // 2. DXGI Present Start event
    uint64_t swapchain = 0xDEADBEEF00ULL;
    EVENT_RECORD ev_dxgi_start{};
    ev_dxgi_start.UserContext = &mgr;
    ev_dxgi_start.EventHeader.ProviderId = DXGI_PROVIDER_GUID;
    ev_dxgi_start.EventHeader.EventDescriptor.Id = 42;
    ev_dxgi_start.EventHeader.ProcessId = 1234;
    ev_dxgi_start.EventHeader.ThreadId = 5678;
    ev_dxgi_start.BufferContext.ProcessorNumber = 2;
    ev_dxgi_start.EventHeader.TimeStamp.QuadPart = 10000000 + 10000;
    ev_dxgi_start.UserData = &swapchain;
    ev_dxgi_start.UserDataLength = sizeof(swapchain);

    EtwSessionManager::on_event_record(&ev_dxgi_start);

    // 3. DXGI Present Stop event (16.6ms later)
    EVENT_RECORD ev_dxgi_stop{};
    ev_dxgi_stop.UserContext = &mgr;
    ev_dxgi_stop.EventHeader.ProviderId = DXGI_PROVIDER_GUID;
    ev_dxgi_stop.EventHeader.EventDescriptor.Id = 43;
    ev_dxgi_stop.EventHeader.ProcessId = 1234;
    ev_dxgi_stop.EventHeader.ThreadId = 5678;
    ev_dxgi_stop.BufferContext.ProcessorNumber = 2;
    // 166000 ticks at 10MHz = 16.6ms = 16600 us
    ev_dxgi_stop.EventHeader.TimeStamp.QuadPart = ev_dxgi_start.EventHeader.TimeStamp.QuadPart + 166000;
    int32_t present_result = 0; // S_OK
    ev_dxgi_stop.UserData = &present_result;
    ev_dxgi_stop.UserDataLength = sizeof(present_result);

    EtwSessionManager::on_event_record(&ev_dxgi_stop);

    // 4. Disk Init event (opcode 12 = KERNEL_OPCODE_DISK_READ_INIT) with raw KVA IRP pointer
    EVENT_RECORD ev_disk_init{};
    ev_disk_init.UserContext = &mgr;
    ev_disk_init.EventHeader.ProviderId = DISK_IO_GUID;
    ev_disk_init.EventHeader.EventDescriptor.Opcode = KERNEL_OPCODE_DISK_READ_INIT;
    ev_disk_init.EventHeader.ProcessId = 1234;
    ev_disk_init.EventHeader.ThreadId = 5678;
    ev_disk_init.BufferContext.ProcessorNumber = 2;
    ev_disk_init.EventHeader.TimeStamp.QuadPart = ev_dxgi_stop.EventHeader.TimeStamp.QuadPart + 1000;
    struct DiskInitData {
        uint64_t irp{0xFFFFFA8012345678ULL};
        uint32_t issuing_tid{5678};
    } disk_init_payload;
    ev_disk_init.UserData = &disk_init_payload;
    ev_disk_init.UserDataLength = sizeof(disk_init_payload);

    EtwSessionManager::on_event_record(&ev_disk_init);

    // Stop and flush writer
    writer->stop();
    mgr.set_running_for_test(false);
    mgr.set_ndjson_writer(nullptr);

    // Read back and verify NDJSON records
    STUTTO_ASSERT(std::filesystem::exists(ndjson_path));

    std::ifstream file(ndjson_path);
    STUTTO_ASSERT(file.is_open());
    std::string line;
    std::vector<std::string> lines;
    while (std::getline(file, line)) {
        if (!line.empty()) {
            lines.push_back(line);
        }
    }
    STUTTO_ASSERT(lines.size() == 5);

    // Line 0: initial meta line emitted when wired to EtwSessionManager
    STUTTO_ASSERT(lines[0].find("\"v\":3") != std::string::npos);
    STUTTO_ASSERT(lines[0].find("\"type\":\"meta\"") != std::string::npos);
    STUTTO_ASSERT(lines[0].find("\"time_domain\":\"qpc\"") != std::string::npos);
    STUTTO_ASSERT(lines[0].find("\"qpc_freq\":") != std::string::npos);

    // Check DWM SCHEDULE_GLITCH line (Audio Id=11 was disabled in Phase 1 / Q5=B)
    STUTTO_ASSERT(lines[1].find("\"v\":3") != std::string::npos);
    STUTTO_ASSERT(lines[1].find("\"op\":") != std::string::npos);
    STUTTO_ASSERT(lines[1].find("\"cat\":\"DWM_GLITCH\"") != std::string::npos);
    STUTTO_ASSERT(lines[1].find("\"aux\":7") != std::string::npos); // missed_vblanks = 7
    STUTTO_ASSERT(lines[1].find("\"pid\":1234") != std::string::npos);

    // Check DXGI Present Start line
    STUTTO_ASSERT(lines[2].find("\"cat\":\"DXGI\"") != std::string::npos);
    STUTTO_ASSERT(lines[2].find("\"id\":42") != std::string::npos);
    STUTTO_ASSERT(lines[2].find("\"dur_us\":0") != std::string::npos);
    STUTTO_ASSERT(lines[2].find("\"aux\":" + std::to_string(swapchain)) != std::string::npos);

    // Check DXGI Present Stop line
    STUTTO_ASSERT(lines[3].find("\"cat\":\"DXGI\"") != std::string::npos);
    STUTTO_ASSERT(lines[3].find("\"id\":43") != std::string::npos);
    STUTTO_ASSERT(lines[3].find("\"dur_us\":16600") != std::string::npos); // Duration accurately populated!
    STUTTO_ASSERT(lines[3].find("\"aux\":0") != std::string::npos); // NDJSON schema contract: Event 43 aux is 0

    // Check Disk Init line: aux must be 0 (KVA address protection, raw IRP stripped)
    STUTTO_ASSERT(lines[4].find("\"cat\":\"DISK\"") != std::string::npos);
    STUTTO_ASSERT(lines[4].find("\"aux\":0") != std::string::npos);
    STUTTO_ASSERT(lines[4].find("18446741874987620472") == std::string::npos);

    std::filesystem::remove_all(test_dir, ec);
    std::cout << "  -> EtwSessionManager NDJSON streaming assertions PASSED.\n";
}

static void test_dwm_glitch_deduplication_flag_verification() {
    std::cout << "[TEST] Validating DWM Glitch Deduplication (NDJSON-only dups) & Peak Escalation...\n";

    const std::string test_dir = (std::filesystem::temp_directory_path() / "stuttometer_test_dwm_dedup_ndjson").string();
    std::error_code ec;
    std::filesystem::remove_all(test_dir, ec);
    std::filesystem::create_directories(test_dir, ec);
    std::filesystem::path ndjson_path = std::filesystem::path(test_dir) / "dwm.ndjson";
    auto writer = NdjsonWriter::create_for_file(ndjson_path, 1024 * 1024, 3);
    STUTTO_ASSERT(writer != nullptr);

    FlightRecorder recorder(1024);
    TriggerConfig trig_cfg;
    trig_cfg.target_pid = 1234;
    const uint64_t qpc_freq = 10000000ULL;
    TriggerEngine engine(trig_cfg, qpc_freq);

    EtwSessionConfig sess_cfg;
    EtwSessionManager mgr(recorder, engine, sess_cfg);
    mgr.set_ndjson_writer(writer.get());
    mgr.set_running_for_test(true);

    auto make_dwm_payload = [&](uint8_t (&buf)[96], uint32_t missed, uint32_t induced) {
        std::memset(buf, 0, sizeof(buf));
        const uint64_t ev_qpc_period = 166667ULL;
        const uint64_t t_glitch = ev_qpc_period * missed;
        std::memcpy(buf + dwm_layout::schedule_glitch::OFFSET_INDUCED, &induced, sizeof(induced));
        std::memcpy(buf + dwm_layout::schedule_glitch::OFFSET_TGLITCH, &t_glitch, sizeof(t_glitch));
        std::memcpy(buf + dwm_layout::schedule_glitch::OFFSET_QPC_FREQUENCY, &qpc_freq, sizeof(qpc_freq));
        std::memcpy(buf + dwm_layout::schedule_glitch::OFFSET_QPC_PERIOD, &ev_qpc_period, sizeof(ev_qpc_period));
    };

    auto make_dwm_ev = [&](EVENT_RECORD& ev, uint8_t* payload, uint64_t ts) {
        ev = {};
        ev.UserContext = &mgr;
        ev.EventHeader.ProviderId = DWM_CORE_PROVIDER_GUID;
        ev.EventHeader.EventDescriptor.Task = dwm_layout::schedule_glitch::TASK_ID;
        ev.EventHeader.EventDescriptor.Id = dwm_layout::schedule_glitch::EVENT_ID;
        ev.EventHeader.EventDescriptor.Opcode = dwm_layout::schedule_glitch::OPCODE;
        ev.EventHeader.EventDescriptor.Version = dwm_layout::schedule_glitch::VERSION;
        ev.EventHeader.ProcessId = 1234;
        ev.EventHeader.ThreadId = 5678;
        ev.BufferContext.ProcessorNumber = 1;
        ev.EventHeader.TimeStamp.QuadPart = static_cast<LONGLONG>(ts);
        ev.UserData = payload;
        ev.UserDataLength = 96;
    };

    uint8_t p2[96]{}, p2_dup[96]{}, p5_esc[96]{}, p_induced[96]{};
    make_dwm_payload(p2, 2, 0);
    make_dwm_payload(p2_dup, 2, 0);
    make_dwm_payload(p5_esc, 5, 0);
    make_dwm_payload(p_induced, 4, 1);

    const uint64_t ts1 = 10000000ULL;
    const uint64_t ts2 = ts1 + ms_to_qpc_delta(10.0, qpc_freq); // 10ms later -> equal severity -> dedup (NDJSON-only)
    const uint64_t ts3 = ts1 + ms_to_qpc_delta(20.0, qpc_freq); // 20ms later -> worse severity (5 > 2) -> escalates
    const uint64_t ts4 = ts1 + ms_to_qpc_delta(80.0, qpc_freq); // Induced=1 -> NDJSON-only

    EVENT_RECORD ev1{}, ev2{}, ev3{}, ev4{};
    make_dwm_ev(ev1, p2, ts1);
    make_dwm_ev(ev2, p2_dup, ts2);
    make_dwm_ev(ev3, p5_esc, ts3);
    make_dwm_ev(ev4, p_induced, ts4);

    EtwSessionManager::on_event_record(&ev1);
    EtwSessionManager::on_event_record(&ev2);
    EtwSessionManager::on_event_record(&ev3);
    EtwSessionManager::on_event_record(&ev4);

    // Issue #3 exact repro: routine SCHEDULE_PRESENT Id=15/16 with 64-bit QPC (high32 == 80) MUST be ignored.
    uint64_t fake_qpc = 0x0000005012345678ULL;
    EVENT_RECORD ev_bad15{};
    ev_bad15.UserContext = &mgr;
    ev_bad15.EventHeader.ProviderId = DWM_CORE_PROVIDER_GUID;
    ev_bad15.EventHeader.EventDescriptor.Task = 13;
    ev_bad15.EventHeader.EventDescriptor.Id = 15;
    ev_bad15.EventHeader.EventDescriptor.Opcode = 1;
    ev_bad15.EventHeader.ProcessId = 1234;
    ev_bad15.EventHeader.ThreadId = 5678;
    ev_bad15.EventHeader.TimeStamp.QuadPart = static_cast<LONGLONG>(ts4 + 10000);
    ev_bad15.UserData = &fake_qpc;
    ev_bad15.UserDataLength = sizeof(fake_qpc);
    EtwSessionManager::on_event_record(&ev_bad15);

    writer->stop();
    mgr.set_running_for_test(false);
    mgr.set_ndjson_writer(nullptr);

    uint64_t drops = 0;
    auto snap = recorder.snapshot(ts1 - 100, ts4 + 20000, &drops);
    // FlightRecorder gets ONLY ev1 (2 vblanks) and escalated ev3 (5 vblanks).
    STUTTO_ASSERT(snap.size() == 2);
    STUTTO_ASSERT(snap[0].category == static_cast<uint16_t>(EventCategory::DWM_GLITCH));
    STUTTO_ASSERT((snap[0].flags & EventFlags::DWM_GLITCH_DEDUPLICATED) == 0);
    STUTTO_ASSERT(snap[0].auxiliary_data == 2);
    STUTTO_ASSERT(snap[0].payload.dwm.missed_vblanks == 2);
    STUTTO_ASSERT(snap[1].category == static_cast<uint16_t>(EventCategory::DWM_GLITCH));
    STUTTO_ASSERT((snap[1].flags & EventFlags::DWM_GLITCH_DEDUPLICATED) == 0);
    STUTTO_ASSERT(snap[1].auxiliary_data == 5);
    STUTTO_ASSERT(snap[1].payload.dwm.missed_vblanks == 5);
    STUTTO_ASSERT(snap[1].duration_us > snap[0].duration_us);

    // Verify NDJSON captured the deduplicated event (flag set) and induced event, NOT bad Id=15.
    std::ifstream file(ndjson_path);
    std::string line;
    size_t dwm_lines = 0;
    bool saw_dedup_flag = false;
    while (std::getline(file, line)) {
        if (line.find("\"cat\":\"DWM_GLITCH\"") != std::string::npos) {
            ++dwm_lines;
            if (line.find("\"flags\":" + std::to_string(EventFlags::DWM_GLITCH_DEDUPLICATED)) != std::string::npos) {
                saw_dedup_flag = true;
            }
        }
    }
    STUTTO_ASSERT(dwm_lines == 4);
    STUTTO_ASSERT(saw_dedup_flag);

    file.close();
    std::filesystem::remove_all(test_dir, ec);
    std::cout << "  -> DWM glitch dedup (NDJSON-only), peak escalation, Induced, and Issue #3 repro PASSED.\n";
}

static void test_clock_resync_seqlock_concurrency() {
    std::cout << "[TEST] Running Clock Resync Seqlock multi-threaded reader/writer stress test...\n";

    FlightRecorder recorder(1024);
    TriggerConfig trig_cfg;
    const uint64_t qpc_freq = 10000000ULL;
    TriggerEngine engine(trig_cfg, qpc_freq);
    EtwSessionConfig sess_cfg;
    EtwSessionManager mgr(recorder, engine, sess_cfg);

    constexpr int NUM_READERS = 4;
    constexpr int WRITES = 50000;
    std::atomic<bool> start_flag{false};
    std::atomic<bool> stop_flag{false};
    std::atomic<int> readers_ready{0};
    std::atomic<uint64_t> total_reads{0};
    std::atomic<uint64_t> torn_reads{0};

    // Readers
    std::vector<std::thread> readers;
    for (int r = 0; r < NUM_READERS; ++r) {
        readers.emplace_back([&]() {
            readers_ready.fetch_add(1, std::memory_order_release);
            while (!start_flag.load(std::memory_order_acquire)) {
                cpu_pause();
            }
            while (!stop_flag.load(std::memory_order_relaxed)) {
                uint64_t utc = 0, qpc = 0;
                mgr.read_sync_time(utc, qpc);
                if (utc > 0) {
                    // Writer enforces invariant: qpc == utc * 2 + 1
                    if (qpc != (utc * 2 + 1)) {
                        torn_reads.fetch_add(1, std::memory_order_relaxed);
                    }
                }
                total_reads.fetch_add(1, std::memory_order_relaxed);
            }
        });
    }

    // Wait for all readers to spawn and be ready
    while (readers_ready.load(std::memory_order_acquire) < NUM_READERS) {
        std::this_thread::yield();
    }
    start_flag.store(true, std::memory_order_release);

    // Writer
    for (uint64_t i = 1; i <= WRITES; ++i) {
        mgr.update_sync_time_for_test(i, i * 2 + 1);
        if (i % 200 == 0) {
            std::this_thread::yield();
        }
    }

    // Ensure readers executed plenty of reads
    while (total_reads.load(std::memory_order_relaxed) < 50000) {
        std::this_thread::yield();
    }

    stop_flag.store(true, std::memory_order_release);
    for (auto& r : readers) {
        r.join();
    }

    STUTTO_ASSERT(torn_reads.load() == 0);
    STUTTO_ASSERT(total_reads.load() >= 50000);

    std::cout << "  -> Completed " << total_reads.load() << " reads across " 
              << NUM_READERS << " threads with 0 torn reads. PASSED.\n";
}

static void test_synthetic_ordered_drain_invariant() {
    std::cout << "[TEST] Validating Synthetic Ordered Drain Invariant...\n";

    FlightRecorder recorder(2048);
    TriggerConfig trig_cfg;
    trig_cfg.target_pid = 1234;
    const uint64_t qpc_freq = 10000000ULL;
    TriggerEngine engine(trig_cfg, qpc_freq);
    EtwSessionConfig sess_cfg;
    EtwSessionManager mgr(recorder, engine, sess_cfg);
    mgr.set_running_for_test(true);

    constexpr size_t EVENT_COUNT = 500;
    const uint64_t base_ts = 1000000ULL;

    // Use orphaned DXGI Present Stop events (Audio Id=11 was disabled in Phase 1 / Q5=B).
    int32_t present_result = 0; // S_OK

    for (size_t i = 0; i < EVENT_COUNT; ++i) {
        EVENT_RECORD ev{};
        ev.UserContext = &mgr;
        ev.EventHeader.ProviderId = DXGI_PROVIDER_GUID;
        ev.EventHeader.EventDescriptor.Id = 43;
        ev.EventHeader.ProcessId = 1234;
        ev.EventHeader.ThreadId = 5678;
        ev.BufferContext.ProcessorNumber = 0;
        ev.EventHeader.TimeStamp.QuadPart = base_ts + (i * 1000);
        ev.UserData = &present_result;
        ev.UserDataLength = sizeof(present_result);

        EtwSessionManager::on_event_record(&ev);

        // Invariant: after on_event_record returns, last_processed_qpc() >= ev.TimeStamp
        const uint64_t drained_qpc = mgr.last_processed_qpc();
        STUTTO_ASSERT(drained_qpc >= static_cast<uint64_t>(ev.EventHeader.TimeStamp.QuadPart));
    }

    // Now drain and snapshot: all EVENT_COUNT events must be present in snapshot
    const uint64_t final_drained_qpc = mgr.last_processed_qpc();
    uint64_t drops = 0;
    auto snap = recorder.snapshot(base_ts, final_drained_qpc, &drops);

    STUTTO_ASSERT(drops == 0);
    STUTTO_ASSERT(snap.size() == EVENT_COUNT);

    // Verify ordering and timestamps
    for (size_t i = 0; i < snap.size(); ++i) {
        STUTTO_ASSERT(snap[i].qpc_timestamp == base_ts + (i * 1000));
    }

    mgr.set_running_for_test(false);
    std::cout << "  -> Strictly ordered drain invariant with " << EVENT_COUNT << " events PASSED (zero tail loss).\n";
}

static void test_kernel_process_start_image_name_parsing() {
    std::cout << "[TEST] Validating Kernel-Process ProcessStart image name extraction & allocation guard...\n";

    const uint64_t qpc_freq = get_qpc_frequency();
    FlightRecorder recorder(1024);
    TriggerConfig trig_cfg;
    trig_cfg.target_process_name = "GameTest.exe";
    TriggerEngine engine(trig_cfg, qpc_freq);

    EtwSessionConfig cfg;
    cfg.enable_kernel_process_events = true;
    EtwSessionManager mgr(recorder, engine, cfg);
    mgr.set_running_for_test(true);

    auto send_process_start = [&](uint32_t pid, const wchar_t* image_path, uint8_t version = 0, uint8_t sid_sub_auth_count = 1) {
        const size_t image_name_bytes = (std::wcslen(image_path) + 1) * sizeof(wchar_t);
        size_t image_offset = 20; // v0: ProcessID(4) + CreateTime(8) + ParentProcessID(4) + SessionID(4)
        if (version == 1 || version == 2) {
            image_offset = 24; // + Flags(4)
        } else if (version >= 3) {
            image_offset = 48 + 8 + static_cast<size_t>(sid_sub_auth_count) * 4;
        }
        const size_t payload_size = image_offset + image_name_bytes;

        std::vector<uint8_t> payload(payload_size, 0);
        const uint32_t ppid = 1000;
        std::memcpy(payload.data() + 0, &pid, sizeof(uint32_t));
        if (version >= 3) {
            std::memcpy(payload.data() + 20, &ppid, sizeof(uint32_t));
            payload[48] = 1; // SID Revision = 1
            payload[49] = sid_sub_auth_count;
            payload[55] = 16; // SECURITY_MANDATORY_LABEL_AUTHORITY
        } else {
            std::memcpy(payload.data() + 12, &ppid, sizeof(uint32_t));
        }
        std::memcpy(payload.data() + image_offset, image_path, image_name_bytes);

        EVENT_RECORD ev{};
        ev.UserContext = &mgr;
        ev.EventHeader.ProviderId = KERNEL_PROCESS_PROVIDER_GUID;
        ev.EventHeader.EventDescriptor.Id = 1; // ProcessStart
        ev.EventHeader.EventDescriptor.Version = version;
        ev.EventHeader.ProcessId = pid;
        ev.EventHeader.TimeStamp.QuadPart = static_cast<LONGLONG>(get_current_qpc());
        ev.UserData = payload.data();
        ev.UserDataLength = static_cast<USHORT>(payload.size());

        g_allocation_detected = false;
        g_disallow_allocations = true;
        EtwSessionManager::on_event_record(&ev);
        g_disallow_allocations = false;
        STUTTO_ASSERT(!g_allocation_detected);
    };

    // Sanity check: verify runtime allocation guard actively catches allocations
    g_allocation_detected = false;
    g_disallow_allocations = true;
    void* volatile dummy_alloc = ::operator new(32);
    g_disallow_allocations = false;
    STUTTO_ASSERT(g_allocation_detected);
    ::operator delete(dummy_alloc);
    g_allocation_detected = false;

    // Case 1: Pure filename (v0, no directory prefix)
    engine.update_target_pid(0, true);
    STUTTO_ASSERT(engine.is_target_waiting());
    STUTTO_ASSERT(engine.active_target_pid() == 0);
    send_process_start(9871, L"GameTest.exe", 0);
    STUTTO_ASSERT(!engine.is_target_waiting());
    STUTTO_ASSERT(engine.active_target_pid() == 9871);

    // Case 2: Windows backslash path (v1)
    engine.update_target_pid(0, true);
    STUTTO_ASSERT(engine.is_target_waiting());
    send_process_start(9872, L"C:\\Games\\Cyberpunk\\GameTest.exe", 1);
    STUTTO_ASSERT(!engine.is_target_waiting());
    STUTTO_ASSERT(engine.active_target_pid() == 9872);

    // Case 3: Forward slash path (v2)
    engine.update_target_pid(0, true);
    STUTTO_ASSERT(engine.is_target_waiting());
    send_process_start(9873, L"D:/Games/GameTest.exe", 2);
    STUTTO_ASSERT(!engine.is_target_waiting());
    STUTTO_ASSERT(engine.active_target_pid() == 9873);

    // Case 4: Multi-byte unicode characters in path (v3 with 1-subauthority SID)
    engine.update_target_pid(0, true);
    STUTTO_ASSERT(engine.is_target_waiting());
    send_process_start(9874, L"C:\\Jeux_Vid\u00E9o\\SteamApps\\GameTest.exe", 3, 1);
    STUTTO_ASSERT(!engine.is_target_waiting());
    STUTTO_ASSERT(engine.active_target_pid() == 9874);

    // Case 5: Waiting bypass test: when target is already attached / not waiting, ProcessStart skips target match
    STUTTO_ASSERT(!engine.is_target_waiting());
    STUTTO_ASSERT(engine.active_target_pid() == 9874);
    send_process_start(9875, L"C:\\Other\\GameTest.exe", 4, 2);
    STUTTO_ASSERT(!engine.is_target_waiting());
    STUTTO_ASSERT(engine.active_target_pid() == 9874); // Unchanged

    // Case 6: v4 long \Device\HarddiskVolume path (> MAX_PATH total length, short basename) + dwm.exe tracking
    std::wstring long_dir = L"\\Device\\HarddiskVolume3\\";
    for (int i = 0; i < 30; ++i) {
        long_dir += L"LongSubdirName\\";
    }
    const std::wstring long_game_path = long_dir + L"GameTest.exe";
    STUTTO_ASSERT(long_game_path.size() > MAX_PATH);
    engine.update_target_pid(0, true);
    send_process_start(9876, long_game_path.c_str(), 4, 3);
    STUTTO_ASSERT(!engine.is_target_waiting());
    STUTTO_ASSERT(engine.active_target_pid() == 9876);

    const std::wstring dwm_path = L"\\Device\\HarddiskVolume3\\Windows\\System32\\dwm.exe";
    send_process_start(4444, dwm_path.c_str(), 4, 1);
    STUTTO_ASSERT(mgr.dwm_pid() == 4444);

    // Case 7: Explicit overflow policy — basename length >= MAX_PATH skips matching
    const std::wstring oversized_basename = L"C:\\" + std::wstring(MAX_PATH + 4, L'A');
    engine.update_target_pid(0, true);
    send_process_start(9877, oversized_basename.c_str(), 4, 1);
    STUTTO_ASSERT(engine.is_target_waiting());
    STUTTO_ASSERT(engine.active_target_pid() == 0);

    mgr.set_running_for_test(false);
    std::cout << "  -> Kernel-Process ProcessStart v0-v4 extraction, long path, waiting bypass & zero-alloc guard PASSED.\n";
}

static void test_trigger_engine_stale_writer_generation_guard() {
    std::cout << "[TEST] Validating TriggerEngine stale-writer generation guard under race condition...\n";

    const uint64_t qpc_freq = get_qpc_frequency();
    TriggerConfig trig_cfg;
    trig_cfg.frame_trigger_mode = FrameTriggerMode::STATIC_ONLY;
    trig_cfg.present_threshold_ms = 25.0;
    trig_cfg.window_post_ms = 30.0;
    trig_cfg.cooldown_ms = 1000.0;

    TriggerEngine engine(trig_cfg, qpc_freq);
    const uint64_t t_base = get_current_qpc();

    // Step 1: Call engine.reset_test_seams(). Set pause_only_generation_for_test targeting Thread A only.
    engine.reset_test_seams();
    const uint64_t target_pause_gen = engine.current_claim_generation_for_test() + 1;
    engine.set_pause_only_generation_for_test(target_pause_gen);
    engine.set_pause_after_claim_for_test(true);

    // Step 2: Thread A calls public method on_dxgi_present (enters Phase 1 with my_gen = 1, pauses in Phase 2)
    std::atomic<bool> a_returned_true{false};
    std::thread thread_a([&]() {
        a_returned_true.store(engine.on_dxgi_present(1111, 100, 50.0, t_base, 0, 0), std::memory_order_release);
    });

    // Step 3: Test thread waits on while (!engine.claim_phase_entered_for_test()) cpu_pause();
    while (!engine.claim_phase_entered_for_test()) {
        cpu_pause();
    }

    // Step 4 (Two-call poll sequence):
    TriggerInfo tmp_info{};
    uint64_t tmp_from = 0, tmp_to = 0;
    // Call 1 (watchdog fires at t_base + 6s): state transitions CLAIMED -> COOLDOWN
    bool p1 = engine.poll_state(t_base + 6 * qpc_freq, tmp_info, tmp_from, tmp_to);
    STUTTO_ASSERT(!p1);
    STUTTO_ASSERT(engine.current_state() == TriggerState::COOLDOWN);

    // Call 2 (cooldown expires at t_base + 7s): state transitions COOLDOWN -> ARMED
    bool p2 = engine.poll_state(t_base + 7 * qpc_freq, tmp_info, tmp_from, tmp_to);
    STUTTO_ASSERT(!p2);
    STUTTO_ASSERT(engine.current_state() == TriggerState::ARMED);

    // Step 5: Thread B calls public method on_dxgi_present.
    // Thread B has my_gen = 2 != pause_only_generation_for_test (1), so it publishes payload B and returns true.
    std::atomic<bool> b_returned_true{false};
    std::thread thread_b([&]() {
        b_returned_true.store(engine.on_dxgi_present(2222, 200, 75.0, t_base + 8 * qpc_freq, 0, 0), std::memory_order_release);
    });
    thread_b.join();
    STUTTO_ASSERT(b_returned_true.load(std::memory_order_acquire));

    // Step 6: Test thread unpauses Thread A. Thread A resumes, enters Phase 3,
    // detects claim_generation_ == 2 != my_gen == 1, skips writing active_trigger_, fails Phase 4 CAS, returns false.
    engine.set_pause_after_claim_for_test(false);
    thread_a.join();
    STUTTO_ASSERT(!a_returned_true.load(std::memory_order_acquire));

    // Step 7: Advance QPC past post-window to FROZEN
    TriggerInfo out_trigger{};
    uint64_t out_from = 0, out_to = 0;
    bool p3 = engine.poll_state(t_base + 9 * qpc_freq, out_trigger, out_from, out_to);
    STUTTO_ASSERT(p3);

    // Step 8: Assert out_trigger.target_pid == 2222 and duration_ms == 75.0, proving Thread A never overwrote Thread B
    STUTTO_ASSERT(out_trigger.target_pid == 2222);
    STUTTO_ASSERT(out_trigger.duration_ms == 75.0);

    engine.on_report_completed(t_base + 9 * qpc_freq);
    std::cout << "  -> Stale writer generation guard and seqlock protection PASSED.\n";
}

static void test_trigger_engine_stale_writer_concurrent_claimed_race() {
    std::cout << "[TEST] Validating stale writer cannot steal CLAIMED state from active writer...\n";

    const uint64_t qpc_freq = get_qpc_frequency();
    TriggerConfig trig_cfg;
    trig_cfg.frame_trigger_mode = FrameTriggerMode::STATIC_ONLY;
    trig_cfg.present_threshold_ms = 25.0;
    trig_cfg.window_post_ms = 30.0;
    trig_cfg.cooldown_ms = 1000.0;

    TriggerEngine engine(trig_cfg, qpc_freq);
    const uint64_t t_base = get_current_qpc();

    // Thread A and B both pause when target is UINT64_MAX
    engine.reset_test_seams();
    const uint64_t gen_a = engine.current_claim_generation_for_test() + 1;
    const uint64_t gen_b = gen_a + 1;
    engine.set_pause_only_generation_for_test(UINT64_MAX);
    engine.set_pause_after_claim_for_test(true);

    std::atomic<bool> a_returned_true{false};
    std::thread thread_a([&]() {
        a_returned_true.store(engine.on_dxgi_present(1111, 100, 50.0, t_base, 0, 0), std::memory_order_release);
    });

    while (!engine.claim_phase_entered_for_test()) {
        cpu_pause();
    }

    // Watchdog and cooldown recovery
    TriggerInfo tmp_info{};
    uint64_t tmp_from = 0, tmp_to = 0;
    engine.poll_state(t_base + 6 * qpc_freq, tmp_info, tmp_from, tmp_to);
    engine.poll_state(t_base + 7 * qpc_freq, tmp_info, tmp_from, tmp_to);
    STUTTO_ASSERT(engine.current_state() == TriggerState::ARMED);

    // Thread B claims generation 2 and enters pause loop because target is UINT64_MAX
    std::atomic<bool> b_returned_true{false};
    std::thread thread_b([&]() {
        b_returned_true.store(engine.on_dxgi_present(2222, 200, 75.0, t_base + 8 * qpc_freq, 0, 0), std::memory_order_release);
    });

    // Wait until Thread B has claimed generation 2 and state is CLAIMED
    while (engine.current_state() != TriggerState::CLAIMED || engine.current_claim_generation_for_test() < gen_b) {
        cpu_pause();
    }
    for (int i = 0; i < 5000; ++i) cpu_pause();

    // Release Thread A by setting target_pause_gen exclusively to gen_b (Thread B stays paused)
    engine.set_pause_only_generation_for_test(gen_b);
    thread_a.join();

    // Stale Thread A must return false and must NOT have transitioned state_ from CLAIMED
    STUTTO_ASSERT(!a_returned_true.load(std::memory_order_acquire));
    STUTTO_ASSERT(engine.current_state() == TriggerState::CLAIMED);

    // Now release Thread B
    engine.set_pause_after_claim_for_test(false);
    thread_b.join();
    STUTTO_ASSERT(b_returned_true.load(std::memory_order_acquire));

    // Post-window collection to FROZEN
    TriggerInfo out_trigger{};
    uint64_t out_from = 0, out_to = 0;
    bool p = engine.poll_state(t_base + 9 * qpc_freq, out_trigger, out_from, out_to);
    STUTTO_ASSERT(p);
    STUTTO_ASSERT(out_trigger.target_pid == 2222);
    STUTTO_ASSERT(out_trigger.duration_ms == 75.0);

    engine.on_report_completed(t_base + 9 * qpc_freq);
    std::cout << "  -> Stale writer concurrent CLAIMED state protection PASSED.\n";
}

static void test_working_set_trim_cross_thread_correlation() {
    std::cout << "[TEST] Validating WorkingSetOutSwap Start/Stop correlation across different TIDs...\n";

    const uint64_t qpc_freq = get_qpc_frequency();
    FlightRecorder recorder(1024);
    TriggerConfig trig_cfg;
    trig_cfg.target_pid = 5432;
    TriggerEngine engine(trig_cfg, qpc_freq);

    EtwSessionConfig cfg;
    cfg.enable_kernel_memory = true;

    EtwSessionManager mgr(recorder, engine, cfg);
    mgr.set_running_for_test(true);

    const uint64_t baseline_evictions = mgr.unpaired_evictions();
    const uint64_t baseline_failures = mgr.insertion_failures();

    uint32_t target_pid = 5432;
    const uint64_t start_qpc = 1000000ULL;
    const uint64_t delta_ticks = (qpc_freq * 5) / 1000; // 5 ms
    const uint64_t stop_qpc = start_qpc + delta_ticks;

    // Event 4 (Start) on Thread 101
    EVENT_RECORD ev_start{};
    ev_start.EventHeader.ProviderId = KERNEL_MEMORY_PROVIDER_GUID;
    ev_start.EventHeader.EventDescriptor.Id = 4;
    ev_start.EventHeader.EventDescriptor.Task = 4;
    ev_start.EventHeader.EventDescriptor.Opcode = 1;
    ev_start.EventHeader.EventDescriptor.Version = 1;
    ev_start.EventHeader.TimeStamp.QuadPart = static_cast<LONGLONG>(start_qpc);
    ev_start.EventHeader.ProcessId = 4; // System process executing trim
    ev_start.EventHeader.ThreadId = 101;
    ev_start.UserData = &target_pid;
    ev_start.UserDataLength = sizeof(uint32_t);
    ev_start.UserContext = &mgr;

    EtwSessionManager::on_event_record(&ev_start);

    // Event 5 (Stop) on Thread 202 (different thread)
    struct StopPayload {
        uint32_t pid;
        uint32_t pad;
        uint64_t pages_processed;
    } stop_data{ target_pid, 0, 1024 };

    EVENT_RECORD ev_stop{};
    ev_stop.EventHeader.ProviderId = KERNEL_MEMORY_PROVIDER_GUID;
    ev_stop.EventHeader.EventDescriptor.Id = 5;
    ev_stop.EventHeader.EventDescriptor.Task = 4;
    ev_stop.EventHeader.EventDescriptor.Opcode = 2;
    ev_stop.EventHeader.EventDescriptor.Version = 1;
    ev_stop.EventHeader.TimeStamp.QuadPart = static_cast<LONGLONG>(stop_qpc);
    ev_stop.EventHeader.ProcessId = 4;
    ev_stop.EventHeader.ThreadId = 202; // Cross-thread completion
    ev_stop.UserData = &stop_data;
    ev_stop.UserDataLength = sizeof(stop_data);
    ev_stop.UserContext = &mgr;

    EtwSessionManager::on_event_record(&ev_stop);

    // Extract Stop event via snapshot across the event window
    uint64_t drops = 0;
    auto snap = recorder.snapshot(start_qpc, stop_qpc, &drops);
    STUTTO_ASSERT(snap.size() == 1);
    STUTTO_ASSERT(drops == 0);

    const auto& rec = snap[0];
    STUTTO_ASSERT(rec.category == static_cast<uint16_t>(EventCategory::MEM_WORKING_SET_TRIM));
    STUTTO_ASSERT(rec.pid == target_pid);
    STUTTO_ASSERT(rec.auxiliary_data == 1024ULL * 4096ULL);
    STUTTO_ASSERT(rec.duration_us >= 4999 && rec.duration_us <= 5001);

    // Verify table state and failure mode tracking against pre-test baseline
    STUTTO_ASSERT(mgr.unpaired_evictions() == baseline_evictions);
    STUTTO_ASSERT(mgr.unpaired_evictions() == 0);
    STUTTO_ASSERT(mgr.insertion_failures() == baseline_failures);
    STUTTO_ASSERT(mgr.insertion_failures() == 0);

    std::cout << "  -> Cross-TID working set trim correlated successfully ("
              << rec.duration_us << " us). PASSED.\n";
}

static void test_mpo_duplicate_path_adversarial_matrix() {
    std::cout << "[TEST] Validating dynamic MPO duplicate path threshold matrix...\n";
    const uint64_t qpc_freq = 10000000ULL; // 10 MHz synthetic

    // Helper lambda mirroring the production clamp formula. Used only to verify the
    // arithmetic of the constants themselves; the real function is exercised below.
    auto compute_thresh = [](double vblank_ms) -> uint64_t {
        if (vblank_ms <= 0.0) return stuttometer::DUPLICATE_PRESENT_PATH_DEFAULT_US;
        uint64_t vblank_us = static_cast<uint64_t>(vblank_ms * 1000.0);
        return std::clamp(
            static_cast<uint64_t>(vblank_us * stuttometer::DUPLICATE_PRESENT_PATH_VBLANK_FRACTION),
            stuttometer::DUPLICATE_PRESENT_PATH_FLOOR_US,
            stuttometer::DUPLICATE_PRESENT_PATH_CEILING_US
        );
    };

    // 1. 60 Hz (16.67 ms) -> 50% = 8335 us -> clamped to CEILING (3000 us)
    //    This is the case the ceiling exists for: 120 FPS uncapped on a 60 Hz panel
    //    produces 8333 us deltas, which must NOT be flagged as duplicate.
    STUTTO_ASSERT(compute_thresh(16.67) == 3000);
    {
        const uint64_t unclamped_60hz = static_cast<uint64_t>(16.67 * 1000.0 * 0.5);
        STUTTO_ASSERT(unclamped_60hz > stuttometer::DUPLICATE_PRESENT_PATH_CEILING_US);
    }

    // 2. 144 Hz (6.94 ms) -> 50% = 3470 us -> clamped to CEILING (3000 us)
    STUTTO_ASSERT(compute_thresh(6.94) == 3000);

    // 3. 200 Hz (5.00 ms) -> 50% = 2500 us -> within bounds
    STUTTO_ASSERT(compute_thresh(5.00) == 2500);

    // 4. 240 Hz (4.17 ms) -> 50% = 2085 us -> within bounds
    STUTTO_ASSERT(compute_thresh(4.17) == 2085);

    // 5. 360 Hz (2.78 ms) -> 50% = 1390 us -> clamped to FLOOR (2000 us)
    //    Proves that a min() without a floor would collapse below the artifact size.
    STUTTO_ASSERT(compute_thresh(2.78) == 2000);
    {
        const uint64_t unclamped_360hz = static_cast<uint64_t>(2.78 * 1000.0 * 0.5);
        STUTTO_ASSERT(unclamped_360hz < stuttometer::DUPLICATE_PRESENT_PATH_FLOOR_US);
    }

    // 6. Unset vblank (0.0 ms) -> defensive fallback
    STUTTO_ASSERT(compute_thresh(0.0) == stuttometer::DUPLICATE_PRESENT_PATH_DEFAULT_US);

    // 7. Strict Inequality Boundary Verification (floor, interior, ceiling):
    //    Frametime exactly at threshold must NOT be flagged (strict '<').
    // 7a. Interior (200 Hz -> 2500 us)
    {
        const uint64_t t1 = 1000000;
        const uint64_t t2 = t1 + stuttometer::ms_to_qpc_delta(2.5, qpc_freq); // exactly 2500 us
        auto res = stuttometer::calculate_effective_present_duration(
            t2, t1, t1, qpc_freq, stuttometer::PAUSE_CEILING_US, 5.0, 56, 43);
        STUTTO_ASSERT(!res.is_duplicate_present_path);

        const uint64_t t3 = t1 + stuttometer::ms_to_qpc_delta(2.499, qpc_freq); // 2499 us
        auto res2 = stuttometer::calculate_effective_present_duration(
            t3, t1, t1, qpc_freq, stuttometer::PAUSE_CEILING_US, 5.0, 56, 43);
        STUTTO_ASSERT(res2.is_duplicate_present_path);
    }
    // 7b. Floor boundary (360 Hz -> clamped to 2000 us)
    {
        const uint64_t t1 = 1000000;
        const uint64_t t2 = t1 + stuttometer::ms_to_qpc_delta(2.0, qpc_freq); // exactly 2000 us
        auto res = stuttometer::calculate_effective_present_duration(
            t2, t1, t1, qpc_freq, stuttometer::PAUSE_CEILING_US, 2.78, 56, 43);
        STUTTO_ASSERT(!res.is_duplicate_present_path);

        const uint64_t t3 = t1 + stuttometer::ms_to_qpc_delta(1.999, qpc_freq); // 1999 us
        auto res2 = stuttometer::calculate_effective_present_duration(
            t3, t1, t1, qpc_freq, stuttometer::PAUSE_CEILING_US, 2.78, 56, 43);
        STUTTO_ASSERT(res2.is_duplicate_present_path);
    }
    // 7c. Ceiling boundary (60 Hz -> clamped to 3000 us)
    {
        const uint64_t t1 = 1000000;
        const uint64_t t2 = t1 + stuttometer::ms_to_qpc_delta(3.0, qpc_freq); // exactly 3000 us
        auto res = stuttometer::calculate_effective_present_duration(
            t2, t1, t1, qpc_freq, stuttometer::PAUSE_CEILING_US, 16.67, 56, 43);
        STUTTO_ASSERT(!res.is_duplicate_present_path);

        const uint64_t t3 = t1 + stuttometer::ms_to_qpc_delta(2.999, qpc_freq); // 2999 us
        auto res2 = stuttometer::calculate_effective_present_duration(
            t3, t1, t1, qpc_freq, stuttometer::PAUSE_CEILING_US, 16.67, 56, 43);
        STUTTO_ASSERT(res2.is_duplicate_present_path);
    }
    // 7d. Ceiling boundary (144 Hz -> clamped to 3000 us)
    {
        const uint64_t t1 = 1000000;
        const uint64_t t2 = t1 + stuttometer::ms_to_qpc_delta(3.0, qpc_freq); // exactly 3000 us
        auto res = stuttometer::calculate_effective_present_duration(
            t2, t1, t1, qpc_freq, stuttometer::PAUSE_CEILING_US, 6.94, 56, 43);
        STUTTO_ASSERT(!res.is_duplicate_present_path);

        const uint64_t t3 = t1 + stuttometer::ms_to_qpc_delta(2.999, qpc_freq); // 2999 us
        auto res2 = stuttometer::calculate_effective_present_duration(
            t3, t1, t1, qpc_freq, stuttometer::PAUSE_CEILING_US, 6.94, 56, 43);
        STUTTO_ASSERT(res2.is_duplicate_present_path);
    }
    // 7e. Interior boundary (240 Hz -> 2085 us)
    {
        const uint64_t t1 = 1000000;
        const uint64_t t2 = t1 + stuttometer::ms_to_qpc_delta(2.085, qpc_freq); // exactly 2085 us
        auto res = stuttometer::calculate_effective_present_duration(
            t2, t1, t1, qpc_freq, stuttometer::PAUSE_CEILING_US, 4.17, 56, 43);
        STUTTO_ASSERT(!res.is_duplicate_present_path);

        const uint64_t t3 = t1 + stuttometer::ms_to_qpc_delta(2.084, qpc_freq); // 2084 us
        auto res2 = stuttometer::calculate_effective_present_duration(
            t3, t1, t1, qpc_freq, stuttometer::PAUSE_CEILING_US, 4.17, 56, 43);
        STUTTO_ASSERT(res2.is_duplicate_present_path);
    }
    // 7f. Defensive fallback boundary (0.0 ms -> fallback to 2000 us)
    {
        const uint64_t t1 = 1000000;
        const uint64_t t2 = t1 + stuttometer::ms_to_qpc_delta(2.0, qpc_freq); // exactly 2000 us
        auto res = stuttometer::calculate_effective_present_duration(
            t2, t1, t1, qpc_freq, stuttometer::PAUSE_CEILING_US, 0.0, 56, 43);
        STUTTO_ASSERT(!res.is_duplicate_present_path);

        const uint64_t t3 = t1 + stuttometer::ms_to_qpc_delta(1.999, qpc_freq); // 1999 us
        auto res2 = stuttometer::calculate_effective_present_duration(
            t3, t1, t1, qpc_freq, stuttometer::PAUSE_CEILING_US, 0.0, 56, 43);
        STUTTO_ASSERT(res2.is_duplicate_present_path);
    }
    // 7g. Default parameter fallback (omitted vblank_interval_ms & stop-ID arguments -> non-duplicate 5-arg call)
    {
        const uint64_t t1 = 1000000;
        const uint64_t t2 = t1 + stuttometer::ms_to_qpc_delta(2.0, qpc_freq); // 2000 us
        auto res = stuttometer::calculate_effective_present_duration(
            t2, t1, t1, qpc_freq, stuttometer::PAUSE_CEILING_US);
        STUTTO_ASSERT(!res.is_duplicate_present_path);
        STUTTO_ASSERT(res.effective_dur_us == 2000);

        const uint64_t t3 = t1 + stuttometer::ms_to_qpc_delta(1.5, qpc_freq); // 1500 us
        auto res2 = stuttometer::calculate_effective_present_duration(
            t3, t1, t1, qpc_freq, stuttometer::PAUSE_CEILING_US);
        STUTTO_ASSERT(!res2.is_duplicate_present_path);
        STUTTO_ASSERT(res2.effective_dur_us == 1500);
    }
    // 7h. Negative vblank input guard (e.g. -5.0 ms -> defensive fallback to 2000 us)
    {
        const uint64_t t1 = 1000000;
        const uint64_t t2 = t1 + stuttometer::ms_to_qpc_delta(2.0, qpc_freq); // exactly 2000 us
        auto res = stuttometer::calculate_effective_present_duration(
            t2, t1, t1, qpc_freq, stuttometer::PAUSE_CEILING_US, -5.0, 56, 43);
        STUTTO_ASSERT(!res.is_duplicate_present_path);

        const uint64_t t3 = t1 + stuttometer::ms_to_qpc_delta(1.999, qpc_freq); // 1999 us
        auto res2 = stuttometer::calculate_effective_present_duration(
            t3, t1, t1, qpc_freq, stuttometer::PAUSE_CEILING_US, -5.0, 56, 43);
        STUTTO_ASSERT(res2.is_duplicate_present_path);
    }
    // 7i. Domain scenario: Uncapped 120 FPS (8.333 ms = 8333 us) on 60 Hz display (16.67 ms vblank)
    //     Must NOT be flagged as duplicate (protected by the 3000 us ceiling).
    {
        const uint64_t t1 = 1000000;
        const uint64_t t2 = t1 + stuttometer::ms_to_qpc_delta(8.333, qpc_freq);
        auto res = stuttometer::calculate_effective_present_duration(
            t2, t1, t1, qpc_freq, stuttometer::PAUSE_CEILING_US, 16.67, 56, 43);
        STUTTO_ASSERT(!res.is_duplicate_present_path);
    }
    // 7j. Domain scenario: MPO driver artifact (~1.7 ms) on 360 Hz display (2.78 ms vblank)
    //     Without floor, threshold would be 1390 us (misses artifact). With 2000 us floor, MUST be flagged.
    {
        const uint64_t t1 = 1000000;
        const uint64_t t2 = t1 + stuttometer::ms_to_qpc_delta(1.7, qpc_freq); // 1700 us
        auto res = stuttometer::calculate_effective_present_duration(
            t2, t1, t1, qpc_freq, stuttometer::PAUSE_CEILING_US, 2.78, 56, 43);
        STUTTO_ASSERT(res.is_duplicate_present_path);
    }
    // 7k. Domain scenario: MPO driver artifact (~1.7 ms) on 500 Hz display (2.0 ms vblank)
    //     Without floor, threshold would be 1000 us (misses artifact). With 2000 us floor, MUST be flagged.
    {
        const uint64_t t1 = 1000000;
        const uint64_t t2 = t1 + stuttometer::ms_to_qpc_delta(1.7, qpc_freq); // 1700 us
        auto res = stuttometer::calculate_effective_present_duration(
            t2, t1, t1, qpc_freq, stuttometer::PAUSE_CEILING_US, 2.0, 56, 43);
        STUTTO_ASSERT(res.is_duplicate_present_path);
    }
    // 7l. Cross-path Stop-ID evidence matrix (A3):
    //     Same-path high-FPS (43->43 @ 1.5 ms = 667 FPS) and unknown IDs (0->0 @ 1.5 ms) must NOT be flagged.
    //     Cross-path (43->56 @ 1.5 ms) MUST be flagged; cross-path above threshold (43->56 @ 10 ms) must NOT.
    {
        const uint64_t t1 = 1000000;
        const uint64_t t_fast = t1 + stuttometer::ms_to_qpc_delta(1.5, qpc_freq);
        const uint64_t t_slow = t1 + stuttometer::ms_to_qpc_delta(10.0, qpc_freq);

        auto res_same = stuttometer::calculate_effective_present_duration(
            t_fast, t1, t1, qpc_freq, stuttometer::PAUSE_CEILING_US, 5.0, 43, 43);
        STUTTO_ASSERT(!res_same.is_duplicate_present_path);

        auto res_cross_fast = stuttometer::calculate_effective_present_duration(
            t_fast, t1, t1, qpc_freq, stuttometer::PAUSE_CEILING_US, 5.0, 56, 43);
        STUTTO_ASSERT(res_cross_fast.is_duplicate_present_path);

        auto res_cross_slow = stuttometer::calculate_effective_present_duration(
            t_slow, t1, t1, qpc_freq, stuttometer::PAUSE_CEILING_US, 5.0, 56, 43);
        STUTTO_ASSERT(!res_cross_slow.is_duplicate_present_path);

        auto res_unknown = stuttometer::calculate_effective_present_duration(
            t_fast, t1, t1, qpc_freq, stuttometer::PAUSE_CEILING_US, 5.0, 0, 0);
        STUTTO_ASSERT(!res_unknown.is_duplicate_present_path);
    }

    // 8. End-to-End Caller Path: synthesize 42/43 + 55/56 through EtwSessionManager
    //    at a 200 Hz vblank (5.0 ms -> 2500 us threshold) and assert the 56-Stop flag.
    {
        stuttometer::TriggerConfig trig_cfg;
        trig_cfg.vblank_interval_ms = 5.0;   // 200 Hz
        trig_cfg.target_pid = 1234;

        stuttometer::FlightRecorder recorder(1024);
        stuttometer::TriggerEngine engine(trig_cfg, qpc_freq);

        stuttometer::EtwSessionConfig etw_cfg;
        etw_cfg.enable_dxgi = true;

        stuttometer::EtwSessionManager mgr(recorder, engine, etw_cfg);
        mgr.set_running_for_test(true);

        const uint32_t pid = 1234;
        const uint32_t tid_std = 100;
        const uint32_t tid_mpo = 200;
        const uint64_t swapchain = 0xDEADBEEF0000ULL;

        // Case A: MPO artifact 0.3 ms after 43-Stop -> MUST be flagged duplicate.
        // Base timestamp chosen to keep the initial 43-Stop as a baseline reset.
        const uint64_t baseA = 10000000ULL;
        push_present_start(mgr, 42, pid, tid_std, baseA, swapchain);
        push_present_stop (mgr, 43, pid, tid_std, baseA + stuttometer::ms_to_qpc_delta(0.5, qpc_freq));
        push_present_start(mgr, 55, pid, tid_mpo, baseA + stuttometer::ms_to_qpc_delta(0.5, qpc_freq), swapchain);
        push_present_stop (mgr, 56, pid, tid_mpo, baseA + stuttometer::ms_to_qpc_delta(0.8, qpc_freq));

        // Case B: 3.0 ms after 43-Stop -> MUST NOT be flagged.
        // Gap chosen so the 43-Stop is a baseline-reset-free frame and the 56-Stop's
        // inter-Stop delta (3.0 ms) safely exceeds the 2.5 ms threshold.
        const uint64_t baseB = baseA + stuttometer::ms_to_qpc_delta(1000.0, qpc_freq);
        push_present_start(mgr, 42, pid, tid_std, baseB, swapchain);
        push_present_stop (mgr, 43, pid, tid_std, baseB + stuttometer::ms_to_qpc_delta(0.5, qpc_freq));
        push_present_start(mgr, 55, pid, tid_mpo, baseB + stuttometer::ms_to_qpc_delta(0.5, qpc_freq), swapchain);
        push_present_stop (mgr, 56, pid, tid_mpo, baseB + stuttometer::ms_to_qpc_delta(3.5, qpc_freq));

        uint64_t drops = 0;
        auto snap = recorder.snapshot(baseA, baseB + stuttometer::ms_to_qpc_delta(10.0, qpc_freq), &drops);

        bool found_flagged = false;
        bool found_unflagged = false;
        for (const auto& rec : snap) {
            if (rec.event_id != 56) continue;
            const bool is_dup = (rec.flags & stuttometer::EventFlags::DXGI_DUPLICATE_PRESENT_PATH) != 0;
            if (is_dup) found_flagged = true;
            else        found_unflagged = true;
        }
        STUTTO_ASSERT(found_flagged);
        STUTTO_ASSERT(found_unflagged);

        mgr.set_running_for_test(false);
    }

    std::cout << "  -> Dynamic MPO duplicate path adversarial matrix PASSED.\n";
}

static void test_dpc_12byte_payload_rejection() {
    std::cout << "[TEST] Validating 12-byte DPC/ISR MOF payload rejection vs 16-byte acceptance (F5)...\n";

    const uint64_t qpc_freq = get_qpc_frequency();
    FlightRecorder recorder(1024);
    TriggerConfig trig_cfg;
    TriggerEngine engine(trig_cfg, qpc_freq);
    EtwSessionConfig cfg;
    cfg.enable_kernel_dpc = true;

    EtwSessionManager mgr(recorder, engine, cfg);
    mgr.set_running_for_test(true);

    const uint64_t t_now = 100000000ULL;
    const uint64_t delta_ticks = qpc_freq / 1000; // 1.0 ms in QPC domain

    // 1. Synthesize 12-byte DPC payload (32-bit InitialTime + 64-bit Routine)
    #pragma pack(push, 1)
    struct Dpc12BytePayload {
        uint32_t initial_time;
        uint64_t routine;
    } p12{ static_cast<uint32_t>(t_now - delta_ticks), 0xFFFFF80012345678ULL };
    #pragma pack(pop)

    EVENT_RECORD ev12{};
    ev12.UserContext = &mgr;
    ev12.EventHeader.ProviderId = PERFINFO_MOF_GUID;
    ev12.EventHeader.EventDescriptor.Opcode = 68; // KERNEL_OPCODE_DPC_CLASSIC
    ev12.EventHeader.TimeStamp.QuadPart = static_cast<LONGLONG>(t_now);
    ev12.UserData = &p12;
    ev12.UserDataLength = sizeof(p12); // exactly 12 bytes
    STUTTO_ASSERT(mgr.short_dpc_drops() == 0);
    {
        stuttometer::test::ScopedNoAllocGuard guard;
        EtwSessionManager::on_event_record(&ev12);
        STUTTO_ASSERT(!guard.detected());
    }
    STUTTO_ASSERT(mgr.short_dpc_drops() == 1);
    STUTTO_ASSERT((mgr.short_dpc_first_info() & 0xFFFFU) == sizeof(p12));
    STUTTO_ASSERT(((mgr.short_dpc_first_info() >> 16) & 0xFFFFU) == 68);

    // Assert that 12-byte payload was rejected (data_ok=false -> did not enter flight recorder)
    uint64_t drops = 0;
    auto snap12 = recorder.snapshot(t_now - (delta_ticks * 10), t_now + (delta_ticks * 10), &drops);
    STUTTO_ASSERT(snap12.empty());

    // 2. Synthesize 16-byte DPC payload (64-bit InitialTime + 64-bit Routine)
    #pragma pack(push, 1)
    struct Dpc16BytePayload {
        uint64_t initial_time;
        uint64_t routine;
    } p16{ t_now - delta_ticks, 0xFFFFF80012345678ULL };
    #pragma pack(pop)

    EVENT_RECORD ev16{};
    ev16.UserContext = &mgr;
    ev16.EventHeader.ProviderId = PERFINFO_MOF_GUID;
    ev16.EventHeader.EventDescriptor.Opcode = 68; // KERNEL_OPCODE_DPC_CLASSIC
    ev16.EventHeader.TimeStamp.QuadPart = static_cast<LONGLONG>(t_now);
    ev16.UserData = &p16;
    ev16.UserDataLength = sizeof(p16); // exactly 16 bytes
    EtwSessionManager::on_event_record(&ev16);

    // Assert that 16-byte payload was accepted and recorded with correct duration
    auto snap16 = recorder.snapshot(t_now - 100000, t_now + 100000, &drops);
    STUTTO_ASSERT(snap16.size() == 1);
    STUTTO_ASSERT(snap16[0].category == static_cast<uint16_t>(EventCategory::DPC));
    STUTTO_ASSERT(snap16[0].duration_us == 1000);
    STUTTO_ASSERT(snap16[0].auxiliary_data == 0xFFFFF80012345678ULL);

    mgr.set_running_for_test(false);
    std::cout << "  -> 12-byte rejection vs 16-byte acceptance PASSED.\n";
}

static void test_kernel_mof_guid_routing() {
    std::cout << "[TEST] Validating Kernel MOF Provider GUID routing in on_event_record...\n";

    const uint64_t qpc_freq = get_qpc_frequency();
    FlightRecorder recorder(1024);
    TriggerConfig trig_cfg;
    TriggerEngine engine(trig_cfg, qpc_freq);
    EtwSessionConfig cfg;
    cfg.enable_kernel_dpc = true;
    cfg.enable_kernel_cswitch = true;
    cfg.enable_kernel_disk = true;
    cfg.enable_kernel_pagefault = true;

    EtwSessionManager mgr(recorder, engine, cfg);
    mgr.set_running_for_test(true);

    const uint64_t t_base = 200000000ULL;

    // 1. DPC/ISR MOF: PERFINFO_MOF_GUID with Opcode 68 and 16-byte valid payload
    #pragma pack(push, 1)
    struct DpcPayload {
        uint64_t initial_time{t_base - 1000};
        uint64_t routine{0xFFFFF80151F78950ULL};
    } dpc_data;
    #pragma pack(pop)

    EVENT_RECORD ev_dpc{};
    ev_dpc.UserContext = &mgr;
    ev_dpc.EventHeader.ProviderId = PERFINFO_MOF_GUID;
    ev_dpc.EventHeader.EventDescriptor.Opcode = 68;
    ev_dpc.EventHeader.TimeStamp.QuadPart = static_cast<LONGLONG>(t_base);
    ev_dpc.UserData = &dpc_data;
    ev_dpc.UserDataLength = sizeof(dpc_data);
    EtwSessionManager::on_event_record(&ev_dpc);

    // 2. CSwitch: THREAD_GUID with Opcode 36 and >= 15-byte payload
    #pragma pack(push, 1)
    struct CSwitchPayload {
        uint32_t new_tid{1001};
        uint32_t old_tid{1002};
        uint8_t dummy[6]{};
        uint8_t old_state{2};
    } cswitch_data;
    #pragma pack(pop)

    EVENT_RECORD ev_cswitch{};
    ev_cswitch.UserContext = &mgr;
    ev_cswitch.EventHeader.ProviderId = THREAD_GUID;
    ev_cswitch.EventHeader.EventDescriptor.Opcode = 36;
    ev_cswitch.EventHeader.TimeStamp.QuadPart = static_cast<LONGLONG>(t_base + 1000);
    ev_cswitch.UserData = &cswitch_data;
    ev_cswitch.UserDataLength = sizeof(cswitch_data);
    EtwSessionManager::on_event_record(&ev_cswitch);

    // 3. Disk: DISK_IO_GUID with Opcode 12 (Init) then Opcode 10 (Read) to emit completed record
    constexpr uint64_t TEST_IRP = 0xFFFFFA80AABBCCDDULL;
    #pragma pack(push, 1)
    struct DiskInitPayload {
        uint64_t irp{0};
        uint32_t tid{500};
    } disk_init_data{TEST_IRP, 500};
    struct DiskReadPayload {
        uint64_t dummy1{0};
        uint32_t size_bytes{4096};
        uint8_t dummy2[20]{};
        uint64_t irp{0};
    } disk_read_data{0, 4096, {}, TEST_IRP};
    #pragma pack(pop)

    EVENT_RECORD ev_disk_init{};
    ev_disk_init.UserContext = &mgr;
    ev_disk_init.EventHeader.ProviderId = DISK_IO_GUID;
    ev_disk_init.EventHeader.EventDescriptor.Opcode = 12; // KERNEL_OPCODE_DISK_READ_INIT
    ev_disk_init.EventHeader.TimeStamp.QuadPart = static_cast<LONGLONG>(t_base + 1500);
    ev_disk_init.EventHeader.ProcessId = 1234;
    ev_disk_init.EventHeader.ThreadId = 500;
    ev_disk_init.UserData = &disk_init_data;
    ev_disk_init.UserDataLength = sizeof(disk_init_data);
    EtwSessionManager::on_event_record(&ev_disk_init);

    EVENT_RECORD ev_disk_read{};
    ev_disk_read.UserContext = &mgr;
    ev_disk_read.EventHeader.ProviderId = DISK_IO_GUID;
    ev_disk_read.EventHeader.EventDescriptor.Opcode = 10; // KERNEL_OPCODE_DISK_READ
    ev_disk_read.EventHeader.TimeStamp.QuadPart = static_cast<LONGLONG>(t_base + 2000);
    ev_disk_read.UserData = &disk_read_data;
    ev_disk_read.UserDataLength = sizeof(disk_read_data);
    EtwSessionManager::on_event_record(&ev_disk_read);

    // 4. Page Fault: PAGE_FAULT_GUID with Opcode 32 (HardFault) and 40-byte payload
    #pragma pack(push, 1)
    struct PageFaultPayload {
        int64_t initial_time{static_cast<int64_t>(t_base + 2200)};
        uint8_t dummy[16]{};
        uint64_t file_obj{0xDEADBEEFULL};
        uint32_t pad{0};
        uint32_t byte_count{4096};
    } pf_data;
    #pragma pack(pop)
    static_assert(sizeof(PageFaultPayload) == 40, "PageFaultPayload must be 40 bytes");
    static_assert(offsetof(PageFaultPayload, byte_count) == 36, "byte_count must be at offset 36 to match handler");

    EVENT_RECORD ev_pf{};
    ev_pf.UserContext = &mgr;
    ev_pf.EventHeader.ProviderId = PAGE_FAULT_GUID;
    ev_pf.EventHeader.EventDescriptor.Opcode = 32; // KERNEL_OPCODE_HARDFAULT
    ev_pf.EventHeader.TimeStamp.QuadPart = static_cast<LONGLONG>(t_base + 2500);
    ev_pf.UserData = &pf_data;
    ev_pf.UserDataLength = sizeof(pf_data);
    EtwSessionManager::on_event_record(&ev_pf);

    mgr.set_running_for_test(false);

    uint64_t drops = 0;
    auto snap = recorder.snapshot(t_base - 100, t_base + 5000, &drops);
    STUTTO_ASSERT(snap.size() == 4);

    bool found_dpc = false, found_cswitch = false, found_disk = false, found_pf = false;
    for (const auto& r : snap) {
        if (r.category == static_cast<uint16_t>(EventCategory::DPC)) found_dpc = true;
        if (r.category == static_cast<uint16_t>(EventCategory::CSWITCH)) found_cswitch = true;
        if (r.category == static_cast<uint16_t>(EventCategory::DISK)) found_disk = true;
        if (r.category == static_cast<uint16_t>(EventCategory::PAGE_FAULT)) {
            found_pf = true;
            STUTTO_ASSERT(r.auxiliary_data == 4096);
            const uint64_t expected_pf_dur_us = (300ULL * 1000000ULL) / qpc_freq;
            STUTTO_ASSERT(r.duration_us == expected_pf_dur_us);
        }
    }
    STUTTO_ASSERT(found_dpc);
    STUTTO_ASSERT(found_cswitch);
    STUTTO_ASSERT(found_disk);
    STUTTO_ASSERT(found_pf);

    std::cout << "  -> PERFINFO_MOF, THREAD, DISK_IO, and PAGE_FAULT event routing PASSED.\n";
}

static void test_dpc_cross_domain_timestamp_translation() {
    std::cout << "[TEST] Validating DPC FILETIME -> QPC cross-domain duration translation...\n";

    const uint64_t qpc_freq = get_qpc_frequency();
    FlightRecorder recorder(1024);
    TriggerConfig trig_cfg;
    TriggerEngine engine(trig_cfg, qpc_freq);
    EtwSessionConfig cfg;
    cfg.enable_kernel_dpc = true;

    EtwSessionManager mgr(recorder, engine, cfg);
    mgr.set_running_for_test(true);

    // Prime the sync pair: FILETIME (~1.34e17) and QPC (~3.3e11)
    constexpr uint64_t sync_utc = 134358865120687882ULL; // Real FILETIME (100ns since 1601)
    const uint64_t sync_qpc = 339191978391ULL;           // Real QPC ticks

    mgr.update_sync_time_for_test(sync_utc, sync_qpc);

    // DPC completes 1.0 ms (10,000 FILETIME ticks) after sync:
    const uint64_t delta_ft = 10000ULL; // 1 ms in 100ns units
    const uint64_t ev_ft = sync_utc + delta_ft;

    // Derived event QPC using same formula as production code
    const uint64_t q = delta_ft / FILETIME_TICKS_PER_SEC;
    const uint64_t r = delta_ft % FILETIME_TICKS_PER_SEC;
    const uint64_t delta_qpc = (q * qpc_freq) + ((r * qpc_freq) / FILETIME_TICKS_PER_SEC);
    const uint64_t event_qpc = sync_qpc + delta_qpc;

    // DPC began 250 us earlier in QPC domain:
    const uint64_t expected_dur_us = 250ULL;
    const uint64_t dpc_dur_ticks = (expected_dur_us * qpc_freq) / 1000000ULL;
    const uint64_t initial_qpc = event_qpc - dpc_dur_ticks;

    #pragma pack(push, 1)
    struct DpcPayload {
        uint64_t initial_time;
        uint64_t routine;
    } p{ initial_qpc, 0xFFFFF80151F78950ULL };
    #pragma pack(pop)

    EVENT_RECORD ev{};
    ev.UserContext = &mgr;
    ev.EventHeader.ProviderId = PERFINFO_MOF_GUID;
    ev.EventHeader.EventDescriptor.Opcode = 68; // KERNEL_OPCODE_DPC
    ev.EventHeader.TimeStamp.QuadPart = static_cast<LONGLONG>(ev_ft);
    ev.UserData = &p;
    ev.UserDataLength = sizeof(p);

    EtwSessionManager::on_event_record(&ev);

    mgr.set_running_for_test(false);

    uint64_t drops = 0;
    auto snap = recorder.snapshot(event_qpc - 100, event_qpc + 100, &drops);
    STUTTO_ASSERT(snap.size() == 1);

    const auto& rec = snap[0];
    STUTTO_ASSERT(rec.category == static_cast<uint16_t>(EventCategory::DPC));

    // Phase 1 single-domain invariant: on_event_record normalizes any FILETIME header
    // timestamp into QPC at ingestion so FlightRecorder, TriggerEngine, and tables
    // all operate in one QPC domain.
    STUTTO_ASSERT(rec.qpc_timestamp == event_qpc);

    // Duration is accurately translated across time domains
    STUTTO_ASSERT(rec.duration_us == expected_dur_us);
    STUTTO_ASSERT(rec.auxiliary_data == 0xFFFFF80151F78950ULL);

    std::cout << "  -> Cross-domain DPC translation (dur=" << rec.duration_us
              << "us, qpc_ts=" << rec.qpc_timestamp << ") PASSED.\n";
}

static void test_dpc_pre_sync_underflow_guard() {
    std::cout << "[TEST] Validating pre-sync DPC underflow guard (ctx.timestamp < sync_utc)...\n";

    const uint64_t qpc_freq = get_qpc_frequency();
    FlightRecorder recorder(1024);
    TriggerConfig trig_cfg;
    TriggerEngine engine(trig_cfg, qpc_freq);
    EtwSessionConfig cfg;
    cfg.enable_kernel_dpc = true;

    EtwSessionManager mgr(recorder, engine, cfg);
    mgr.set_running_for_test(true);

    constexpr uint64_t sync_utc = 134358865120687882ULL;
    const uint64_t sync_qpc = 339191978391ULL;

    mgr.update_sync_time_for_test(sync_utc, sync_qpc);

    // Event arrived with timestamp 500 ticks BEFORE sync snapshot:
    const uint64_t delta_ft = 500ULL;
    const uint64_t ev_ft = sync_utc - delta_ft;

    const uint64_t q = delta_ft / FILETIME_TICKS_PER_SEC;
    const uint64_t r = delta_ft % FILETIME_TICKS_PER_SEC;
    const uint64_t delta_qpc = (q * qpc_freq) + ((r * qpc_freq) / FILETIME_TICKS_PER_SEC);
    const uint64_t event_qpc = (sync_qpc >= delta_qpc) ? (sync_qpc - delta_qpc) : 0;

    const uint64_t expected_dur_us = 100ULL;
    const uint64_t dpc_dur_ticks = (expected_dur_us * qpc_freq) / 1000000ULL;
    const uint64_t initial_qpc = event_qpc - dpc_dur_ticks;

    #pragma pack(push, 1)
    struct DpcPayload {
        uint64_t initial_time;
        uint64_t routine;
    } p{ initial_qpc, 0xFFFFF80151ED2C50ULL };
    #pragma pack(pop)

    EVENT_RECORD ev{};
    ev.UserContext = &mgr;
    ev.EventHeader.ProviderId = PERFINFO_MOF_GUID;
    ev.EventHeader.EventDescriptor.Opcode = 68;
    ev.EventHeader.TimeStamp.QuadPart = static_cast<LONGLONG>(ev_ft);
    ev.UserData = &p;
    ev.UserDataLength = sizeof(p);

    EtwSessionManager::on_event_record(&ev);

    mgr.set_running_for_test(false);

    uint64_t drops = 0;
    auto snap = recorder.snapshot(event_qpc - 100, event_qpc + 100, &drops);
    STUTTO_ASSERT(snap.size() == 1);
    STUTTO_ASSERT(snap[0].duration_us == expected_dur_us);
    STUTTO_ASSERT(snap[0].qpc_timestamp == event_qpc);

    std::cout << "  -> Pre-sync DPC underflow guard PASSED.\n";
}

static void test_page_fault_all_domain_translations() {
    std::cout << "[TEST] Validating PageFault_HardFault multi-domain duration translations...\n";

    const uint64_t qpc_freq = get_qpc_frequency();
    FlightRecorder recorder(1024);
    TriggerConfig trig_cfg;
    TriggerEngine engine(trig_cfg, qpc_freq);
    EtwSessionConfig cfg;
    cfg.enable_kernel_pagefault = true;

    EtwSessionManager mgr(recorder, engine, cfg);
    mgr.set_running_for_test(true);

    const uint64_t initial_unpaired = mgr.unpaired_evictions();
    const uint64_t initial_ins_fail = mgr.insertion_failures();

    // Setup reference sync pair: FILETIME (~1.34e17) and QPC (~3.3e11)
    constexpr uint64_t sync_utc = 134358865120687882ULL;
    const uint64_t sync_qpc = 339191978391ULL;
    mgr.update_sync_time_for_test(sync_utc, sync_qpc);

    #pragma pack(push, 1)
    struct PageFaultPayload {
        int64_t initial_time{0};
        uint8_t dummy[16]{};
        uint64_t file_obj{0xCAFEBABEU};
        uint32_t pad{0};
        uint32_t byte_count{8192};
    };
    #pragma pack(pop)

    auto emit_fault_event = [&](uint64_t event_ts, int64_t init_time) {
        PageFaultPayload pf;
        pf.initial_time = init_time;
        EVENT_RECORD ev{};
        ev.UserContext = &mgr;
        ev.EventHeader.ProviderId = PAGE_FAULT_GUID;
        ev.EventHeader.EventDescriptor.Opcode = 32; // KERNEL_OPCODE_HARDFAULT
        ev.EventHeader.TimeStamp.QuadPart = static_cast<LONGLONG>(event_ts);
        ev.UserData = &pf;
        ev.UserDataLength = sizeof(pf);
        EtwSessionManager::on_event_record(&ev);
    };

    // --- Sub-case 1: Domain 4 after ingestion normalization (FILETIME header -> QPC + FILETIME payload) ---
    // Delta = 50,000 100ns ticks = 5,000 us = 5 ms
    const uint64_t d1_init_ft = sync_utc + 10000ULL;
    const uint64_t d1_end_ft  = d1_init_ft + 50000ULL;
    const uint64_t d1_end_qpc = filetime_to_qpc(d1_end_ft, sync_utc, sync_qpc, qpc_freq);
    emit_fault_event(d1_end_ft, static_cast<int64_t>(d1_init_ft));

    uint64_t drops = 0;
    auto snap1 = recorder.snapshot(d1_end_qpc - 10, d1_end_qpc + 10, &drops);
    STUTTO_ASSERT(snap1.size() == 1);
    STUTTO_ASSERT(snap1[0].category == static_cast<uint16_t>(EventCategory::PAGE_FAULT));
    STUTTO_ASSERT(snap1[0].qpc_timestamp == d1_end_qpc);
    STUTTO_ASSERT(snap1[0].duration_us == 5000);
    STUTTO_ASSERT(snap1[0].auxiliary_data == 8192);

    // --- Sub-case 2: Domain 3 after ingestion normalization (FILETIME header -> QPC + QPC payload) ---
    // Event is 70,000 FT ticks (7 ms) after sync. Expected fault duration = 400 us.
    const uint64_t d2_delta_ft = 70000ULL;
    const uint64_t d2_end_ft = sync_utc + d2_delta_ft;
    const uint64_t q2 = d2_delta_ft / FILETIME_TICKS_PER_SEC;
    const uint64_t r2 = d2_delta_ft % FILETIME_TICKS_PER_SEC;
    const uint64_t d2_event_qpc = sync_qpc + (q2 * qpc_freq) + ((r2 * qpc_freq) / FILETIME_TICKS_PER_SEC);
    const uint64_t d2_dur_ticks = (400ULL * qpc_freq) / 1000000ULL;
    const uint64_t d2_init_qpc = d2_event_qpc - d2_dur_ticks;
    emit_fault_event(d2_end_ft, static_cast<int64_t>(d2_init_qpc));

    auto snap2 = recorder.snapshot(d2_event_qpc - 10, d2_event_qpc + 10, &drops);
    STUTTO_ASSERT(snap2.size() == 1);
    STUTTO_ASSERT(snap2[0].category == static_cast<uint16_t>(EventCategory::PAGE_FAULT));
    STUTTO_ASSERT(snap2[0].qpc_timestamp == d2_event_qpc);
    const uint64_t expected_d2_dur = static_cast<uint64_t>(qpc_delta_to_us(d2_dur_ticks, qpc_freq));
    STUTTO_ASSERT(snap2[0].duration_us == expected_d2_dur);

    // --- Sub-case 3: Timestamp Inversion Protection (end < start -> 0) ---
    const uint64_t d3_init_ft = sync_utc + 120000ULL;
    const uint64_t d3_end_ft  = sync_utc + 90000ULL; // Inverted: initial_time > event_ts
    const uint64_t d3_end_qpc = filetime_to_qpc(d3_end_ft, sync_utc, sync_qpc, qpc_freq);
    emit_fault_event(d3_end_ft, static_cast<int64_t>(d3_init_ft));

    auto snap3 = recorder.snapshot(d3_end_qpc - 10, d3_end_qpc + 10, &drops);
    STUTTO_ASSERT(snap3.size() == 1);
    STUTTO_ASSERT(snap3[0].duration_us == 0);

    // --- Sub-case 4: Duration Cap Protection (> 10s ceiling -> saturate at cap) ---
    const uint64_t d4_init_ft = sync_utc + 100000ULL;
    const uint64_t d4_end_ft  = d4_init_ft + 105000000ULL; // 10.5 seconds in 100ns ticks
    const uint64_t d4_end_qpc = filetime_to_qpc(d4_end_ft, sync_utc, sync_qpc, qpc_freq);
    emit_fault_event(d4_end_ft, static_cast<int64_t>(d4_init_ft));

    auto snap4 = recorder.snapshot(d4_end_qpc - 10, d4_end_qpc + 10, &drops);
    STUTTO_ASSERT(snap4.size() == 1);
    STUTTO_ASSERT(snap4[0].duration_us == KERNEL_SINGLE_EVENT_CAP_US);

    // --- Sub-case 5: Domain 3 (QPC header + QPC payload, synthetic/test path) ---
    // Use fresh recorder/session instance to test QPC domain without FILETIME contamination
    {
        FlightRecorder rec_qpc(1024);
        TriggerEngine eng_qpc(trig_cfg, qpc_freq);
        EtwSessionManager mgr_qpc(rec_qpc, eng_qpc, cfg);
        mgr_qpc.set_running_for_test(true);

        const uint64_t d5_init_qpc = 500000000ULL;
        const uint64_t d5_dur_ticks = (150ULL * qpc_freq) / 1000000ULL;
        const uint64_t d5_end_qpc = d5_init_qpc + d5_dur_ticks;

        PageFaultPayload pf_qpc;
        pf_qpc.initial_time = static_cast<int64_t>(d5_init_qpc);
        EVENT_RECORD ev_qpc{};
        ev_qpc.UserContext = &mgr_qpc;
        ev_qpc.EventHeader.ProviderId = PAGE_FAULT_GUID;
        ev_qpc.EventHeader.EventDescriptor.Opcode = 32;
        ev_qpc.EventHeader.TimeStamp.QuadPart = static_cast<LONGLONG>(d5_end_qpc);
        ev_qpc.UserData = &pf_qpc;
        ev_qpc.UserDataLength = sizeof(pf_qpc);
        EtwSessionManager::on_event_record(&ev_qpc);

        auto snap_qpc = rec_qpc.snapshot(d5_end_qpc - 10, d5_end_qpc + 10, &drops);
        STUTTO_ASSERT(snap_qpc.size() == 1);
        STUTTO_ASSERT(snap_qpc[0].category == static_cast<uint16_t>(EventCategory::PAGE_FAULT));
        STUTTO_ASSERT(snap_qpc[0].qpc_timestamp == d5_end_qpc);
        const uint64_t expected_d5_dur = static_cast<uint64_t>(qpc_delta_to_us(d5_dur_ticks, qpc_freq));
        STUTTO_ASSERT(snap_qpc[0].duration_us == expected_d5_dur);

        // --- Sub-case 6: Domain 4 Fallthrough (QPC header + FILETIME payload -> fails closed to 0) ---
        const uint64_t d6_end_qpc = 600000000ULL;
        const uint64_t d6_init_ft = sync_utc + 10000ULL; // FILETIME >> QPC
        pf_qpc.initial_time = static_cast<int64_t>(d6_init_ft);
        ev_qpc.EventHeader.TimeStamp.QuadPart = static_cast<LONGLONG>(d6_end_qpc);
        EtwSessionManager::on_event_record(&ev_qpc);

        auto snap_fall = rec_qpc.snapshot(d6_end_qpc - 10, d6_end_qpc + 10, &drops);
        STUTTO_ASSERT(snap_fall.size() == 1);
        STUTTO_ASSERT(snap_fall[0].duration_us == 0); // Safely clamped to 0

        mgr_qpc.set_running_for_test(false);
    }

    // Assert internal state invariants unchanged
    STUTTO_ASSERT(mgr.unpaired_evictions() == initial_unpaired);
    STUTTO_ASSERT(mgr.insertion_failures() == initial_ins_fail);

    mgr.set_running_for_test(false);
    std::cout << "  -> Multi-domain PageFault_HardFault translations PASSED.\n";
}

static void test_hardfault_qpc_header_filetime_payload() {
    std::cout << "[TEST] Validating PageFault_HardFault Domain 4 (QPC header + FILETIME payload)...\n";

    const uint64_t qpc_freq = get_qpc_frequency();
    FlightRecorder recorder(1024);
    TriggerConfig trig_cfg;
    TriggerEngine engine(trig_cfg, qpc_freq);
    EtwSessionConfig cfg;
    cfg.enable_kernel_pagefault = true;

    EtwSessionManager mgr(recorder, engine, cfg);
    mgr.set_running_for_test(true);

    constexpr uint64_t sync_utc = 134358865120687882ULL;
    const uint64_t sync_qpc = 339191978391ULL;
    mgr.update_sync_time_for_test(sync_utc, sync_qpc);

    // Fault started 2.0 ms after sync (in FILETIME) and completed 3.5 ms after sync (in QPC):
    // expected duration = 1,500 us.
    const uint64_t init_ft = sync_utc + 20000ULL; // +2.0 ms
    const uint64_t end_delta_qpc = (35000ULL * qpc_freq) / FILETIME_TICKS_PER_SEC; // +3.5 ms
    const uint64_t end_qpc = sync_qpc + end_delta_qpc;

    #pragma pack(push, 1)
    struct HardFaultPayload {
        int64_t  initial_time;
        uint64_t read_offset;
        uint64_t virtual_address;
        uint64_t file_object;
        uint32_t t_thread_id;
        uint32_t byte_count;
    } pf{};
    #pragma pack(pop)
    pf.initial_time = static_cast<int64_t>(init_ft);
    pf.file_object = 0xFFFF918ED4ECA520ULL;
    pf.byte_count = 65536;

    EVENT_RECORD ev{};
    ev.UserContext = &mgr;
    ev.EventHeader.ProviderId = PAGE_FAULT_GUID;
    ev.EventHeader.EventDescriptor.Opcode = 32; // KERNEL_OPCODE_HARDFAULT
    ev.EventHeader.TimeStamp.QuadPart = static_cast<LONGLONG>(end_qpc);
    ev.UserData = &pf;
    ev.UserDataLength = sizeof(pf);

    EtwSessionManager::on_event_record(&ev);
    mgr.set_running_for_test(false);

    uint64_t drops = 0;
    auto snap = recorder.snapshot(end_qpc - 10, end_qpc + 10, &drops);
    STUTTO_ASSERT(snap.size() == 1);
    STUTTO_ASSERT(snap[0].category == static_cast<uint16_t>(EventCategory::PAGE_FAULT));
    STUTTO_ASSERT(snap[0].qpc_timestamp == end_qpc);
    STUTTO_ASSERT(snap[0].duration_us == 1500);

    std::cout << "  -> Domain 4 PageFault_HardFault (QPC header + FT payload -> 1500us) PASSED.\n";
}

static void test_antimalware_userdata_path_extraction() {
    std::cout << "[TEST] Verifying Defender Antimalware Stop UserData path extraction & bounds...\n";

    const uint64_t qpc_freq = get_qpc_frequency();
    FlightRecorder recorder(1024);
    TriggerConfig trig_cfg;
    TriggerEngine trig(trig_cfg, qpc_freq);
    EtwSessionConfig cfg;
    cfg.enable_antimalware = true;
    EtwSessionManager mgr(recorder, trig, cfg);
    mgr.set_running_for_test(true);

    const GUID act1 = { 0x11111111, 0x2222, 0x3333, { 0x44, 0x55, 0x66, 0x77, 0x88, 0x99, 0xAA, 0xBB } };
    const GUID act2 = { 0x22222222, 0x2222, 0x3333, { 0x44, 0x55, 0x66, 0x77, 0x88, 0x99, 0xAA, 0xCC } };
    const GUID act3 = { 0x33333333, 0x2222, 0x3333, { 0x44, 0x55, 0x66, 0x77, 0x88, 0x99, 0xAA, 0xDD } };
    const GUID act4 = { 0x44444444, 0x2222, 0x3333, { 0x44, 0x55, 0x66, 0x77, 0x88, 0x99, 0xAA, 0xEE } };

    auto emit_am = [&](const GUID& act, uint16_t id, uint8_t ver, uint8_t opcode, uint64_t qpc,
                       const void* ud, USHORT ud_len) {
        EVENT_RECORD ev{};
        ev.UserContext = &mgr;
        ev.EventHeader.ProviderId = ANTIMALWARE_ENGINE_GUID;
        ev.EventHeader.ActivityId = act;
        ev.EventHeader.Flags = EVENT_HEADER_FLAG_64_BIT_HEADER;
        ev.EventHeader.EventDescriptor.Id = id;
        ev.EventHeader.EventDescriptor.Task =
            (id == 1 || id == 2) ? 1 :
            (id == 5 || id == 6) ? 4 :
            (id == 30 || id == 31) ? 17 :
            (id == 32 || id == 33) ? 18 : 0;
        ev.EventHeader.EventDescriptor.Version = ver;
        ev.EventHeader.EventDescriptor.Opcode = opcode;
        ev.EventHeader.TimeStamp.QuadPart = static_cast<LONGLONG>(qpc);
        ev.EventHeader.ProcessId = 4444;
        ev.EventHeader.ThreadId = 5555;
        ev.UserData = const_cast<void*>(ud);
        ev.UserDataLength = ud_len;
        EtwSessionManager::on_event_record(&ev);
    };

    // Case A: Event ID 6 (StreamScanRequestTask v1) with NT device path
    {
        std::vector<uint8_t> buf(4, 0);
        const std::wstring path = L"\\Device\\HarddiskVolume3\\Games\\shader.bin";
        const auto* p = reinterpret_cast<const uint8_t*>(path.c_str());
        buf.insert(buf.end(), p, p + (path.size() + 1) * sizeof(wchar_t));
        emit_am(act1, 5, 1, 1, 1000000ULL, nullptr, 0);
        emit_am(act1, 6, 1, 2, 1050000ULL, buf.data(), static_cast<USHORT>(buf.size()));
    }

    // Case B: Event ID 2 (ScanRequestTask v2)
    {
        std::vector<uint8_t> buf;
        buf.resize(8, 0); // EngineId (8B)
        buf.push_back(1); // Id (1B)
        const char type_str[] = "File";
        buf.insert(buf.end(), type_str, type_str + sizeof(type_str));
        buf.resize(buf.size() + 12, 0); // Flags + ScanSource + ResourceCount (12B)
        const std::wstring res_type = L"File";
        const auto* rt = reinterpret_cast<const uint8_t*>(res_type.c_str());
        buf.insert(buf.end(), rt, rt + (res_type.size() + 1) * sizeof(wchar_t));
        const std::wstring res_path = L"C:\\Users\\Alice\\AppData\\Local\\cache.bin";
        const auto* rp = reinterpret_cast<const uint8_t*>(res_path.c_str());
        buf.insert(buf.end(), rp, rp + (res_path.size() + 1) * sizeof(wchar_t));

        emit_am(act2, 1, 2, 1, 2000000ULL, nullptr, 0);
        emit_am(act2, 2, 2, 2, 2050000ULL, buf.data(), static_cast<USHORT>(buf.size()));
    }

    // Case C: Event ID 31 (UfsScanFileTask v2) with >259 wchar path -> root-prefix-preserving ellipsis
    {
        std::vector<uint8_t> buf(8, 0); // EngineId (8B)
        std::wstring long_path = L"\\Device\\HarddiskVolume3\\";
        long_path.append(280, L'a');
        long_path += L"\\deep_shader.dxil";
        const auto* lp = reinterpret_cast<const uint8_t*>(long_path.c_str());
        buf.insert(buf.end(), lp, lp + (long_path.size() + 1) * sizeof(wchar_t));

        emit_am(act3, 30, 2, 1, 3000000ULL, nullptr, 0);
        emit_am(act3, 31, 2, 2, 3050000ULL, buf.data(), static_cast<USHORT>(buf.size()));
    }

    // Case D: Truncated / non-null-terminated Event ID 6 -> duration recorded, payload_u64 == 0
    {
        std::vector<uint8_t> bad_buf(4, 0);
        const wchar_t raw_no_null[] = { L'C', L':', L'\\', L'x' };
        const auto* bp = reinterpret_cast<const uint8_t*>(raw_no_null);
        bad_buf.insert(bad_buf.end(), bp, bp + sizeof(raw_no_null));

        emit_am(act4, 5, 1, 1, 4000000ULL, nullptr, 0);
        emit_am(act4, 6, 1, 2, 4050000ULL, bad_buf.data(), static_cast<USHORT>(bad_buf.size()));
    }

    mgr.set_running_for_test(false);

    uint64_t drops = 0;
    auto snap = recorder.snapshot(1000000ULL, 5000000ULL, &drops);
    STUTTO_ASSERT(snap.size() == 4);

    wchar_t out_path[260]{};
    // Case A check + exact-QPC freshness guard
    STUTTO_ASSERT(snap[0].payload.payload_u64 != 0);
    STUTTO_ASSERT(mgr.resolve(snap[0].payload.payload_u64, snap[0].qpc_timestamp, out_path));
    STUTTO_ASSERT(std::wstring_view(out_path) == L"\\Device\\HarddiskVolume3\\Games\\shader.bin");
    STUTTO_ASSERT(!mgr.resolve(snap[0].payload.payload_u64, snap[0].qpc_timestamp + 1, out_path));

    // Case B check
    STUTTO_ASSERT(snap[1].payload.payload_u64 != 0);
    STUTTO_ASSERT(mgr.resolve(snap[1].payload.payload_u64, snap[1].qpc_timestamp, out_path));
    STUTTO_ASSERT(std::wstring_view(out_path) == L"C:\\Users\\Alice\\AppData\\Local\\cache.bin");

    // Case C check (root prefix + U+2026 ellipsis + tail)
    STUTTO_ASSERT(snap[2].payload.payload_u64 != 0);
    STUTTO_ASSERT(mgr.resolve(snap[2].payload.payload_u64, snap[2].qpc_timestamp, out_path));
    std::wstring_view trunc_sv(out_path);
    STUTTO_ASSERT(trunc_sv.size() == 259);
    STUTTO_ASSERT(trunc_sv.starts_with(L"\\Device\\HarddiskVolume3\\\u2026\\"));
    STUTTO_ASSERT(trunc_sv.ends_with(L"\\deep_shader.dxil"));

    // Case D check (safe fallback)
    STUTTO_ASSERT(snap[3].duration_us > 0);
    STUTTO_ASSERT(snap[3].payload.payload_u64 == 0);

    std::cout << "  -> Defender Antimalware Stop UserData path extraction & bounds PASSED.\n";
}

static void test_set_associative_cache_lru_and_crud() {
    std::cout << "[TEST] SetAssociativeCache: CRUD, key-0 rejection, and LRU eviction...\n";
    // 4-slot, 4-way => single bucket, deterministic collision on the 5th distinct key
    stuttometer::internal::SetAssociativeCache<uint64_t, 4, 4> cache;

    uint64_t val = 0;
    STUTTO_ASSERT(!cache.insert(0, 123));
    STUTTO_ASSERT(!cache.lookup(0, val));
    STUTTO_ASSERT(!cache.find_and_erase(0, val));

    STUTTO_ASSERT(cache.insert(1, 100));
    STUTTO_ASSERT(cache.insert(2, 200));
    STUTTO_ASSERT(cache.insert(3, 300));
    STUTTO_ASSERT(cache.insert(4, 400));

    // In-place update
    STUTTO_ASSERT(cache.insert(3, 333));
    STUTTO_ASSERT(cache.lookup(3, val) && val == 333);

    // Refresh key 1 via lookup so key 2 becomes least-recently-used
    STUTTO_ASSERT(cache.lookup(1, val) && val == 100);

    // 5th key collides and must evict LRU (key 2)
    STUTTO_ASSERT(cache.insert(5, 500));
    STUTTO_ASSERT(!cache.lookup(2, val));
    STUTTO_ASSERT(cache.lookup(1, val) && val == 100);
    STUTTO_ASSERT(cache.lookup(3, val) && val == 333);
    STUTTO_ASSERT(cache.lookup(4, val) && val == 400);
    STUTTO_ASSERT(cache.lookup(5, val) && val == 500);

    // find_and_erase removes key and frees its way
    STUTTO_ASSERT(cache.find_and_erase(4, val) && val == 400);
    STUTTO_ASSERT(!cache.lookup(4, val));

    cache.clear();
    STUTTO_ASSERT(!cache.lookup(1, val));
    STUTTO_ASSERT(!cache.lookup(5, val));
    std::cout << "  -> SetAssociativeCache LRU & CRUD PASSED.\n";
}

static void test_cswitch_target_pid_short_circuit() {
    std::cout << "[TEST] EtwSessionManager: CSwitch target PID short-circuiting...\n";
    const uint64_t qpc_freq = stuttometer::get_qpc_frequency();
    stuttometer::FlightRecorder recorder(1024);
    stuttometer::TriggerConfig trig_cfg{};
    stuttometer::TriggerEngine engine(trig_cfg, qpc_freq);

    stuttometer::EtwSessionConfig cfg{};
    cfg.enable_kernel_cswitch = true;
    stuttometer::EtwSessionManager mgr(recorder, engine, cfg);
    mgr.set_running_for_test(true);

    constexpr uint32_t TARGET_PID = 4242;
    mgr.set_target_pid(TARGET_PID);

    #pragma pack(push, 1)
    struct CSwitchPayload {
        uint32_t new_tid{0};
        uint32_t old_tid{0};
        uint8_t dummy[6]{};
        uint8_t old_state{2};
    };
    #pragma pack(pop)

    auto emit_cswitch = [&](uint32_t new_pid, uint32_t new_tid, uint32_t old_tid, uint64_t qpc) {
        CSwitchPayload payload{};
        payload.new_tid = new_tid;
        payload.old_tid = old_tid;

        EVENT_RECORD ev{};
        ev.UserContext = &mgr;
        ev.EventHeader.ProviderId = THREAD_GUID;
        ev.EventHeader.EventDescriptor.Opcode = 36;
        ev.EventHeader.ProcessId = new_pid;
        ev.EventHeader.TimeStamp.QuadPart = static_cast<LONGLONG>(qpc);
        ev.UserData = &payload;
        ev.UserDataLength = sizeof(payload);
        EtwSessionManager::on_event_record(&ev);
    };

    const uint64_t t0 = 500000000ULL;

    // 1. Unrelated switch (PID 9999): must be short-circuited
    emit_cswitch(9999, 2001, 2002, t0);
    std::vector<stuttometer::EtwEventRecord> snap;
    recorder.snapshot(0, t0 + 10000, snap);
    STUTTO_ASSERT(snap.empty());

    // 2. Target thread switching IN (new_pid == TARGET_PID): must be emitted
    emit_cswitch(TARGET_PID, 3001, 2001, t0 + 1000);
    recorder.snapshot(0, t0 + 10000, snap);
    STUTTO_ASSERT(snap.size() == 1);
    STUTTO_ASSERT(snap[0].category == static_cast<uint16_t>(stuttometer::EventCategory::CSWITCH));
    STUTTO_ASSERT(snap[0].tid == 3001);

    // 3. Target thread switching OUT (old_tid == 3001 -> old_pid == TARGET_PID): must be emitted
    emit_cswitch(9999, 2001, 3001, t0 + 2000);
    recorder.snapshot(0, t0 + 10000, snap);
    STUTTO_ASSERT(snap.size() == 2);
    STUTTO_ASSERT(snap[1].payload.cswitch.prev_tid == 3001);
    STUTTO_ASSERT(snap[1].payload.cswitch.prev_pid == TARGET_PID);

    // 4. Monitor-all mode (target_pid == 0): unrelated switches are emitted again
    mgr.set_target_pid(0);
    emit_cswitch(8888, 4001, 4002, t0 + 3000);
    recorder.snapshot(0, t0 + 10000, snap);
    STUTTO_ASSERT(snap.size() == 3);
    std::cout << "  -> CSwitch target PID short-circuiting PASSED.\n";
}

static void test_kernel_process_start_layout_drift_latch() {
    std::cout << "[TEST] EtwSessionManager: Kernel-Process ProcessStart layout drift latch (C1-1)...\n";
    const uint64_t qpc_freq = get_qpc_frequency();
    FlightRecorder recorder(1024);
    TriggerConfig trig_cfg{};
    trig_cfg.target_process_name = "GameTest.exe";
    TriggerEngine engine(trig_cfg, qpc_freq);

    EtwSessionConfig cfg{};
    cfg.enable_kernel_process_events = true;
    EtwSessionManager mgr(recorder, engine, cfg);
    mgr.set_running_for_test(true);

    auto send_raw_process_start = [&](uint8_t version, std::vector<uint8_t> payload) {
        if (payload.size() >= sizeof(uint32_t)) {
            const uint32_t pid = 7777;
            std::memcpy(payload.data(), &pid, sizeof(uint32_t));
        }
        EVENT_RECORD ev{};
        ev.UserContext = &mgr;
        ev.EventHeader.ProviderId = KERNEL_PROCESS_PROVIDER_GUID;
        ev.EventHeader.EventDescriptor.Id = 1;
        ev.EventHeader.EventDescriptor.Version = version;
        ev.EventHeader.ProcessId = 7777;
        ev.EventHeader.TimeStamp.QuadPart = static_cast<LONGLONG>(get_current_qpc());
        ev.UserData = payload.data();
        ev.UserDataLength = static_cast<USHORT>(payload.size());

        g_allocation_detected = false;
        g_disallow_allocations = true;
        EtwSessionManager::on_event_record(&ev);
        g_disallow_allocations = false;
        STUTTO_ASSERT(!g_allocation_detected);
    };

    // 1. v4 with invalid SID Revision = 2
    {
        std::vector<uint8_t> p(80, 0);
        p[48] = 2; // invalid revision
        p[49] = 1;
        send_raw_process_start(4, p);
    }
    // 2. v4 with SubAuthorityCount = 16 (> 15 max)
    {
        std::vector<uint8_t> p(160, 0);
        p[48] = 1;
        p[49] = 16;
        send_raw_process_start(4, p);
    }
    // 3. v4 truncated so image offset + sizeof(wchar_t) > UserDataLength
    {
        std::vector<uint8_t> p(60, 0);
        p[48] = 1;
        p[49] = 2; // offset = 48 + 8 + 8 = 64 > 60
        send_raw_process_start(4, p);
    }
    // 4. v0 non-null-terminated ImageName
    {
        std::vector<uint8_t> p(20 + 6 * sizeof(wchar_t), 0);
        const wchar_t raw_chars[6] = {L'A', L'B', L'C', L'D', L'E', L'F'};
        std::memcpy(p.data() + 20, raw_chars, sizeof(raw_chars));
        send_raw_process_start(0, p);
    }
    // 5. v0 control char (0x07) in ImageName
    {
        std::vector<uint8_t> p(20 + 5 * sizeof(wchar_t), 0);
        const wchar_t bad_str[] = L"a\x0007bc";
        std::memcpy(p.data() + 20, bad_str, sizeof(bad_str));
        send_raw_process_start(0, p);
    }
    // 6. v0 trailing slash (empty basename)
    {
        std::vector<uint8_t> p(20 + 8 * sizeof(wchar_t), 0);
        const wchar_t dir_str[] = L"C:\\Dir\\";
        std::memcpy(p.data() + 20, dir_str, sizeof(dir_str));
        send_raw_process_start(0, p);
    }

    STUTTO_ASSERT(engine.is_target_waiting());
    STUTTO_ASSERT(engine.active_target_pid() == 0);
    STUTTO_ASSERT(mgr.dwm_pid() == 0);

    // Capture std::cerr with RAII guard around mgr.stop() -> drain_hotpath_warnings()
    struct CerrGuard {
        std::streambuf* orig;
        explicit CerrGuard(std::streambuf* next) : orig(std::cerr.rdbuf(next)) {}
        ~CerrGuard() { std::cerr.rdbuf(orig); }
    };

    std::ostringstream cerr_first;
    {
        CerrGuard guard(cerr_first.rdbuf());
        mgr.stop();
    }
    const std::string out1 = cerr_first.str();
    const std::string needle = "ImageName failed layout sanity checks";
    const size_t pos1 = out1.find(needle);
    STUTTO_ASSERT(pos1 != std::string::npos);
    STUTTO_ASSERT(out1.find(needle, pos1 + needle.size()) == std::string::npos);

    // Re-arm and inject another malformed event: one-shot latch must NOT emit a second warning
    mgr.set_running_for_test(true);
    {
        std::vector<uint8_t> p(80, 0);
        p[48] = 2;
        p[49] = 1;
        send_raw_process_start(4, p);
    }
    std::ostringstream cerr_second;
    {
        CerrGuard guard(cerr_second.rdbuf());
        mgr.stop();
    }
    STUTTO_ASSERT(cerr_second.str().find(needle) == std::string::npos);
    std::cout << "  -> ProcessStart layout drift one-shot latch (C1-1) PASSED.\n";
}

static void test_nt_thread_tid_to_pid_and_cswitch_sentinel_pid() {
    std::cout << "[TEST] EtwSessionManager: NT ThreadStart/DCStart/ThreadEnd & CSwitch 0xFFFFFFFF PID (C1-2)...\n";
    const uint64_t qpc_freq = 10000000ULL; // 10 MHz (1 ms = 10,000 ticks)
    FlightRecorder recorder(1024);
    TriggerConfig trig_cfg{};
    TriggerEngine engine(trig_cfg, qpc_freq);

    const std::string test_dir = (std::filesystem::temp_directory_path() / "stuttometer_test_c1_2_nt_thread").string();
    std::error_code ec;
    std::filesystem::remove_all(test_dir, ec);
    std::filesystem::create_directories(test_dir, ec);
    const std::filesystem::path ndjson_path = std::filesystem::path(test_dir) / "cswitch.ndjson";
    auto writer = NdjsonWriter::create_for_file(ndjson_path, 1024 * 1024, 2);
    STUTTO_ASSERT(writer != nullptr);

    EtwSessionConfig cfg{};
    cfg.enable_kernel_cswitch = true;
    EtwSessionManager mgr(recorder, engine, cfg);
    mgr.set_ndjson_writer(writer.get());
    mgr.set_target_pid(4242);
    mgr.set_running_for_test(true);

    #pragma pack(push, 1)
    struct ThreadMofPayload {
        uint32_t process_id{0};
        uint32_t thread_id{0};
    };
    struct CSwitchPayload {
        uint32_t new_tid{0};
        uint32_t old_tid{0};
        uint8_t  dummy[6]{};
        uint8_t  old_state{2};
    };
    #pragma pack(pop)

    auto emit_thread_event = [&](uint8_t opcode, uint32_t pid, uint32_t tid, uint64_t qpc) {
        ThreadMofPayload p{pid, tid};
        EVENT_RECORD ev{};
        ev.UserContext = &mgr;
        ev.EventHeader.ProviderId = THREAD_GUID;
        ev.EventHeader.EventDescriptor.Opcode = opcode;
        ev.EventHeader.ProcessId = 0xFFFFFFFFU;
        ev.EventHeader.TimeStamp.QuadPart = static_cast<LONGLONG>(qpc);
        ev.UserData = &p;
        ev.UserDataLength = sizeof(p);
        EtwSessionManager::on_event_record(&ev);
    };

    auto emit_cswitch_sentinel = [&](uint32_t new_tid, uint32_t old_tid, uint64_t qpc) {
        CSwitchPayload p{};
        p.new_tid = new_tid;
        p.old_tid = old_tid;
        EVENT_RECORD ev{};
        ev.UserContext = &mgr;
        ev.EventHeader.ProviderId = THREAD_GUID;
        ev.EventHeader.EventDescriptor.Opcode = 36;
        ev.EventHeader.ProcessId = 0xFFFFFFFFU; // NT Kernel Logger sentinel
        ev.EventHeader.TimeStamp.QuadPart = static_cast<LONGLONG>(qpc);
        ev.UserData = &p;
        ev.UserDataLength = sizeof(p);
        EtwSessionManager::on_event_record(&ev);
    };

    const uint64_t t0 = 500000000ULL;

    // 1. Thread DCStart (opcode 3) for target PID 4242 TID 3001, and Thread Start (opcode 1) for PID 9999 TID 2001
    emit_thread_event(3, 4242, 3001, t0);
    emit_thread_event(1, 9999, 2001, t0 + 100);

    std::vector<EtwEventRecord> snap;
    recorder.snapshot(0, t0 + 100000, snap);
    STUTTO_ASSERT(snap.empty()); // Must skip emit_event

    // 2. Unrelated CSwitch with sentinel PID 0xFFFFFFFF: short-circuited
    emit_cswitch_sentinel(2001, 2002, t0 + 1000);
    recorder.snapshot(0, t0 + 100000, snap);
    STUTTO_ASSERT(snap.empty());

    // 3. Target TID 3001 switching IN (from TID 2001, PID 9999)
    emit_cswitch_sentinel(3001, 2001, t0 + 2000);
    recorder.snapshot(0, t0 + 100000, snap);
    STUTTO_ASSERT(snap.size() == 1);
    STUTTO_ASSERT(snap[0].pid == 4242);
    STUTTO_ASSERT(snap[0].tid == 3001);
    STUTTO_ASSERT(snap[0].payload.cswitch.prev_pid == 9999);
    STUTTO_ASSERT(snap[0].payload.cswitch.prev_tid == 2001);

    // 4. Target TID 3001 switching OUT to TID 2001 (PID 9999)
    emit_cswitch_sentinel(2001, 3001, t0 + 5000);
    recorder.snapshot(0, t0 + 100000, snap);
    STUTTO_ASSERT(snap.size() == 2);
    STUTTO_ASSERT(snap[1].pid == 9999);
    STUTTO_ASSERT(snap[1].tid == 2001);
    STUTTO_ASSERT(snap[1].payload.cswitch.prev_pid == 4242);
    STUTTO_ASSERT(snap[1].payload.cswitch.prev_tid == 3001);

    // 5. Target TID 3001 switching back IN 2.0 ms later (20,000 ticks @ 10 MHz) -> duration_us == 2000
    emit_cswitch_sentinel(3001, 2001, t0 + 25000);
    recorder.snapshot(0, t0 + 100000, snap);
    STUTTO_ASSERT(snap.size() == 3);
    STUTTO_ASSERT(snap[2].pid == 4242);
    STUTTO_ASSERT(snap[2].tid == 3001);
    STUTTO_ASSERT(snap[2].duration_us == 2000);

    // 6. Switch TID 3001 OUT again (records in_flight_threads_), then emit ThreadEnd (opcode 2)
    emit_cswitch_sentinel(2001, 3001, t0 + 30000);
    emit_thread_event(2, 4242, 3001, t0 + 31000);

    // After ThreadEnd, switching IN TID 3001 with 0xFFFFFFFF must be short-circuited (erased from tid_to_pid_)
    emit_cswitch_sentinel(3001, 2001, t0 + 35000);
    recorder.snapshot(0, t0 + 100000, snap);
    STUTTO_ASSERT(snap.size() == 4);

    // Re-register TID 3001 under PID 4242 and switch IN: must NOT carry stale duration from pre-ThreadEnd switch-out
    emit_thread_event(1, 4242, 3001, t0 + 36000);
    emit_cswitch_sentinel(3001, 2001, t0 + 50000);
    recorder.snapshot(0, t0 + 100000, snap);
    STUTTO_ASSERT(snap.size() == 5);
    STUTTO_ASSERT(snap[4].pid == 4242);
    STUTTO_ASSERT(snap[4].duration_us == 0);

    mgr.set_running_for_test(false);
    mgr.set_ndjson_writer(nullptr);
    writer->stop();

    // Verify ThreadStart/DCStart/ThreadEnd skipped emit_ndjson_only (only 5 CSwitch event lines in NDJSON)
    std::ifstream ifs(ndjson_path);
    std::string line;
    int event_lines = 0;
    while (std::getline(ifs, line)) {
        if (line.find("\"type\":\"meta\"") == std::string::npos && !line.empty()) {
            ++event_lines;
        }
    }
    STUTTO_ASSERT(event_lines == 5);
    std::filesystem::remove_all(test_dir, ec);
    std::cout << "  -> NT Thread TID->PID & CSwitch 0xFFFFFFFF sentinel (C1-2) PASSED.\n";
}

static void test_ndjson_writer_meta_source_detached_on_destroy_and_rebind() {
    std::cout << "[TEST] EtwSessionManager: NdjsonWriter meta_source detached on destroy & rebind (C1-6)...\n";
    static_assert(!noexcept(std::declval<EtwSessionManager&>().set_ndjson_writer(nullptr)),
                  "set_ndjson_writer must not be noexcept");

    const std::string test_dir = (std::filesystem::temp_directory_path() / "stuttometer_test_c1_6_meta_detach").string();
    std::error_code ec;
    std::filesystem::remove_all(test_dir, ec);
    std::filesystem::create_directories(test_dir, ec);

    auto count_meta_lines_in_dir = [&](const std::filesystem::path& base) {
        int meta_count = 0;
        for (const auto& p : {base, std::filesystem::path(base.wstring() + L".1")}) {
            if (!std::filesystem::exists(p)) continue;
            std::ifstream ifs(p);
            std::string line;
            while (std::getline(ifs, line)) {
                if (line.find("\"type\":\"meta\"") != std::string::npos) {
                    ++meta_count;
                }
            }
        }
        return meta_count;
    };

    const uint64_t qpc_freq = 10000000ULL;

    // Subcase A: Destructor detaches meta_source_ before writer resumes & rotates
    {
        const auto p1 = std::filesystem::path(test_dir) / "subcase_a.ndjson";
        auto writer1 = NdjsonWriter::create_for_file(p1, 512, 2);
        STUTTO_ASSERT(writer1 != nullptr);
        writer1->pause_worker_for_test();

        {
            FlightRecorder recorder(256);
            TriggerConfig trig_cfg{};
            TriggerEngine engine(trig_cfg, qpc_freq);
            EtwSessionConfig cfg{};
            EtwSessionManager mgr(recorder, engine, cfg);
            mgr.set_ndjson_writer(writer1.get());
            // Exit scope without calling mgr.set_ndjson_writer(nullptr)
        }

        writer1->notify_resync();
        EtwEventRecord dummy{};
        dummy.category = static_cast<uint16_t>(EventCategory::DXGI);
        for (int i = 0; i < 30; ++i) {
            dummy.qpc_timestamp = 1000000ULL + static_cast<uint64_t>(i) * 1000ULL;
            writer1->push(dummy);
        }
        writer1->resume_worker_for_test();
        writer1->stop();

        STUTTO_ASSERT(writer1->io_errors() == 0);
        STUTTO_ASSERT(count_meta_lines_in_dir(p1) == 0);
    }

    // Subcase B: Rebinding writer1 -> writer2 detaches writer1, and destructor detaches writer2
    {
        const auto p1 = std::filesystem::path(test_dir) / "subcase_b1.ndjson";
        const auto p2 = std::filesystem::path(test_dir) / "subcase_b2.ndjson";
        auto writer1 = NdjsonWriter::create_for_file(p1, 512, 2);
        auto writer2 = NdjsonWriter::create_for_file(p2, 512, 2);
        STUTTO_ASSERT(writer1 != nullptr && writer2 != nullptr);
        writer1->pause_worker_for_test();
        writer2->pause_worker_for_test();

        {
            FlightRecorder recorder(256);
            TriggerConfig trig_cfg{};
            TriggerEngine engine(trig_cfg, qpc_freq);
            EtwSessionConfig cfg{};
            EtwSessionManager mgr(recorder, engine, cfg);
            mgr.set_ndjson_writer(writer1.get());
            mgr.set_ndjson_writer(writer2.get());
        }

        EtwEventRecord dummy{};
        dummy.category = static_cast<uint16_t>(EventCategory::DXGI);
        for (auto* w : {writer1.get(), writer2.get()}) {
            w->notify_resync();
            for (int i = 0; i < 30; ++i) {
                dummy.qpc_timestamp = 2000000ULL + static_cast<uint64_t>(i) * 1000ULL;
                w->push(dummy);
            }
            w->resume_worker_for_test();
            w->stop();
            STUTTO_ASSERT(w->io_errors() == 0);
        }
        STUTTO_ASSERT(count_meta_lines_in_dir(p1) == 0);
        STUTTO_ASSERT(count_meta_lines_in_dir(p2) == 0);
    }

    std::filesystem::remove_all(test_dir, ec);
    std::cout << "  -> NdjsonWriter meta_source detach on destroy & rebind (C1-6) PASSED.\n";
}

static void test_dxgi_present_32bit_wow64_payload_parsing() {
    std::cout << "[TEST] EtwSessionManager: 32-bit WOW64 DXGI Present payload parsing (C1-7)...\n";
    const uint64_t qpc_freq = 10000000ULL; // 10 MHz
    FlightRecorder recorder(1024);
    TriggerConfig trig_cfg{};
    trig_cfg.target_pid = 5555;
    TriggerEngine engine(trig_cfg, qpc_freq);

    const std::string test_dir = (std::filesystem::temp_directory_path() / "stuttometer_test_c1_7_wow64").string();
    std::error_code ec;
    std::filesystem::remove_all(test_dir, ec);
    std::filesystem::create_directories(test_dir, ec);
    const std::filesystem::path ndjson_path = std::filesystem::path(test_dir) / "wow64.ndjson";
    auto writer = NdjsonWriter::create_for_file(ndjson_path, 1024 * 1024, 2);
    STUTTO_ASSERT(writer != nullptr);

    EtwSessionConfig cfg{};
    cfg.enable_dxgi = true;
    EtwSessionManager mgr(recorder, engine, cfg);
    mgr.set_ndjson_writer(writer.get());
    mgr.set_running_for_test(true);

    #pragma pack(push, 1)
    struct DxgiStart32 {
        uint32_t swapchain;
        uint32_t flags;
        uint32_t sync_interval;
    };
    struct DxgiStart32Short {
        uint32_t swapchain;
        uint32_t flags;
    };
    struct DxgiStart64 {
        uint64_t swapchain;
        uint32_t flags;
        uint32_t sync_interval;
    };
    #pragma pack(pop)

    auto emit_dxgi = [&](USHORT id, USHORT hdr_flags, uint32_t tid, uint64_t qpc, const void* data, USHORT len) {
        EVENT_RECORD ev{};
        ev.UserContext = &mgr;
        ev.EventHeader.ProviderId = DXGI_PROVIDER_GUID;
        ev.EventHeader.EventDescriptor.Id = id;
        ev.EventHeader.Flags = hdr_flags;
        ev.EventHeader.ProcessId = 5555;
        ev.EventHeader.ThreadId = tid;
        ev.EventHeader.TimeStamp.QuadPart = static_cast<LONGLONG>(qpc);
        ev.UserData = const_cast<void*>(data);
        ev.UserDataLength = len;
        EtwSessionManager::on_event_record(&ev);
    };

    const uint64_t t0 = 100000000ULL;
    const uint64_t frame_ticks = 166700ULL; // 16.67 ms

    // Subcase A: Valid 12-byte 32-bit WOW64 payload on 42/43 (2 frames) and MPO 55/56
    const DxgiStart32 p32{0x12345678U, 0x200U, 1U};
    emit_dxgi(42, EVENT_HEADER_FLAG_32_BIT_HEADER, 101, t0, &p32, sizeof(p32));
    emit_dxgi(43, EVENT_HEADER_FLAG_32_BIT_HEADER, 101, t0 + 5000, nullptr, 0);
    emit_dxgi(42, EVENT_HEADER_FLAG_32_BIT_HEADER, 101, t0 + frame_ticks, &p32, sizeof(p32));
    emit_dxgi(43, EVENT_HEADER_FLAG_32_BIT_HEADER, 101, t0 + frame_ticks + 5000, nullptr, 0);

    const DxgiStart32 p32_mpo{0x22334455U, 0x400U, 2U};
    emit_dxgi(55, EVENT_HEADER_FLAG_32_BIT_HEADER, 102, t0 + 2 * frame_ticks, &p32_mpo, sizeof(p32_mpo));
    emit_dxgi(56, EVENT_HEADER_FLAG_32_BIT_HEADER, 102, t0 + 2 * frame_ticks + 3000, nullptr, 0);

    // Subcase B: Short 8-byte 32-bit payload (< 12) -> sentinel 0xFFFFFFFFU
    const DxgiStart32Short p32_short{0x33445566U, 0x100U};
    emit_dxgi(42, EVENT_HEADER_FLAG_32_BIT_HEADER, 103, t0 + 3 * frame_ticks, &p32_short, sizeof(p32_short));
    emit_dxgi(43, EVENT_HEADER_FLAG_32_BIT_HEADER, 103, t0 + 3 * frame_ticks + 4000, nullptr, 0);

    // Subcase C: 64-bit (Flags == 0) 16-byte payload
    const DxgiStart64 p64{0x00007FF7AABBCCDDULL, 0x800U, 0U};
    emit_dxgi(42, 0, 104, t0 + 4 * frame_ticks, &p64, sizeof(p64));
    emit_dxgi(43, 0, 104, t0 + 4 * frame_ticks + 4000, nullptr, 0);

    mgr.set_running_for_test(false);
    mgr.set_ndjson_writer(nullptr);
    writer->stop();

    std::vector<EtwEventRecord> snap;
    recorder.snapshot(t0, t0 + 5 * frame_ticks, snap);
    STUTTO_ASSERT(snap.size() == 5);

    // Frame 1 & 2 (32-bit 42/43)
    STUTTO_ASSERT(snap[0].payload.dxgi_present.present_flags == 0x200U);
    STUTTO_ASSERT(snap[0].payload.dxgi_present.sync_interval == 1U);
    STUTTO_ASSERT(snap[1].payload.dxgi_present.present_flags == 0x200U);
    STUTTO_ASSERT(snap[1].payload.dxgi_present.sync_interval == 1U);
    STUTTO_ASSERT(snap[1].duration_us >= 16668 && snap[1].duration_us <= 16672);

    // MPO 55/56 (32-bit)
    STUTTO_ASSERT(snap[2].payload.dxgi_present.present_flags == 0x400U);
    STUTTO_ASSERT(snap[2].payload.dxgi_present.sync_interval == 2U);

    // Short 8-byte 32-bit payload -> sentinel
    STUTTO_ASSERT(snap[3].payload.dxgi_present.present_flags == 0xFFFFFFFFU);
    STUTTO_ASSERT(snap[3].payload.dxgi_present.sync_interval == 0xFFFFFFFFU);

    // 64-bit payload
    STUTTO_ASSERT(snap[4].payload.dxgi_present.present_flags == 0x800U);
    STUTTO_ASSERT(snap[4].payload.dxgi_present.sync_interval == 0U);

    // Verify NDJSON Present Start (42) recorded exact 32-bit widened swapchain pointer (0x12345678 = 305419896)
    std::ifstream ifs(ndjson_path);
    std::string content((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
    STUTTO_ASSERT(content.find("\"aux\":305419896") != std::string::npos);

    std::filesystem::remove_all(test_dir, ec);
    std::cout << "  -> 32-bit WOW64 DXGI Present payload parsing (C1-7) PASSED.\n";
}

static void test_start_initializes_sync_time_and_notifies_ndjson_resync() {
    std::cout << "[TEST] EtwSessionManager: start() initializes sync_time & notifies NDJSON resync (C1-8)...\n";
    const uint64_t qpc_freq = get_qpc_frequency();
    FlightRecorder recorder(256);
    TriggerConfig trig_cfg{};
    TriggerEngine engine(trig_cfg, qpc_freq);

    const std::string test_dir = (std::filesystem::temp_directory_path() / "stuttometer_test_c1_8_sync_resync").string();
    std::error_code ec;
    std::filesystem::remove_all(test_dir, ec);
    std::filesystem::create_directories(test_dir, ec);
    const std::filesystem::path ndjson_path = std::filesystem::path(test_dir) / "sync.ndjson";
    auto writer = NdjsonWriter::create_for_file(ndjson_path, 1024 * 1024, 2);
    STUTTO_ASSERT(writer != nullptr);

    // All providers disabled -> start() initializes sync_time + calls notify_resync(), then returns FAILED without StartTraceW
    EtwSessionConfig cfg{};
    cfg.enable_dxgi = false;
    cfg.enable_audio = false;
    cfg.enable_kernel_dpc = false;
    cfg.enable_kernel_disk = false;
    cfg.enable_kernel_cswitch = false;
    cfg.enable_kernel_profile = false;
    cfg.enable_dxgkrnl = false;
    cfg.enable_dwm_core = false;
    cfg.enable_kernel_pagefault = false;
    cfg.enable_processor_power = false;
    cfg.enable_antimalware = false;
    cfg.enable_d3d12 = false;
    cfg.enable_kernel_memory = false;
    cfg.enable_kernel_process_events = false;

    EtwSessionManager mgr(recorder, engine, cfg);
    mgr.set_ndjson_writer(writer.get());

    uint64_t utc0 = 1, qpc0 = 1;
    mgr.read_sync_time(utc0, qpc0);
    STUTTO_ASSERT(utc0 == 0 && qpc0 == 0);

    STUTTO_ASSERT(mgr.start() == SessionStartResult::FAILED);

    uint64_t utc1 = 0, qpc1 = 0;
    mgr.read_sync_time(utc1, qpc1);
    STUTTO_ASSERT(utc1 > MIN_VALID_FILETIME);
    STUTTO_ASSERT(qpc1 > 0);

    EtwEventRecord dummy{};
    dummy.qpc_timestamp = qpc1;
    writer->push(dummy);
    writer->stop();
    mgr.set_ndjson_writer(nullptr);

    // Assert the last meta line in NDJSON has non-zero sync_utc and sync_qpc matching start()
    std::ifstream ifs(ndjson_path);
    std::string line, last_meta;
    while (std::getline(ifs, line)) {
        if (line.find("\"type\":\"meta\"") != std::string::npos) {
            last_meta = line;
        }
    }
    STUTTO_ASSERT(!last_meta.empty());
    STUTTO_ASSERT(last_meta.find("\"sync_utc\":" + std::to_string(utc1)) != std::string::npos);
    STUTTO_ASSERT(last_meta.find("\"sync_qpc\":" + std::to_string(qpc1)) != std::string::npos);

    std::filesystem::remove_all(test_dir, ec);
    std::cout << "  -> start() sync_time init & NDJSON resync notification (C1-8) PASSED.\n";
}

static void test_hardfault_negative_initial_time_and_filetime_to_qpc_overflow_guards() {
    std::cout << "[TEST] EtwSessionManager: HardFault negative InitialTime & filetime_to_qpc overflow guards (C1-12)...\n";
    const uint64_t qpc_freq = get_qpc_frequency();
    FlightRecorder recorder(1024);
    TriggerConfig trig_cfg{};
    TriggerEngine engine(trig_cfg, qpc_freq);
    EtwSessionConfig cfg{};
    cfg.enable_kernel_pagefault = true;
    EtwSessionManager mgr(recorder, engine, cfg);
    mgr.set_running_for_test(true);

    constexpr uint64_t sync_utc = 134358865120687882ULL;
    const uint64_t sync_qpc = 339191978391ULL;
    mgr.update_sync_time_for_test(sync_utc, sync_qpc);

    #pragma pack(push, 1)
    struct HardFaultPayload {
        int64_t  initial_time;
        uint64_t read_offset;
        uint64_t virtual_address;
        uint64_t file_object;
        uint32_t t_thread_id;
        uint32_t byte_count;
    };
    #pragma pack(pop)

    const int64_t bad_times[3] = {-1, (std::numeric_limits<int64_t>::min)(), 0};
    for (int i = 0; i < 3; ++i) {
        HardFaultPayload pf{};
        pf.initial_time = bad_times[i];
        pf.file_object = 0xFFFF918ED4ECA520ULL;
        pf.byte_count = 4096;

        EVENT_RECORD ev{};
        ev.UserContext = &mgr;
        ev.EventHeader.ProviderId = PAGE_FAULT_GUID;
        ev.EventHeader.EventDescriptor.Opcode = 32;
        ev.EventHeader.TimeStamp.QuadPart = static_cast<LONGLONG>(sync_qpc + 1000ULL + static_cast<uint64_t>(i) * 100ULL);
        ev.UserData = &pf;
        ev.UserDataLength = sizeof(pf);
        EtwSessionManager::on_event_record(&ev);
    }
    mgr.set_running_for_test(false);

    std::vector<EtwEventRecord> snap;
    recorder.snapshot(sync_qpc, sync_qpc + 5000ULL, snap);
    STUTTO_ASSERT(snap.size() == 3);
    for (const auto& rec : snap) {
        STUTTO_ASSERT(rec.category == static_cast<uint16_t>(EventCategory::PAGE_FAULT));
        STUTTO_ASSERT(rec.duration_us == 0);
    }

    // Part B: Direct filetime_to_qpc() boundary & overflow/underflow checks
    STUTTO_ASSERT(filetime_to_qpc(sync_utc, sync_utc, sync_qpc, 0) == 0);
    STUTTO_ASSERT(filetime_to_qpc(sync_utc, 0, sync_qpc, 10000000ULL) == 0);
    STUTTO_ASSERT(filetime_to_qpc(sync_utc, sync_utc, 0, 10000000ULL) == 0);

    // q > UINT64_MAX / qpc_freq overflow
    STUTTO_ASSERT(filetime_to_qpc(UINT64_MAX, 1ULL, 1000ULL, 10000000000ULL) == 0);

    // Forward sync_qpc + delta_qpc overflow
    STUTTO_ASSERT(filetime_to_qpc(sync_utc + 10000000ULL, sync_utc, UINT64_MAX - 10ULL, 10000000ULL) == 0);

    // Backward sync_qpc - delta_qpc underflow
    STUTTO_ASSERT(filetime_to_qpc(sync_utc - 10000000ULL, sync_utc, 100ULL, 10000000ULL) == 0);

    // Large synthetic qpc_freq (10 THz) where naive r * qpc_freq would overflow uint64_t (5e6 * 1e13 > 2^64)
    constexpr uint64_t TEN_THZ = 10000000000000ULL;
    const uint64_t expected_large = sync_qpc + 5000000000000ULL; // +0.5 s at 10 THz
    STUTTO_ASSERT(filetime_to_qpc(sync_utc + 5000000ULL, sync_utc, sync_qpc, TEN_THZ) == expected_large);

    std::cout << "  -> HardFault negative InitialTime & filetime_to_qpc overflow guards (C1-12) PASSED.\n";
}

static void test_trigger_engine_stale_writer_cooldown_and_zero_post_window() {
    std::cout << "[TEST] Validating TriggerEngine stale writer COOLDOWN & zero-post-window FROZEN guards (C2-2)...\n";

    const uint64_t qpc_freq = get_qpc_frequency();
    TriggerConfig trig_cfg{};
    trig_cfg.window_post_ms = 0.0;
    trig_cfg.cooldown_ms = 1000.0;
    trig_cfg.min_report_severity = ReportSeverity::ALL;

    TriggerEngine engine(trig_cfg, qpc_freq);
    const uint64_t t_base = get_current_qpc();

    // Subtest 1: Watchdog -> COOLDOWN with unchanged claim_generation_ (only state_ == CLAIMED rejects stale writer)
    {
        engine.reset_test_seams();
        const uint64_t gen1 = engine.current_claim_generation_for_test() + 1;
        engine.set_pause_only_generation_for_test(gen1);
        engine.set_pause_after_claim_for_test(true);

        std::atomic<bool> a_ok{true};
        std::thread thread_a([&]() {
            a_ok.store(engine.on_audio_glitch(1111, 100, 3, t_base, 0), std::memory_order_release);
        });

        while (!engine.claim_phase_entered_for_test()) {
            cpu_pause();
        }

        TriggerInfo tmp{};
        uint64_t fq = 0, tq = 0;
        STUTTO_ASSERT(!engine.poll_state(t_base + 6 * qpc_freq, tmp, fq, tq));
        STUTTO_ASSERT(engine.current_state() == TriggerState::COOLDOWN);
        STUTTO_ASSERT(engine.current_claim_generation_for_test() == gen1);

        // Unpause Thread A while still in COOLDOWN (claim_generation_ == gen1!)
        engine.set_pause_after_claim_for_test(false);
        thread_a.join();
        STUTTO_ASSERT(!a_ok.load(std::memory_order_acquire));
        STUTTO_ASSERT(engine.current_state() == TriggerState::COOLDOWN);
        STUTTO_ASSERT(engine.suppressed_trigger_count() == 1);

        // Expire cooldown -> ARMED
        STUTTO_ASSERT(!engine.poll_state(t_base + 8 * qpc_freq, tmp, fq, tq));
        STUTTO_ASSERT(engine.current_state() == TriggerState::ARMED);
    }

    // Subtest 2: Zero post-window non-probe-eligible trigger (AUDIO_GLITCH) -> FROZEN, stale writer must not clobber
    {
        engine.reset_test_seams();
        const uint64_t gen2 = engine.current_claim_generation_for_test() + 1;
        engine.set_pause_only_generation_for_test(gen2);
        engine.set_pause_after_claim_for_test(true);

        std::atomic<bool> a_ok{true};
        std::thread thread_a([&]() {
            a_ok.store(engine.on_audio_glitch(1111, 100, 3, t_base + 9 * qpc_freq, 0), std::memory_order_release);
        });

        while (!engine.claim_phase_entered_for_test()) {
            cpu_pause();
        }

        TriggerInfo tmp{};
        uint64_t fq = 0, tq = 0;
        // Watchdog -> COOLDOWN, then cooldown -> ARMED
        STUTTO_ASSERT(!engine.poll_state(t_base + 15 * qpc_freq, tmp, fq, tq));
        STUTTO_ASSERT(engine.current_state() == TriggerState::COOLDOWN);
        STUTTO_ASSERT(!engine.poll_state(t_base + 17 * qpc_freq, tmp, fq, tq));
        STUTTO_ASSERT(engine.current_state() == TriggerState::ARMED);

        // Thread B triggers AUDIO_GLITCH with window_post_ms == 0.0 -> transitions directly to FROZEN
        STUTTO_ASSERT(engine.on_audio_glitch(2222, 200, 7, t_base + 18 * qpc_freq, 1));
        STUTTO_ASSERT(engine.current_state() == TriggerState::FROZEN);

        // Unpause stale Thread A: must return false and leave Thread B's FROZEN payload intact
        engine.set_pause_after_claim_for_test(false);
        thread_a.join();
        STUTTO_ASSERT(!a_ok.load(std::memory_order_acquire));
        STUTTO_ASSERT(engine.current_state() == TriggerState::FROZEN);

        TriggerInfo out{};
        const uint64_t poll_now = get_current_qpc();
        STUTTO_ASSERT(engine.poll_state(poll_now, out, fq, tq));
        STUTTO_ASSERT(out.source == TriggerSource::AUDIO_GLITCH);
        STUTTO_ASSERT(out.audio_origin_pid == 2222);
        STUTTO_ASSERT(out.glitch_count == 7);
        STUTTO_ASSERT(out.cpu_index == 1);
        engine.on_report_completed(poll_now);
    }

    std::cout << "  -> TriggerEngine stale writer COOLDOWN & zero-post-window FROZEN guards (C2-2) PASSED.\n";
}

static void test_trigger_engine_target_transition_mixed_writer_stress() {
    std::cout << "[TEST] Validating TriggerEngine target_transition_lock_ mixed-writer stress (C2-9)...\n";

    const uint64_t qpc_freq = get_qpc_frequency();
    TriggerConfig cfg{};
    cfg.target_process_name = "Game.exe";
    TriggerEngine engine(cfg, qpc_freq);

    // 1. Deterministic recent_detached_pids_ ring semantics across update_target_pid() (H-4)
    STUTTO_ASSERT(engine.is_target_waiting());
    STUTTO_ASSERT(engine.try_attach_pid(100));
    STUTTO_ASSERT(engine.active_target_pid() == 100);
    STUTTO_ASSERT(engine.try_detach_pid(100));
    STUTTO_ASSERT(engine.try_detach_pid(100)); // idempotent while 100 is in recent_detached_pids_
    STUTTO_ASSERT(!engine.try_detach_pid(5678)); // never-attached PID returns false
    engine.update_target_pid(200, false);      // switches to 200; 100 stays in recent_detached_pids_
    STUTTO_ASSERT(engine.try_detach_pid(100)); // Interleaving 2: Stop(100)->Start(200) succeeds for 100
    engine.update_target_pid(0, true);         // returns to waiting; 200 added, 100 still retained
    STUTTO_ASSERT(engine.try_detach_pid(100));
    STUTTO_ASSERT(engine.try_detach_pid(200));
    engine.update_target_pid(0, false);        // clears recent_detached_pids_ (Monitor-All)
    engine.update_target_pid(0, true);         // returns to waiting with empty ring
    STUTTO_ASSERT(!engine.try_detach_pid(100));
    STUTTO_ASSERT(!engine.try_detach_pid(200));

    // 2. Bounded mixed-writer stress (6 writers + 2 lock-free readers)
    std::atomic<bool> stop_readers{false};
    std::vector<std::thread> writers;
    std::vector<std::thread> readers;

    for (int w = 0; w < 6; ++w) {
        writers.emplace_back([&, w]() {
            const uint32_t pid = 1000U + static_cast<uint32_t>(w);
            for (int i = 0; i < 2000; ++i) {
                switch ((i + w) % 4) {
                    case 0: (void)engine.try_attach_pid(pid); break;
                    case 1: (void)engine.try_detach_pid(pid); break;
                    case 2: engine.update_target_pid(pid, false); break;
                    case 3: engine.update_target_pid(0, true); break;
                }
            }
        });
    }

    for (int r = 0; r < 2; ++r) {
        readers.emplace_back([&]() {
            uint64_t qpc = get_current_qpc();
            while (!stop_readers.load(std::memory_order_acquire)) {
                (void)engine.active_target_pid();
                (void)engine.is_target_waiting();
                (void)engine.on_dxgi_present(1001, 1, 8.0, qpc += 1000, 0x5555ULL, 0);
            }
        });
    }

    for (auto& t : writers) t.join();
    stop_readers.store(true, std::memory_order_release);
    for (auto& t : readers) t.join();

    // Post-join final state invariant
    if (engine.is_target_waiting()) {
        STUTTO_ASSERT(engine.active_target_pid() == 0);
    }

    std::cout << "  -> TriggerEngine target_transition_lock_ mixed-writer stress (C2-9) PASSED.\n";
}

static void test_build_provider_context_respects_provider_status() {
    std::cout << "[TEST] Validating build_provider_context combines session active state & ProviderStatus (C1-10)...\n";

    EtwSessionConfig etw_cfg{};
    etw_cfg.enable_dxgi = true;
    etw_cfg.enable_audio = true;
    etw_cfg.enable_dxgkrnl = true;
    etw_cfg.enable_dwm_core = true;
    etw_cfg.enable_processor_power = true;
    etw_cfg.enable_antimalware = true;
    etw_cfg.enable_d3d12 = true;
    etw_cfg.enable_kernel_memory = true;
    etw_cfg.enable_kernel_dpc = true;
    etw_cfg.enable_kernel_disk = true;
    etw_cfg.enable_kernel_cswitch = true;
    etw_cfg.enable_kernel_pagefault = true;

    // 1. Partial provider failure with both sessions active
    ProviderStatus partial{};
    partial.dxgi_enabled = true;
    partial.audio_enabled = true;
    partial.dxgkrnl_enabled = false;
    partial.dwm_core_enabled = true;
    partial.processor_power_enabled = false;
    partial.antimalware_enabled = true;
    partial.d3d12_enabled = false;
    partial.kernel_memory_enabled = false;
    partial.kernel_dpc_enabled = true;
    partial.kernel_disk_enabled = false;
    partial.kernel_cswitch_enabled = false;
    partial.kernel_pagefault_enabled = true;

    const ProviderContext p = session_helpers::build_provider_context(true, true, partial, etw_cfg, 7, 2);
    STUTTO_ASSERT(p.user_dxgi_active == true);
    STUTTO_ASSERT(p.user_audio_active == true);
    STUTTO_ASSERT(p.user_dxgkrnl_active == false);
    STUTTO_ASSERT(p.user_vram_paging_active == false);
    STUTTO_ASSERT(p.user_dwm_active == true);
    STUTTO_ASSERT(p.user_processor_power_active == false);
    STUTTO_ASSERT(p.user_antimalware_active == true);
    STUTTO_ASSERT(p.user_d3d12_active == false);
    STUTTO_ASSERT(p.kernel_memory_active == false); // user-session provider
    STUTTO_ASSERT(p.kernel_dpc_active == true);
    STUTTO_ASSERT(p.kernel_disk_active == false);
    STUTTO_ASSERT(p.kernel_cswitch_active == false);
    STUTTO_ASSERT(p.kernel_pagefault_active == true);
    STUTTO_ASSERT(p.etw_events_lost == 7);
    STUTTO_ASSERT(p.etw_buffers_lost == 2);

    // 2. Inactive user session disables all user-session providers (including kernel_memory_active) even if status=true
    ProviderStatus all_on{};
    all_on.dxgi_enabled = all_on.audio_enabled = all_on.dxgkrnl_enabled = all_on.dwm_core_enabled = true;
    all_on.processor_power_enabled = all_on.antimalware_enabled = all_on.d3d12_enabled = all_on.kernel_memory_enabled = true;
    all_on.kernel_dpc_enabled = all_on.kernel_disk_enabled = all_on.kernel_cswitch_enabled = all_on.kernel_pagefault_enabled = true;

    const ProviderContext p_no_user = session_helpers::build_provider_context(false, true, all_on, etw_cfg);
    STUTTO_ASSERT(p_no_user.user_dxgi_active == false);
    STUTTO_ASSERT(p_no_user.kernel_memory_active == false);
    STUTTO_ASSERT(p_no_user.kernel_dpc_active == true);

    // 3. Unstarted EtwSessionManager via original 2-arg overload yields all-false
    FlightRecorder recorder(256);
    TriggerConfig trig_cfg{};
    TriggerEngine engine(trig_cfg, get_qpc_frequency());
    EtwSessionManager mgr(recorder, engine, etw_cfg);
    const ProviderContext p_unstarted = session_helpers::build_provider_context(mgr, etw_cfg);
    STUTTO_ASSERT(!p_unstarted.user_dxgi_active && !p_unstarted.kernel_dpc_active && !p_unstarted.kernel_memory_active);

    std::cout << "  -> build_provider_context ProviderStatus gating (C1-10) PASSED.\n";
}

static void test_dxgi_nested_and_interleaved_mpo_pairing() {
    std::cout << "[TEST] Validating same-thread nested & interleaved DXGI (42/43) + MPO (55/56) pairing...\n";
    const uint64_t qpc_freq = get_qpc_frequency();
    FlightRecorder recorder(1024, qpc_freq);
    TriggerConfig trig_cfg{};
    trig_cfg.target_pid = 1234;
    TriggerEngine engine(trig_cfg, qpc_freq);
    EtwSessionManager mgr(recorder, engine);
    mgr.set_running_for_test(true);

    struct DxgiStart64 {
        uint64_t swapchain;
        uint32_t flags;
        uint32_t sync_interval;
    };
    DxgiStart64 start_payload{ 0xCAFE0001ULL, 0U, 1U };
    int32_t stop_ok = 0;

    auto send_dxgi = [&](uint16_t id, uint64_t ts, void* data, uint16_t len) {
        EVENT_RECORD ev{};
        ev.UserContext = &mgr;
        ev.EventHeader.ProviderId = DXGI_PROVIDER_GUID;
        ev.EventHeader.EventDescriptor.Id = id;
        ev.EventHeader.ProcessId = 1234;
        ev.EventHeader.ThreadId = 5678;
        ev.EventHeader.TimeStamp.QuadPart = static_cast<LONGLONG>(ts);
        ev.UserData = data;
        ev.UserDataLength = len;
        EtwSessionManager::on_event_record(&ev);
    };

    const uint64_t t0 = 10ULL * qpc_freq;
    const uint64_t frame_ticks = ms_to_qpc_delta(16.67, qpc_freq);
    const uint64_t api_ticks = ms_to_qpc_delta(0.5, qpc_freq);

    // Case A: Nested 42 -> 55 -> 56 -> 43 on the same thread
    send_dxgi(42, t0, &start_payload, sizeof(start_payload));
    send_dxgi(55, t0 + 10, &start_payload, sizeof(start_payload));
    send_dxgi(56, t0 + api_ticks, &stop_ok, sizeof(stop_ok));
    send_dxgi(43, t0 + api_ticks + 10, &stop_ok, sizeof(stop_ok));

    // Case B: Interleaved 42 -> 55 -> 43 -> 56 on the same thread (next frame)
    const uint64_t t1 = t0 + frame_ticks;
    send_dxgi(42, t1, &start_payload, sizeof(start_payload));
    send_dxgi(55, t1 + 10, &start_payload, sizeof(start_payload));
    send_dxgi(43, t1 + api_ticks, &stop_ok, sizeof(stop_ok));
    send_dxgi(56, t1 + api_ticks + 10, &stop_ok, sizeof(stop_ok));

    mgr.set_running_for_test(false);

    std::vector<EtwEventRecord> snap;
    uint64_t drops = 0;
    recorder.snapshot(t0, t1 + frame_ticks, snap, &drops);
    STUTTO_ASSERT(drops == 0);
    STUTTO_ASSERT(snap.size() == 4);
    for (const auto& r : snap) {
        STUTTO_ASSERT(r.payload.dxgi_present.sync_interval == 1U);
        STUTTO_ASSERT(r.payload.dxgi_present.present_flags == 0U);
    }
    // Second stop of each pair (56->43 in Case A, 43->56 in Case B) must carry duplicate flag
    STUTTO_ASSERT((snap[1].flags & EventFlags::DXGI_DUPLICATE_PRESENT_PATH) != 0);
    STUTTO_ASSERT((snap[3].flags & EventFlags::DXGI_DUPLICATE_PRESENT_PATH) != 0);

    std::cout << "  -> Nested & interleaved DXGI + MPO pairing PASSED.\n";
}

static void test_out_of_order_timestamp_non_regression() {
    std::cout << "[TEST] Validating out-of-order ETW timestamp non-regression on DXGI & DxgKrnl Task 17...\n";
    const uint64_t qpc_freq = get_qpc_frequency();
    FlightRecorder recorder(1024, qpc_freq);
    TriggerConfig trig_cfg{};
    trig_cfg.target_pid = 1234;
    TriggerEngine engine(trig_cfg, qpc_freq);
    EtwSessionManager mgr(recorder, engine);
    mgr.set_running_for_test(true);

    struct DxgiStart64 { uint64_t swapchain; uint32_t flags; uint32_t sync; };
    DxgiStart64 start_payload{ 0xBEEF1001ULL, 0U, 0U };
    int32_t stop_ok = 0;

    auto send_dxgi_pair = [&](uint64_t ts_stop) {
        EVENT_RECORD s{};
        s.UserContext = &mgr;
        s.EventHeader.ProviderId = DXGI_PROVIDER_GUID;
        s.EventHeader.EventDescriptor.Id = 42;
        s.EventHeader.ProcessId = 1234;
        s.EventHeader.ThreadId = 10;
        s.EventHeader.TimeStamp.QuadPart = static_cast<LONGLONG>(ts_stop - 100);
        s.UserData = &start_payload;
        s.UserDataLength = sizeof(start_payload);
        EtwSessionManager::on_event_record(&s);

        EVENT_RECORD e{};
        e.UserContext = &mgr;
        e.EventHeader.ProviderId = DXGI_PROVIDER_GUID;
        e.EventHeader.EventDescriptor.Id = 43;
        e.EventHeader.ProcessId = 1234;
        e.EventHeader.ThreadId = 10;
        e.EventHeader.TimeStamp.QuadPart = static_cast<LONGLONG>(ts_stop);
        e.UserData = &stop_ok;
        e.UserDataLength = sizeof(stop_ok);
        EtwSessionManager::on_event_record(&e);
    };

    const uint64_t t_100 = 10ULL * qpc_freq;
    const uint64_t t_80  = t_100 - ms_to_qpc_delta(20.0, qpc_freq);
    const uint64_t t_116 = t_100 + ms_to_qpc_delta(16.67, qpc_freq);

    send_dxgi_pair(t_100);
    send_dxgi_pair(t_80);   // Out-of-order: must NOT regress last_present_table_
    send_dxgi_pair(t_116);  // Must measure ~16.67ms from t_100, not ~36.67ms from t_80

    uint8_t task17_buf[40]{};
    uint32_t vidpn = 0;
    uint64_t alloc = 0x11223344ULL;
    std::memcpy(task17_buf + 8, &vidpn, sizeof(vidpn));
    std::memcpy(task17_buf + 16, &alloc, sizeof(alloc));

    auto send_flip = [&](uint64_t ts) {
        EVENT_RECORD f{};
        f.UserContext = &mgr;
        f.EventHeader.ProviderId = DXGKRNL_PROVIDER_GUID;
        f.EventHeader.EventDescriptor.Task = 17;
        f.EventHeader.EventDescriptor.Id = 116;
        f.EventHeader.ProcessId = 1234;
        f.EventHeader.ThreadId = 11;
        f.EventHeader.TimeStamp.QuadPart = static_cast<LONGLONG>(ts);
        f.UserData = task17_buf;
        f.UserDataLength = sizeof(task17_buf);
        EtwSessionManager::on_event_record(&f);
    };

    send_flip(t_100);
    send_flip(t_80);   // Out-of-order: must NOT regress last_flip_table_
    send_flip(t_116);  // Must measure ~16.67ms from t_100

    mgr.set_running_for_test(false);

    std::vector<EtwEventRecord> snap;
    uint64_t drops = 0;
    recorder.snapshot(t_116 - 10, t_116 + 10, snap, &drops);
    STUTTO_ASSERT(drops == 0);
    STUTTO_ASSERT(snap.size() == 2);
    for (const auto& r : snap) {
        STUTTO_ASSERT(r.duration_us >= 16000 && r.duration_us <= 17500);
    }

    std::cout << "  -> Out-of-order timestamp non-regression PASSED.\n";
}

static void test_dxgi_failed_hresult_present_test_and_sub_us_dedup() {
    std::cout << "[TEST] Validating DXGI failed HRESULT, DXGI_PRESENT_TEST & <1us dedup...\n";
    const uint64_t qpc_freq = get_qpc_frequency();
    FlightRecorder recorder(1024, qpc_freq);
    TriggerConfig trig_cfg{};
    trig_cfg.target_pid = 1234;
    TriggerEngine engine(trig_cfg, qpc_freq);
    EtwSessionManager mgr(recorder, engine);
    mgr.set_running_for_test(true);

    struct DxgiStart64 { uint64_t swapchain; uint32_t flags; uint32_t sync; };
    auto send_pair = [&](uint16_t start_id, uint16_t stop_id, uint32_t flags, int32_t hresult, uint64_t ts) {
        DxgiStart64 sp{ 0xCAFE2002ULL, flags, 0U };
        EVENT_RECORD s{};
        s.UserContext = &mgr;
        s.EventHeader.ProviderId = DXGI_PROVIDER_GUID;
        s.EventHeader.EventDescriptor.Id = start_id;
        s.EventHeader.ProcessId = 1234;
        s.EventHeader.ThreadId = 20;
        s.EventHeader.TimeStamp.QuadPart = static_cast<LONGLONG>(ts);
        s.UserData = &sp;
        s.UserDataLength = sizeof(sp);
        EtwSessionManager::on_event_record(&s);

        EVENT_RECORD e{};
        e.UserContext = &mgr;
        e.EventHeader.ProviderId = DXGI_PROVIDER_GUID;
        e.EventHeader.EventDescriptor.Id = stop_id;
        e.EventHeader.ProcessId = 1234;
        e.EventHeader.ThreadId = 20;
        e.EventHeader.TimeStamp.QuadPart = static_cast<LONGLONG>(ts + 10);
        e.UserData = &hresult;
        e.UserDataLength = sizeof(hresult);
        EtwSessionManager::on_event_record(&e);
    };

    const uint64_t t0 = 10ULL * qpc_freq;
    // Failed / test presents must NOT enter FlightRecorder
    send_pair(42, 43, 0U, static_cast<int32_t>(0x887A000A), t0);          // DXGI_ERROR_WAS_STILL_DRAWING
    send_pair(42, 43, 0U, static_cast<int32_t>(0x087A0001), t0 + 1000);   // DXGI_STATUS_OCCLUDED
    send_pair(42, 43, 0x1U, 0, t0 + 2000);                                // DXGI_PRESENT_TEST

    // Canonical 43 followed by sub-microsecond 56 (1 tick > 0, < 1 us)
    const uint64_t t1 = t0 + ms_to_qpc_delta(16.67, qpc_freq);
    send_pair(42, 43, 0U, 0, t1);
    send_pair(55, 56, 0U, 0, t1 + 1); // delta = 1 tick (< 1 us -> frametime_us == 0)

    mgr.set_running_for_test(false);

    std::vector<EtwEventRecord> snap;
    uint64_t drops = 0;
    recorder.snapshot(t0, t1 + 1000, snap, &drops);
    STUTTO_ASSERT(drops == 0);
    STUTTO_ASSERT(snap.size() == 2);
    STUTTO_ASSERT(snap[0].event_id == 43);
    STUTTO_ASSERT(snap[1].event_id == 56);
    STUTTO_ASSERT((snap[1].flags & EventFlags::DXGI_DUPLICATE_PRESENT_PATH) != 0);

    std::cout << "  -> DXGI failed HRESULT, DXGI_PRESENT_TEST & <1us dedup PASSED.\n";
}

static void test_task17_short_payload_page_sat_32bit_d3d12_vidmm_and_zero_alloc() {
    std::cout << "[TEST] Validating Task 17 guard, page saturation, 32-bit D3D12 PSO, VidMm routing & zero-alloc...\n";
    STUTTO_ASSERT(pages_to_bytes_saturated(UINT64_MAX) == UINT64_MAX);
    STUTTO_ASSERT(pages_to_bytes_saturated(2ULL) == 2ULL * PAGE_SIZE_BYTES);

    const uint64_t qpc_freq = get_qpc_frequency();
    FlightRecorder recorder(1024, qpc_freq);
    TriggerConfig trig_cfg{};
    trig_cfg.target_pid = 1234;
    TriggerEngine engine(trig_cfg, qpc_freq);
    EtwSessionManager mgr(recorder, engine);
    mgr.set_running_for_test(true);

    const uint64_t t0 = 10ULL * qpc_freq;

    {
        stuttometer::test::ScopedNoAllocGuard guard;

        // 1. Short Task 17 (< 24B): must NOT enter FlightRecorder
    uint8_t short_buf[8]{};
    EVENT_RECORD short_flip{};
    short_flip.UserContext = &mgr;
    short_flip.EventHeader.ProviderId = DXGKRNL_PROVIDER_GUID;
    short_flip.EventHeader.EventDescriptor.Task = 17;
    short_flip.EventHeader.EventDescriptor.Id = 116;
    short_flip.EventHeader.ProcessId = 1234;
    short_flip.EventHeader.TimeStamp.QuadPart = static_cast<LONGLONG>(t0);
    short_flip.UserData = short_buf;
    short_flip.UserDataLength = sizeof(short_buf);
    EtwSessionManager::on_event_record(&short_flip);

    // 2. VidMm 367 & Paging 510 -> NDJSON only; VidMm 370 -> FlightRecorder
    uint8_t vidmm_buf[32]{};
    uint64_t bytes = 16ULL * 1024ULL * 1024ULL;
    uint32_t pid = 1234;
    uint8_t seg_group = 1;
    std::memcpy(vidmm_buf + 0, &bytes, sizeof(bytes));
    std::memcpy(vidmm_buf + 24, &pid, sizeof(pid));
    std::memcpy(vidmm_buf + 30, &seg_group, sizeof(seg_group));

    EVENT_RECORD ev367{};
    ev367.UserContext = &mgr;
    ev367.EventHeader.ProviderId = DXGKRNL_PROVIDER_GUID;
    ev367.EventHeader.EventDescriptor.Id = 367;
    ev367.EventHeader.EventDescriptor.Task = 219;
    ev367.EventHeader.ProcessId = 1234;
    ev367.EventHeader.TimeStamp.QuadPart = static_cast<LONGLONG>(t0 + 10);
    ev367.UserData = vidmm_buf;
    ev367.UserDataLength = sizeof(vidmm_buf);
    EtwSessionManager::on_event_record(&ev367);

    uint8_t paging_buf[56]{};
    uint64_t max_pages = UINT64_MAX;
    std::memcpy(paging_buf + 40, &max_pages, sizeof(max_pages));
    EVENT_RECORD ev510{};
    ev510.UserContext = &mgr;
    ev510.EventHeader.ProviderId = DXGKRNL_PROVIDER_GUID;
    ev510.EventHeader.EventDescriptor.Id = 510;
    ev510.EventHeader.EventDescriptor.Task = 318;
    ev510.EventHeader.ProcessId = 1234;
    ev510.EventHeader.TimeStamp.QuadPart = static_cast<LONGLONG>(t0 + 20);
    ev510.UserData = paging_buf;
    ev510.UserDataLength = sizeof(paging_buf);
    EtwSessionManager::on_event_record(&ev510);

    EVENT_RECORD ev370{};
    ev370.UserContext = &mgr;
    ev370.EventHeader.ProviderId = DXGKRNL_PROVIDER_GUID;
    ev370.EventHeader.EventDescriptor.Id = 370;
    ev370.EventHeader.EventDescriptor.Task = 222;
    ev370.EventHeader.ProcessId = 1234;
    ev370.EventHeader.TimeStamp.QuadPart = static_cast<LONGLONG>(t0 + 30);
    ev370.UserData = vidmm_buf;
    ev370.UserDataLength = 31;
    EtwSessionManager::on_event_record(&ev370);

    // 3. 32-bit WOW64 D3D12 PSO Create (Start Id=63 / Stop Id=64, 2*4B -> pso_ptr at +4)
    uint32_t pso_32_start[2]{ 0x1111U, 0xABCD1234U };
    uint32_t pso_32_stop[2]{ 0x1111U, 0xABCD1234U };
    EVENT_RECORD d3d_s{};
    d3d_s.UserContext = &mgr;
    d3d_s.EventHeader.ProviderId = DIRECT3D12_PROVIDER_GUID;
    d3d_s.EventHeader.Flags = EVENT_HEADER_FLAG_32_BIT_HEADER;
    d3d_s.EventHeader.EventDescriptor.Id = 63;
    d3d_s.EventHeader.EventDescriptor.Task = 29;
    d3d_s.EventHeader.EventDescriptor.Opcode = 1;
    d3d_s.EventHeader.ProcessId = 1234;
    d3d_s.EventHeader.ThreadId = 30;
    d3d_s.EventHeader.TimeStamp.QuadPart = static_cast<LONGLONG>(t0 + 40);
    d3d_s.UserData = pso_32_start;
    d3d_s.UserDataLength = sizeof(pso_32_start);
    EtwSessionManager::on_event_record(&d3d_s);

    EVENT_RECORD d3d_e{};
    d3d_e.UserContext = &mgr;
    d3d_e.EventHeader.ProviderId = DIRECT3D12_PROVIDER_GUID;
    d3d_e.EventHeader.Flags = EVENT_HEADER_FLAG_32_BIT_HEADER;
    d3d_e.EventHeader.EventDescriptor.Id = 64;
    d3d_e.EventHeader.EventDescriptor.Task = 29;
    d3d_e.EventHeader.EventDescriptor.Opcode = 2;
    d3d_e.EventHeader.ProcessId = 1234;
    d3d_e.EventHeader.ThreadId = 30;
    d3d_e.EventHeader.TimeStamp.QuadPart = static_cast<LONGLONG>(t0 + 40 + ms_to_qpc_delta(2.0, qpc_freq));
    d3d_e.UserData = pso_32_stop;
    d3d_e.UserDataLength = sizeof(pso_32_stop);
        EtwSessionManager::on_event_record(&d3d_e);

        STUTTO_ASSERT(!guard.detected());
    }
    mgr.set_running_for_test(false);

    std::vector<EtwEventRecord> snap;
    uint64_t drops = 0;
    recorder.snapshot(t0, t0 + ms_to_qpc_delta(10.0, qpc_freq), snap, &drops);
    STUTTO_ASSERT(drops == 0);
    STUTTO_ASSERT(snap.size() == 2);
    STUTTO_ASSERT(snap[0].event_id == 370);
    STUTTO_ASSERT((snap[0].flags & EventFlags::VRAM_DEMOTED_COMMITMENT) != 0);
    STUTTO_ASSERT(snap[1].category == static_cast<uint16_t>(EventCategory::D3D12_PSO_CREATE));
    STUTTO_ASSERT(snap[1].auxiliary_data == 0xABCD1234ULL);
    STUTTO_ASSERT(snap[1].duration_us >= 1900 && snap[1].duration_us <= 2100);

    std::cout << "  -> Task 17 guard, page saturation, 32-bit D3D12 PSO, VidMm routing & zero-alloc PASSED.\n";
}

static void test_d3d12_task66_task67_null_and_nested_activity_id() {
    std::cout << "[TEST] Validating D3D12 Task 66/67 (GUID_NULL & nested ActivityId isolation)...\n";
    const uint64_t qpc_freq = get_qpc_frequency();
    FlightRecorder recorder(1024);
    TriggerConfig trig_cfg{};
    TriggerEngine engine(trig_cfg, qpc_freq);
    EtwSessionConfig sess_cfg{};
    sess_cfg.enable_d3d12 = true;
    EtwSessionManager mgr(recorder, engine, sess_cfg);
    mgr.set_running_for_test(true);

    auto emit_d3d = [&](uint16_t task, uint16_t id, uint8_t op, const GUID& act,
                        uint32_t tid, uint64_t qpc, void* ud, USHORT len) {
        EVENT_RECORD ev{};
        ev.UserContext = &mgr;
        ev.EventHeader.ProviderId = DIRECT3D12_PROVIDER_GUID;
        ev.EventHeader.ActivityId = act;
        ev.EventHeader.EventDescriptor.Task = task;
        ev.EventHeader.EventDescriptor.Id = id;
        ev.EventHeader.EventDescriptor.Opcode = op;
        ev.EventHeader.EventDescriptor.Version = 0;
        ev.EventHeader.ProcessId = 4000;
        ev.EventHeader.ThreadId = tid;
        ev.EventHeader.TimeStamp.QuadPart = static_cast<LONGLONG>(qpc);
        ev.UserData = ud;
        ev.UserDataLength = len;
        EtwSessionManager::on_event_record(&ev);
    };

    const uint64_t t0 = 10000000ULL;
    // Task 66 (0B, GUID_NULL) -> 3 ms
    emit_d3d(66, 155, 1, GUID_NULL, 101, t0, nullptr, 0);
    emit_d3d(66, 156, 2, GUID_NULL, 101, t0 + ms_to_qpc_delta(3.0, qpc_freq), nullptr, 0);
    // Task 67 (0B, GUID_NULL) -> 5 ms, D3D12_COMPUTE_PSO
    emit_d3d(67, 157, 1, GUID_NULL, 102, t0 + ms_to_qpc_delta(10.0, qpc_freq), nullptr, 0);
    emit_d3d(67, 158, 2, GUID_NULL, 102, t0 + ms_to_qpc_delta(15.0, qpc_freq), nullptr, 0);
    // Nested Task 66 wrapping Task 29 sharing the same non-null ActivityId
    const GUID shared_act = { 0xCAFEBABE, 0x1111, 0x2222, { 0x33, 0x44, 0x55, 0x66, 0x77, 0x88, 0x99, 0xAA } };
    uint64_t t29_buf[2]{ 0x1000ULL, 0x2000ULL };
    emit_d3d(66, 155, 1, shared_act, 103, t0 + ms_to_qpc_delta(20.0, qpc_freq), nullptr, 0);
    emit_d3d(29, 63,  1, shared_act, 103, t0 + ms_to_qpc_delta(21.0, qpc_freq), t29_buf, sizeof(t29_buf));
    emit_d3d(29, 64,  2, shared_act, 103, t0 + ms_to_qpc_delta(24.0, qpc_freq), t29_buf, sizeof(t29_buf));
    emit_d3d(66, 156, 2, shared_act, 103, t0 + ms_to_qpc_delta(28.0, qpc_freq), nullptr, 0);

    mgr.set_running_for_test(false);
    auto snap = recorder.snapshot(t0, t0 + ms_to_qpc_delta(40.0, qpc_freq));
    STUTTO_ASSERT(snap.size() == 4);
    STUTTO_ASSERT(snap[0].duration_us >= 2950 && snap[0].duration_us <= 3050);
    STUTTO_ASSERT((snap[1].flags & EventFlags::D3D12_COMPUTE_PSO) != 0);
    STUTTO_ASSERT(snap[1].duration_us >= 4950 && snap[1].duration_us <= 5050);
    STUTTO_ASSERT((snap[2].flags & EventFlags::D3D12_GRAPHICS_PSO) != 0);
    STUTTO_ASSERT(snap[2].duration_us >= 2950 && snap[2].duration_us <= 3050);
    STUTTO_ASSERT(snap[3].duration_us >= 7950 && snap[3].duration_us <= 8050);
    std::cout << "  -> D3D12 Task 66/67 GUID_NULL & nested ActivityId isolation PASSED.\n";
}

static void test_antimalware_nested_tasks_shared_activity_id() {
    std::cout << "[TEST] Validating Antimalware nested tasks sharing ActivityId...\n";
    const uint64_t qpc_freq = get_qpc_frequency();
    FlightRecorder recorder(1024);
    TriggerConfig trig_cfg{};
    TriggerEngine engine(trig_cfg, qpc_freq);
    EtwSessionConfig sess_cfg{};
    sess_cfg.enable_antimalware = true;
    EtwSessionManager mgr(recorder, engine, sess_cfg);
    mgr.set_running_for_test(true);

    const GUID shared_act = { 0xDEAD1234, 0x2222, 0x3333, { 0x44, 0x55, 0x66, 0x77, 0x88, 0x99, 0xAA, 0x01 } };
    auto emit_am = [&](uint16_t task, uint16_t id, uint8_t ver, uint8_t op, uint64_t qpc) {
        EVENT_RECORD ev{};
        ev.UserContext = &mgr;
        ev.EventHeader.ProviderId = ANTIMALWARE_ENGINE_GUID;
        ev.EventHeader.ActivityId = shared_act;
        ev.EventHeader.EventDescriptor.Task = task;
        ev.EventHeader.EventDescriptor.Id = id;
        ev.EventHeader.EventDescriptor.Version = ver;
        ev.EventHeader.EventDescriptor.Opcode = op;
        ev.EventHeader.ProcessId = 4444;
        ev.EventHeader.ThreadId = 5555;
        ev.EventHeader.TimeStamp.QuadPart = static_cast<LONGLONG>(qpc);
        EtwSessionManager::on_event_record(&ev);
    };

    const uint64_t t0 = 10000000ULL;
    emit_am(1,  1,  2, 1, t0);
    emit_am(17, 30, 2, 1, t0 + ms_to_qpc_delta(1.0, qpc_freq));
    emit_am(17, 31, 2, 2, t0 + ms_to_qpc_delta(4.0, qpc_freq));
    emit_am(1,  2,  2, 2, t0 + ms_to_qpc_delta(8.0, qpc_freq));

    mgr.set_running_for_test(false);
    auto snap = recorder.snapshot(t0, t0 + ms_to_qpc_delta(15.0, qpc_freq));
    STUTTO_ASSERT(snap.size() == 2);
    STUTTO_ASSERT(snap[0].duration_us >= 2950 && snap[0].duration_us <= 3050);
    STUTTO_ASSERT(snap[1].duration_us >= 7950 && snap[1].duration_us <= 8050);
    std::cout << "  -> Antimalware nested tasks shared ActivityId PASSED.\n";
}

static void test_dwm_drift_latch_and_out_of_order_dedup() {
    std::cout << "[TEST] Validating DWM drift latches & full-ring out-of-order dedup...\n";
    const uint64_t qpc_freq = 10000000ULL;
    FlightRecorder recorder(1024);
    TriggerConfig trig_cfg{};
    trig_cfg.target_pid = 1234;
    TriggerEngine engine(trig_cfg, qpc_freq);
    EtwSessionConfig sess_cfg{};
    sess_cfg.enable_dwm_core = true;
    EtwSessionManager mgr(recorder, engine, sess_cfg);
    mgr.set_running_for_test(true);

    auto make_payload = [&](uint8_t (&buf)[96], uint32_t missed, uint64_t freq) {
        std::memset(buf, 0, sizeof(buf));
        const uint64_t period = 166667ULL;
        const uint64_t t_glitch = period * missed;
        std::memcpy(buf + dwm_layout::schedule_glitch::OFFSET_TGLITCH, &t_glitch, sizeof(t_glitch));
        std::memcpy(buf + dwm_layout::schedule_glitch::OFFSET_QPC_FREQUENCY, &freq, sizeof(freq));
        std::memcpy(buf + dwm_layout::schedule_glitch::OFFSET_QPC_PERIOD, &period, sizeof(period));
    };

    // 1. Version mismatch (v1) must fail closed AND trigger one-shot drift warning on stop().
    uint8_t good_p[96]{};
    make_payload(good_p, 2, qpc_freq);
    EVENT_RECORD ev_v1{};
    ev_v1.UserContext = &mgr;
    ev_v1.EventHeader.ProviderId = DWM_CORE_PROVIDER_GUID;
    ev_v1.EventHeader.EventDescriptor.Task = dwm_layout::schedule_glitch::TASK_ID;
    ev_v1.EventHeader.EventDescriptor.Id = dwm_layout::schedule_glitch::EVENT_ID;
    ev_v1.EventHeader.EventDescriptor.Opcode = dwm_layout::schedule_glitch::OPCODE;
    ev_v1.EventHeader.EventDescriptor.Version = 1;
    ev_v1.EventHeader.ProcessId = 1234;
    ev_v1.EventHeader.TimeStamp.QuadPart = 10000000LL;
    ev_v1.UserData = good_p;
    ev_v1.UserDataLength = sizeof(good_p);

    struct CerrGuard {
        std::streambuf* orig;
        explicit CerrGuard(std::streambuf* next) : orig(std::cerr.rdbuf(next)) {}
        ~CerrGuard() { std::cerr.rdbuf(orig); }
    };
    std::ostringstream err_buf;
    {
        CerrGuard cerr_guard(err_buf.rdbuf());
        EtwSessionManager::on_event_record(&ev_v1);
        mgr.stop();
    }

    STUTTO_ASSERT(recorder.snapshot(0, UINT64_MAX).empty());
    STUTTO_ASSERT(err_buf.str().find("SCHEDULE_GLITCH") != std::string::npos);

    // 2. Reject 32-bit header, short payload, and bogus qpcFrequency
    mgr.set_running_for_test(true);
    EVENT_RECORD ev_32 = ev_v1;
    ev_32.EventHeader.EventDescriptor.Version = 0;
    ev_32.EventHeader.Flags = EVENT_HEADER_FLAG_32_BIT_HEADER;
    EtwSessionManager::on_event_record(&ev_32);

    EVENT_RECORD ev_short = ev_v1;
    ev_short.EventHeader.EventDescriptor.Version = 0;
    ev_short.UserDataLength = 32;
    EtwSessionManager::on_event_record(&ev_short);

    uint8_t bad_freq_lo[96]{}, bad_freq_hi[96]{};
    make_payload(bad_freq_lo, 2, 1ULL);
    make_payload(bad_freq_hi, 2, 0xFFFFF80000000000ULL);
    EVENT_RECORD ev_bf = ev_v1;
    ev_bf.EventHeader.EventDescriptor.Version = 0;
    ev_bf.UserData = bad_freq_lo;
    EtwSessionManager::on_event_record(&ev_bf);
    ev_bf.UserData = bad_freq_hi;
    EtwSessionManager::on_event_record(&ev_bf);
    STUTTO_ASSERT(recorder.snapshot(0, UINT64_MAX).empty());

    // 3. Full-ring out-of-order dedup: 100ms (2vb) and 160ms (5vb), then 130ms (3vb) -> deduped against 5vb peak
    FlightRecorder rec2(1024);
    TriggerEngine eng2(trig_cfg, qpc_freq);
    EtwSessionManager mgr2(rec2, eng2, sess_cfg);
    mgr2.set_running_for_test(true);

    uint8_t p2[96]{}, p3[96]{}, p5[96]{};
    make_payload(p2, 2, qpc_freq);
    make_payload(p3, 3, qpc_freq);
    make_payload(p5, 5, qpc_freq);

    auto send_dwm = [&](uint8_t* p, uint64_t ts_ms) {
        EVENT_RECORD ev{};
        ev.UserContext = &mgr2;
        ev.EventHeader.ProviderId = DWM_CORE_PROVIDER_GUID;
        ev.EventHeader.EventDescriptor.Task = dwm_layout::schedule_glitch::TASK_ID;
        ev.EventHeader.EventDescriptor.Id = dwm_layout::schedule_glitch::EVENT_ID;
        ev.EventHeader.EventDescriptor.Opcode = dwm_layout::schedule_glitch::OPCODE;
        ev.EventHeader.EventDescriptor.Version = 0;
        ev.EventHeader.ProcessId = 1234;
        ev.EventHeader.TimeStamp.QuadPart = static_cast<LONGLONG>(ms_to_qpc_delta(static_cast<double>(ts_ms), qpc_freq));
        ev.UserData = p;
        ev.UserDataLength = 96;
        EtwSessionManager::on_event_record(&ev);
    };
    send_dwm(p2, 100);
    send_dwm(p5, 160);
    send_dwm(p3, 130); // within 50ms of BOTH 100ms (2vb) and 160ms (5vb) -> must NOT escalate
    mgr2.set_running_for_test(false);
    STUTTO_ASSERT(rec2.snapshot(0, UINT64_MAX).size() == 2);
    std::cout << "  -> DWM drift latches & full-ring out-of-order dedup PASSED.\n";
}

static void test_power_event37_longcapinfo_19byte_layout() {
    std::cout << "[TEST] Validating Power Event 37 19-byte LongCapInfo37Args...\n";
    const uint64_t qpc_freq = 10000000ULL;
    FlightRecorder recorder(1024);
    TriggerConfig trig_cfg{};
    TriggerEngine engine(trig_cfg, qpc_freq);
    EtwSessionConfig sess_cfg{};
    sess_cfg.enable_processor_power = true;
    EtwSessionManager mgr(recorder, engine, sess_cfg);
    mgr.set_running_for_test(true);

    auto send_pwr = [&](uint16_t group, uint8_t num, uint32_t cap_sec, USHORT len, uint64_t ts) {
        uint8_t buf[19]{};
        std::memcpy(buf + 0, &group, sizeof(group));
        std::memcpy(buf + 2, &num, sizeof(num));
        std::memcpy(buf + 3, &cap_sec, sizeof(cap_sec));
        EVENT_RECORD ev{};
        ev.UserContext = &mgr;
        ev.EventHeader.ProviderId = KERNEL_PROCESSOR_POWER_GUID;
        ev.EventHeader.EventDescriptor.Task = 7;
        ev.EventHeader.EventDescriptor.Id = 37;
        ev.EventHeader.EventDescriptor.Opcode = 0;
        ev.EventHeader.EventDescriptor.Version = 0;
        ev.EventHeader.TimeStamp.QuadPart = static_cast<LONGLONG>(ts);
        ev.UserData = buf;
        ev.UserDataLength = len;
        EtwSessionManager::on_event_record(&ev);
    };

    send_pwr(1, 3, 12, 19, 1000000ULL);
    send_pwr(0, 0, 0, 19, 1001000ULL);     // zero seconds rejected
    send_pwr(0, 0, 86401, 19, 1002000ULL); // >86400 rejected
    send_pwr(0, 0, 5, 18, 1003000ULL);     // <19B rejected
    mgr.set_running_for_test(false);

    auto snap = recorder.snapshot(0, UINT64_MAX);
    STUTTO_ASSERT(snap.size() == 1);
    STUTTO_ASSERT(snap[0].category == static_cast<uint16_t>(EventCategory::THERMAL_THROTTLE));
    STUTTO_ASSERT(snap[0].cpu_index == 67);
    STUTTO_ASSERT(snap[0].auxiliary_data == 12);
    std::cout << "  -> Power Event 37 19-byte LongCapInfo37Args PASSED.\n";
}

static void test_kernel_memory_ws_trim_v0_v1_and_nonzero_status_cleanup() {
    std::cout << "[TEST] Validating Kernel-Memory Id=5 v0/v1 & non-zero NTSTATUS cleanup...\n";
    const uint64_t qpc_freq = 10000000ULL;
    FlightRecorder recorder(1024);
    TriggerConfig trig_cfg{};
    TriggerEngine engine(trig_cfg, qpc_freq);
    EtwSessionConfig sess_cfg{};
    sess_cfg.enable_kernel_memory = true;
    EtwSessionManager mgr(recorder, engine, sess_cfg);
    mgr.set_running_for_test(true);

    auto send_start = [&](uint32_t pid, uint64_t ts) {
        EVENT_RECORD ev{};
        ev.UserContext = &mgr;
        ev.EventHeader.ProviderId = KERNEL_MEMORY_PROVIDER_GUID;
        ev.EventHeader.EventDescriptor.Task = 4;
        ev.EventHeader.EventDescriptor.Id = 4;
        ev.EventHeader.EventDescriptor.Opcode = 1;
        ev.EventHeader.EventDescriptor.Version = 1;
        ev.EventHeader.TimeStamp.QuadPart = static_cast<LONGLONG>(ts);
        ev.UserData = &pid;
        ev.UserDataLength = sizeof(pid);
        EtwSessionManager::on_event_record(&ev);
    };
    auto send_stop_v0 = [&](uint32_t pid, uint32_t status, uint32_t pages, uint64_t ts) {
        uint8_t buf[12]{};
        std::memcpy(buf + 0, &pid, 4);
        std::memcpy(buf + 4, &status, 4);
        std::memcpy(buf + 8, &pages, 4);
        EVENT_RECORD ev{};
        ev.UserContext = &mgr;
        ev.EventHeader.ProviderId = KERNEL_MEMORY_PROVIDER_GUID;
        ev.EventHeader.EventDescriptor.Task = 4;
        ev.EventHeader.EventDescriptor.Id = 5;
        ev.EventHeader.EventDescriptor.Opcode = 2;
        ev.EventHeader.EventDescriptor.Version = 0;
        ev.EventHeader.TimeStamp.QuadPart = static_cast<LONGLONG>(ts);
        ev.UserData = buf;
        ev.UserDataLength = sizeof(buf);
        EtwSessionManager::on_event_record(&ev);
    };
    auto send_stop_v1 = [&](uint32_t pid, uint32_t status, uint64_t pages, uint64_t ts) {
        uint8_t buf[16]{};
        std::memcpy(buf + 0, &pid, 4);
        std::memcpy(buf + 4, &status, 4);
        std::memcpy(buf + 8, &pages, 8);
        EVENT_RECORD ev{};
        ev.UserContext = &mgr;
        ev.EventHeader.ProviderId = KERNEL_MEMORY_PROVIDER_GUID;
        ev.EventHeader.EventDescriptor.Task = 4;
        ev.EventHeader.EventDescriptor.Id = 5;
        ev.EventHeader.EventDescriptor.Opcode = 2;
        ev.EventHeader.EventDescriptor.Version = 1;
        ev.EventHeader.TimeStamp.QuadPart = static_cast<LONGLONG>(ts);
        ev.UserData = buf;
        ev.UserDataLength = sizeof(buf);
        EtwSessionManager::on_event_record(&ev);
    };

    const uint64_t t0 = 10000000ULL;
    // v0 (12 B)
    send_start(5001, t0);
    send_stop_v0(5001, 0, 256, t0 + ms_to_qpc_delta(4.0, qpc_freq));
    // Non-zero NTSTATUS must erase Start so a later unpaired Stop has duration_us == 0
    send_start(5002, t0 + ms_to_qpc_delta(10.0, qpc_freq));
    send_stop_v1(5002, 0xC0000001U, 100, t0 + ms_to_qpc_delta(12.0, qpc_freq));
    send_stop_v1(5002, 0, 512, t0 + ms_to_qpc_delta(20.0, qpc_freq));

    mgr.set_running_for_test(false);
    auto snap = recorder.snapshot(0, UINT64_MAX);
    STUTTO_ASSERT(snap.size() == 2);
    STUTTO_ASSERT(snap[0].pid == 5001);
    STUTTO_ASSERT(snap[0].auxiliary_data == 256ULL * 4096ULL);
    STUTTO_ASSERT(snap[0].duration_us >= 3950 && snap[0].duration_us <= 4050);
    STUTTO_ASSERT(snap[1].pid == 5002);
    STUTTO_ASSERT(snap[1].auxiliary_data == 512ULL * 4096ULL);
    STUTTO_ASSERT(snap[1].duration_us == 0);
    std::cout << "  -> Kernel-Memory Id=5 v0/v1 & non-zero NTSTATUS cleanup PASSED.\n";
}

static void test_dxgkrnl_vsync_dpc_task11_id17() {
    std::cout << "[TEST] Validating DxgKrnl VSyncDPC Task 11 Id 17 routing...\n";
    const uint64_t qpc_freq = 10000000ULL;
    FlightRecorder recorder(1024);
    TriggerConfig trig_cfg{};
    TriggerEngine engine(trig_cfg, qpc_freq);
    EtwSessionConfig sess_cfg{};
    sess_cfg.enable_dxgkrnl = true;
    EtwSessionManager mgr(recorder, engine, sess_cfg);
    mgr.set_running_for_test(true);

    auto send = [&](uint16_t task, uint16_t id, uint8_t op, uint64_t ts) {
        EVENT_RECORD ev{};
        ev.UserContext = &mgr;
        ev.EventHeader.ProviderId = DXGKRNL_PROVIDER_GUID;
        ev.EventHeader.EventDescriptor.Task = task;
        ev.EventHeader.EventDescriptor.Id = id;
        ev.EventHeader.EventDescriptor.Opcode = op;
        ev.EventHeader.TimeStamp.QuadPart = static_cast<LONGLONG>(ts);
        EtwSessionManager::on_event_record(&ev);
    };
    send(4,  169, 17, 1000000ULL); // legacy Task 4 -> ignored
    send(11, 17,  0,  2000000ULL); // real VSyncDPC -> accepted
    mgr.set_running_for_test(false);

    auto snap = recorder.snapshot(0, UINT64_MAX);
    STUTTO_ASSERT(snap.size() == 1);
    STUTTO_ASSERT(snap[0].category == static_cast<uint16_t>(EventCategory::DXGKRNL_VSYNCDPC));
    std::cout << "  -> DxgKrnl VSyncDPC Task 11 Id 17 routing PASSED.\n";
}

static void test_dxgi_untargeted_dwm_filtered_from_triggers() {
    std::cout << "[TEST] Validating DXGI untargeted DWM trigger filtering (raw fidelity preserved)...\n";

    const uint64_t qpc_freq = get_qpc_frequency();
    FlightRecorder recorder(1024);
    TriggerConfig trig_cfg{};
    trig_cfg.target_pid = 0; // Monitor-All (untargeted)
    trig_cfg.frame_trigger_mode = FrameTriggerMode::STATIC_ONLY;
    trig_cfg.present_threshold_ms = 25.0;
    trig_cfg.window_post_ms = 0.0;
    trig_cfg.cooldown_ms = 10.0;
    trig_cfg.min_report_severity = ReportSeverity::ALL;
    TriggerEngine engine(trig_cfg, qpc_freq);

    EtwSessionConfig sess_cfg{};
    sess_cfg.enable_dxgi = true;
    sess_cfg.enable_kernel_process_events = true;
    EtwSessionManager mgr(recorder, engine, sess_cfg);
    mgr.set_running_for_test(true);

    // Seed cached_dwm_pid_ = 4444 via synthetic Kernel-Process ProcessStart for dwm.exe
    constexpr uint32_t DWM_PID = 4444;
    constexpr uint32_t DWM_TID = 4445;
    {
        const wchar_t* dwm_path = L"\\Device\\HarddiskVolume3\\Windows\\System32\\dwm.exe";
        const size_t image_name_bytes = (std::wcslen(dwm_path) + 1) * sizeof(wchar_t);
        constexpr size_t image_offset = 48 + 8 + 4; // v4 with 1 SID sub-authority
        std::vector<uint8_t> payload(image_offset + image_name_bytes, 0);
        std::memcpy(payload.data() + 0, &DWM_PID, sizeof(uint32_t));
        const uint32_t ppid = 1000;
        std::memcpy(payload.data() + 20, &ppid, sizeof(uint32_t));
        payload[48] = 1;  // SID Revision
        payload[49] = 1;  // SubAuthorityCount
        payload[55] = 16; // SECURITY_MANDATORY_LABEL_AUTHORITY
        std::memcpy(payload.data() + image_offset, dwm_path, image_name_bytes);

        EVENT_RECORD ev{};
        ev.UserContext = &mgr;
        ev.EventHeader.ProviderId = KERNEL_PROCESS_PROVIDER_GUID;
        ev.EventHeader.EventDescriptor.Id = 1; // ProcessStart
        ev.EventHeader.EventDescriptor.Version = 4;
        ev.EventHeader.ProcessId = DWM_PID;
        ev.EventHeader.TimeStamp.QuadPart = static_cast<LONGLONG>(get_current_qpc());
        ev.UserData = payload.data();
        ev.UserDataLength = static_cast<USHORT>(payload.size());
        EtwSessionManager::on_event_record(&ev);
    }
    STUTTO_ASSERT(mgr.dwm_pid() == DWM_PID);

    auto send_dxgi_pair = [&](uint32_t pid, uint32_t tid, uint64_t swapchain, uint64_t start_ts, uint64_t stop_ts) {
        uint8_t start_buf[16]{};
        std::memcpy(start_buf, &swapchain, sizeof(uint64_t));
        const uint32_t flags = 0;
        const uint32_t sync_interval = 0;
        std::memcpy(start_buf + 8, &flags, sizeof(uint32_t));
        std::memcpy(start_buf + 12, &sync_interval, sizeof(uint32_t));

        EVENT_RECORD ev_start{};
        ev_start.UserContext = &mgr;
        ev_start.EventHeader.ProviderId = DXGI_PROVIDER_GUID;
        ev_start.EventHeader.EventDescriptor.Id = 42;
        ev_start.EventHeader.ProcessId = pid;
        ev_start.EventHeader.ThreadId = tid;
        ev_start.EventHeader.TimeStamp.QuadPart = static_cast<LONGLONG>(start_ts);
        ev_start.UserData = start_buf;
        ev_start.UserDataLength = sizeof(start_buf);
        EtwSessionManager::on_event_record(&ev_start);

        int32_t hr_ok = 0;
        EVENT_RECORD ev_stop{};
        ev_stop.UserContext = &mgr;
        ev_stop.EventHeader.ProviderId = DXGI_PROVIDER_GUID;
        ev_stop.EventHeader.EventDescriptor.Id = 43;
        ev_stop.EventHeader.ProcessId = pid;
        ev_stop.EventHeader.ThreadId = tid;
        ev_stop.EventHeader.TimeStamp.QuadPart = static_cast<LONGLONG>(stop_ts);
        ev_stop.UserData = &hr_ok;
        ev_stop.UserDataLength = sizeof(hr_ok);
        EtwSessionManager::on_event_record(&ev_stop);
    };

    const uint64_t t0 = get_current_qpc();
    // 1. Untargeted mode (active_target_pid == 0): DWM Stop events enter FlightRecorder,
    //    but a 60 ms inter-present gap must NOT trigger DXGI_PRESENT_STUTTER.
    send_dxgi_pair(DWM_PID, DWM_TID, 0x1111ULL, t0, t0 + ms_to_qpc_delta(1.0, qpc_freq));
    send_dxgi_pair(DWM_PID, DWM_TID, 0x1111ULL, t0 + ms_to_qpc_delta(59.0, qpc_freq), t0 + ms_to_qpc_delta(61.0, qpc_freq));

    auto snap = recorder.snapshot(0, UINT64_MAX);
    size_t dwm_dxgi_count = 0;
    for (const auto& r : snap) {
        if (r.category == static_cast<uint16_t>(EventCategory::DXGI) && r.pid == DWM_PID) {
            ++dwm_dxgi_count;
        }
    }
    STUTTO_ASSERT(dwm_dxgi_count == 2);
    STUTTO_ASSERT(engine.current_state() == TriggerState::ARMED);

    // 2. Explicit targeting (active_target_pid == DWM_PID): 60 ms DWM gap DOES trigger.
    //    Eligible DXGI stalls (>= 15 ms) enter COLLECTING_POST for the adaptive probe window.
    engine.update_target_pid(DWM_PID, false);
    const uint64_t t1 = t0 + ms_to_qpc_delta(121.0, qpc_freq);
    send_dxgi_pair(DWM_PID, DWM_TID, 0x1111ULL, t1, t1 + ms_to_qpc_delta(1.0, qpc_freq));
    const TriggerState st = engine.current_state();
    STUTTO_ASSERT(st == TriggerState::COLLECTING_POST || st == TriggerState::FROZEN);
    TriggerInfo trig{};
    uint64_t from_qpc = 0;
    uint64_t to_qpc = 0;
    const uint64_t poll_qpc = get_current_qpc() + ms_to_qpc_delta(1000.0, qpc_freq);
    STUTTO_ASSERT(engine.poll_state(poll_qpc, trig, from_qpc, to_qpc));
    STUTTO_ASSERT(trig.source == TriggerSource::DXGI_PRESENT_STUTTER);
    STUTTO_ASSERT(trig.target_pid == DWM_PID);

    mgr.set_running_for_test(false);
    std::cout << "  -> DXGI untargeted DWM trigger filtering & explicit targeting PASSED.\n";
}

static void test_audio_glitch_filtering_routing_and_zero_alloc() {
    std::cout << "[TEST] Validating audio GlitchDetection filtering, NDJSON routing & zero-alloc hot path...\n";
    const uint64_t qpc_freq = get_qpc_frequency();
    const std::string test_dir = (std::filesystem::temp_directory_path() / "stuttometer_test_audio_glitch_routing_ndjson").string();
    std::error_code ec;
    std::filesystem::remove_all(test_dir, ec);
    std::filesystem::create_directories(test_dir, ec);

    auto push_audio_zero_alloc = [](EtwSessionManager& mgr, uint16_t task, uint16_t event_id,
                                    uint8_t opcode, uint32_t pid, uint32_t tid, uint64_t ts_qpc) {
        EVENT_RECORD ev{};
        ev.UserContext = &mgr;
        ev.EventHeader.ProviderId = AUDIO_PROVIDER_GUID;
        ev.EventHeader.EventDescriptor.Task = task;
        ev.EventHeader.EventDescriptor.Id = event_id;
        ev.EventHeader.EventDescriptor.Opcode = opcode;
        ev.EventHeader.EventDescriptor.Level = 5;
        ev.EventHeader.ProcessId = pid;
        ev.EventHeader.ThreadId = tid;
        ev.EventHeader.TimeStamp.QuadPart = static_cast<LONGLONG>(ts_qpc);
        g_allocation_detected = false;
        g_disallow_allocations = true;
        EtwSessionManager::on_event_record(&ev);
        g_disallow_allocations = false;
        STUTTO_ASSERT(!g_allocation_detected);
    };

    // 1. Minimal vs Standard/Full provider tier gating
    STUTTO_ASSERT(!session_helpers::make_etw_config("minimal", true).enable_audio);
    STUTTO_ASSERT(session_helpers::make_etw_config("standard", true).enable_audio);
    STUTTO_ASSERT(session_helpers::make_etw_config("full", true).enable_audio);
    STUTTO_ASSERT(!session_helpers::make_etw_config("standard", false).enable_audio);

    // 2. KS render glitches (36, 37, 38, 44, 48, 49), target-PID client render (31, 32),
    //    NDJSON-only GlitchDetection IDs, and fail-closed rejections
    {
        FlightRecorder recorder(1024);
        TriggerConfig tcfg{};
        tcfg.target_pid = 5000;
        tcfg.window_post_ms = 0.0;
        tcfg.cooldown_ms = 0.0;
        tcfg.audio_trigger_enabled = true;
        tcfg.min_report_severity = ReportSeverity::ALL;
        TriggerEngine engine(tcfg, qpc_freq);

        EtwSessionConfig ecfg{};
        ecfg.enable_audio = true;
        EtwSessionManager mgr(recorder, engine, ecfg);

        std::filesystem::path ndjson_path = std::filesystem::path(test_dir) / "audio_routing.ndjson";
        auto writer = NdjsonWriter::create_for_file(ndjson_path, 1024 * 1024, 3);
        STUTTO_ASSERT(writer != nullptr);
        mgr.set_ndjson_writer(writer.get());
        mgr.set_running_for_test(true);

        uint64_t ts = get_current_qpc();
        const uint64_t step = ms_to_qpc_delta(1.0, qpc_freq);
        const uint64_t start_ts = ts;

        // 2a. KS render IDs trigger + push to FlightRecorder with AUDIO_BUFFER_UNDERRUN & glitch_count=1
        const uint16_t ks_ids[] = { 36, 37, 38, 44, 48, 49 };
        for (uint16_t id : ks_ids) {
            ts += step;
            push_audio_zero_alloc(mgr, 123, id, 27, 14716, 8864, ts);
            STUTTO_ASSERT(engine.current_state() != TriggerState::ARMED);
            TriggerInfo trig{};
            uint64_t fq = 0, tq = 0;
            STUTTO_ASSERT(engine.poll_state(ts + step, trig, fq, tq));
            STUTTO_ASSERT(trig.source == TriggerSource::AUDIO_GLITCH);
            STUTTO_ASSERT(trig.target_pid == 5000);
            STUTTO_ASSERT(trig.audio_origin_pid == 14716);
            STUTTO_ASSERT(trig.glitch_count == 1);
            engine.on_report_completed(ts + step, true);
            STUTTO_ASSERT(engine.current_state() == TriggerState::ARMED);
        }

        // 2b. Client render IDs (31, 32): matching target_pid triggers, mismatched PID is NDJSON-only
        for (uint16_t id : { uint16_t{31}, uint16_t{32} }) {
            ts += step;
            push_audio_zero_alloc(mgr, 123, id, 20, 5000, 5001, ts);
            TriggerInfo trig{};
            uint64_t fq = 0, tq = 0;
            STUTTO_ASSERT(engine.poll_state(ts + step, trig, fq, tq));
            STUTTO_ASSERT(trig.source == TriggerSource::AUDIO_GLITCH);
            STUTTO_ASSERT(trig.audio_origin_pid == 5000);
            engine.on_report_completed(ts + step, true);

            ts += step;
            push_audio_zero_alloc(mgr, 123, id, 20, 7777, 7778, ts);
            STUTTO_ASSERT(engine.current_state() == TriggerState::ARMED);
        }

        // 2c. Non-triggering GlitchDetection IDs (Event 41 closing marker, capture, APO INF, 26, 33)
        const uint16_t ndjson_only_ids[] = { 26, 27, 28, 29, 30, 33, 34, 35, 39, 40, 41, 42, 43, 45, 46, 47 };
        for (uint16_t id : ndjson_only_ids) {
            ts += step;
            push_audio_zero_alloc(mgr, 123, id, 30, 14716, 8864, ts);
            STUTTO_ASSERT(engine.current_state() == TriggerState::ARMED);
        }

        // 2d. Fail-closed rejections (wrong task / out-of-range IDs)
        ts += step; push_audio_zero_alloc(mgr, 115, 11, 0, 14716, 8864, ts);
        ts += step; push_audio_zero_alloc(mgr, 137, 118, 0, 14716, 8864, ts);
        ts += step; push_audio_zero_alloc(mgr, 123, 25, 0, 14716, 8864, ts);
        ts += step; push_audio_zero_alloc(mgr, 123, 50, 0, 14716, 8864, ts);
        ts += step; push_audio_zero_alloc(mgr, 122, 38, 27, 14716, 8864, ts);
        STUTTO_ASSERT(engine.current_state() == TriggerState::ARMED);

        // Verify FlightRecorder received ONLY the 6 KS render + 2 matching target client render events (8 total)
        uint64_t drops = 0;
        auto snap = recorder.snapshot(start_ts, ts + step, &drops);
        size_t audio_in_ring = 0;
        for (const auto& rec : snap) {
            if (static_cast<EventCategory>(rec.category) == EventCategory::AUDIO) {
                ++audio_in_ring;
                STUTTO_ASSERT((rec.flags & EventFlags::AUDIO_BUFFER_UNDERRUN) != 0);
                STUTTO_ASSERT(rec.payload.audio.glitch_count == 1);
                STUTTO_ASSERT(rec.auxiliary_data == rec.event_id);
                STUTTO_ASSERT(rec.event_id != 41 && rec.event_id != 27 && rec.event_id != 33 && rec.event_id != 11);
            }
        }
        STUTTO_ASSERT(audio_in_ring == 8);

        writer->stop();
        mgr.set_running_for_test(false);
        mgr.set_ndjson_writer(nullptr);

        // Verify NDJSON received 8 triggered + 2 non-target (31,32) + 16 non-triggering = 26 AUDIO lines,
        // and 0 rejected lines (11, 118, 25, 50, task 122)
        std::ifstream ifs(ndjson_path);
        std::string line;
        size_t ndjson_audio_lines = 0;
        bool saw_event41 = false;
        bool saw_rejected = false;
        while (std::getline(ifs, line)) {
            if (line.find("\"cat\":\"AUDIO\"") != std::string::npos) {
                ++ndjson_audio_lines;
                if (line.find("\"id\":41") != std::string::npos) saw_event41 = true;
                if (line.find("\"id\":11,") != std::string::npos ||
                    line.find("\"id\":118,") != std::string::npos ||
                    line.find("\"id\":25,") != std::string::npos ||
                    line.find("\"id\":50,") != std::string::npos) {
                    saw_rejected = true;
                }
            }
        }
        STUTTO_ASSERT(ndjson_audio_lines == 26);
        STUTTO_ASSERT(saw_event41);
        STUTTO_ASSERT(!saw_rejected);
    }

    // 3. Monitor-All mode (target_pid == 0): client render 31/32 do NOT trigger; waiting mode suppresses KS render 38
    {
        FlightRecorder recorder(1024);
        TriggerConfig tcfg{};
        tcfg.target_pid = 0;
        tcfg.window_post_ms = 0.0;
        tcfg.cooldown_ms = 0.0;
        tcfg.audio_trigger_enabled = true;
        TriggerEngine engine(tcfg, qpc_freq);

        EtwSessionConfig ecfg{};
        ecfg.enable_audio = true;
        EtwSessionManager mgr(recorder, engine, ecfg);
        mgr.set_running_for_test(true);

        const uint64_t ts = get_current_qpc();
        push_audio_zero_alloc(mgr, 123, 31, 20, 9999, 1, ts);
        push_audio_zero_alloc(mgr, 123, 32, 21, 9999, 1, ts + 100);
        STUTTO_ASSERT(engine.current_state() == TriggerState::ARMED);

        // Waiting mode: configured target process not yet running -> KS render 38 must not trigger
        engine.update_target_pid(0, true);
        STUTTO_ASSERT(engine.is_target_waiting());
        push_audio_zero_alloc(mgr, 123, 38, 27, 14716, 8864, ts + 200);
        STUTTO_ASSERT(engine.current_state() == TriggerState::ARMED);

        mgr.set_running_for_test(false);
    }

    std::filesystem::remove_all(test_dir, ec);
    std::cout << "  -> Audio GlitchDetection filtering, NDJSON routing & zero-alloc hot path PASSED.\n";
}

static void test_isr_msi_opcode50_unpacking() {
    std::cout << "[TEST] EtwSessionManager: ISR-MSI opcode 50 unpacking (H-1)...\n";
    const uint64_t qpc_freq = get_qpc_frequency();
    FlightRecorder recorder(1024);
    TriggerConfig trig_cfg{};
    TriggerEngine engine(trig_cfg, qpc_freq);

    EtwSessionConfig cfg{};
    cfg.enable_kernel_dpc = true;
    EtwSessionManager mgr(recorder, engine, cfg);
    mgr.set_running_for_test(true);

    const uint64_t start_qpc = 100000000ULL;
    const uint64_t dur_ticks = ms_to_qpc_delta(2.5, qpc_freq);
    const uint64_t end_qpc = start_qpc + dur_ticks;
    const uint64_t routine_addr = 0xFFFFF80112345678ULL;

    uint8_t payload[16]{};
    std::memcpy(payload + 0, &start_qpc, sizeof(start_qpc));
    std::memcpy(payload + 8, &routine_addr, sizeof(routine_addr));

    EVENT_RECORD ev{};
    ev.UserContext = &mgr;
    ev.EventHeader.ProviderId = PERFINFO_MOF_GUID;
    ev.EventHeader.EventDescriptor.Opcode = KERNEL_OPCODE_ISR_MSI;
    ev.EventHeader.EventDescriptor.Id = KERNEL_OPCODE_ISR_MSI;
    ev.EventHeader.TimeStamp.QuadPart = static_cast<LONGLONG>(end_qpc);
    ev.UserData = payload;
    ev.UserDataLength = sizeof(payload);
    EtwSessionManager::on_event_record(&ev);

    mgr.set_running_for_test(false);

    std::vector<EtwEventRecord> snap;
    recorder.snapshot(start_qpc, end_qpc + 1000, snap);
    STUTTO_ASSERT(snap.size() == 1);
    STUTTO_ASSERT(snap[0].category == static_cast<uint16_t>(EventCategory::ISR));
    STUTTO_ASSERT(snap[0].opcode == KERNEL_OPCODE_ISR_MSI);
    STUTTO_ASSERT(snap[0].payload.routine_addr == routine_addr);
    STUTTO_ASSERT(snap[0].auxiliary_data == routine_addr);
    STUTTO_ASSERT(snap[0].duration_us >= 2490 && snap[0].duration_us <= 2510);
    std::cout << "  -> ISR-MSI opcode 50 unpacking PASSED.\n";
}

static void test_disk_and_hardfault_sentinel_pid_resolution() {
    std::cout << "[TEST] EtwSessionManager: DiskIo & HardFault 0xFFFFFFFF PID resolution (H-6)...\n";
    const uint64_t qpc_freq = get_qpc_frequency();
    FlightRecorder recorder(1024);
    TriggerConfig trig_cfg{};
    TriggerEngine engine(trig_cfg, qpc_freq);

    EtwSessionConfig cfg{};
    cfg.enable_kernel_disk = true;
    cfg.enable_kernel_pagefault = true;
    EtwSessionManager mgr(recorder, engine, cfg);
    mgr.set_running_for_test(true);

    constexpr uint32_t REAL_PID = 4321;
    constexpr uint32_t REAL_TID = 8765;
    const uint64_t t0 = 200000000ULL;

    // Seed tid_to_pid_ via ThreadDCStart (opcode 3)
    {
        uint8_t thread_payload[8]{};
        std::memcpy(thread_payload + 0, &REAL_PID, sizeof(REAL_PID));
        std::memcpy(thread_payload + 4, &REAL_TID, sizeof(REAL_TID));
        EVENT_RECORD ev{};
        ev.UserContext = &mgr;
        ev.EventHeader.ProviderId = THREAD_GUID;
        ev.EventHeader.EventDescriptor.Opcode = KERNEL_OPCODE_THREAD_DCSTART;
        ev.EventHeader.TimeStamp.QuadPart = static_cast<LONGLONG>(t0);
        ev.UserData = thread_payload;
        ev.UserDataLength = sizeof(thread_payload);
        EtwSessionManager::on_event_record(&ev);
    }

    // 1. Paired DiskIo ReadInit (12) + Read (10) with sentinel PID 0xFFFFFFFF
    {
        const uint64_t irp = 0xFFFFAA0011223344ULL;
        const uint64_t init_qpc = t0 + ms_to_qpc_delta(1.0, qpc_freq);
        const uint64_t done_qpc = init_qpc + ms_to_qpc_delta(5.0, qpc_freq);

        uint8_t init_payload[12]{};
        std::memcpy(init_payload + 0, &irp, sizeof(irp));
        std::memcpy(init_payload + 8, &REAL_TID, sizeof(REAL_TID));
        EVENT_RECORD ev_init{};
        ev_init.UserContext = &mgr;
        ev_init.EventHeader.ProviderId = DISK_IO_GUID;
        ev_init.EventHeader.EventDescriptor.Opcode = KERNEL_OPCODE_DISK_READ_INIT;
        ev_init.EventHeader.ProcessId = 0xFFFFFFFFU;
        ev_init.EventHeader.ThreadId = 0xFFFFFFFFU;
        ev_init.EventHeader.TimeStamp.QuadPart = static_cast<LONGLONG>(init_qpc);
        ev_init.UserData = init_payload;
        ev_init.UserDataLength = sizeof(init_payload);
        EtwSessionManager::on_event_record(&ev_init);

        uint8_t done_payload[40]{};
        const uint32_t size_bytes = 65536;
        std::memcpy(done_payload + 8, &size_bytes, sizeof(size_bytes));
        std::memcpy(done_payload + 32, &irp, sizeof(irp));
        EVENT_RECORD ev_done{};
        ev_done.UserContext = &mgr;
        ev_done.EventHeader.ProviderId = DISK_IO_GUID;
        ev_done.EventHeader.EventDescriptor.Opcode = KERNEL_OPCODE_DISK_READ;
        ev_done.EventHeader.ProcessId = 0xFFFFFFFFU;
        ev_done.EventHeader.ThreadId = 0xFFFFFFFFU;
        ev_done.EventHeader.TimeStamp.QuadPart = static_cast<LONGLONG>(done_qpc);
        ev_done.UserData = done_payload;
        ev_done.UserDataLength = sizeof(done_payload);
        EtwSessionManager::on_event_record(&ev_done);
    }

    // 2. Unpaired DiskIo Write (11) with IssuingThreadId @ x64 offset 48 and sentinel PID 0xFFFFFFFF
    {
        const uint64_t irp = 0xFFFFAA0055667788ULL;
        const uint64_t done_qpc = t0 + ms_to_qpc_delta(10.0, qpc_freq);
        uint8_t done_payload[52]{};
        const uint32_t size_bytes = 4096;
        std::memcpy(done_payload + 8, &size_bytes, sizeof(size_bytes));
        std::memcpy(done_payload + 32, &irp, sizeof(irp));
        std::memcpy(done_payload + 48, &REAL_TID, sizeof(REAL_TID));
        EVENT_RECORD ev_done{};
        ev_done.UserContext = &mgr;
        ev_done.EventHeader.ProviderId = DISK_IO_GUID;
        ev_done.EventHeader.EventDescriptor.Opcode = KERNEL_OPCODE_DISK_WRITE;
        ev_done.EventHeader.ProcessId = 0xFFFFFFFFU;
        ev_done.EventHeader.ThreadId = 0xFFFFFFFFU;
        ev_done.EventHeader.TimeStamp.QuadPart = static_cast<LONGLONG>(done_qpc);
        ev_done.UserData = done_payload;
        ev_done.UserDataLength = sizeof(done_payload);
        EtwSessionManager::on_event_record(&ev_done);
    }

    // 3. HardFault (32) with TThreadId @ x64 offset 32 and sentinel PID 0xFFFFFFFF
    {
        const uint64_t fault_start_qpc = t0 + ms_to_qpc_delta(15.0, qpc_freq);
        const uint64_t fault_end_qpc = fault_start_qpc + ms_to_qpc_delta(3.0, qpc_freq);
        const uint64_t file_obj = 0xFFFFBB0099887766ULL;
        const uint32_t byte_count = 32768;
        uint8_t hf_payload[40]{};
        std::memcpy(hf_payload + 0, &fault_start_qpc, sizeof(fault_start_qpc));
        std::memcpy(hf_payload + 24, &file_obj, sizeof(file_obj));
        std::memcpy(hf_payload + 32, &REAL_TID, sizeof(REAL_TID));
        std::memcpy(hf_payload + 36, &byte_count, sizeof(byte_count));

        EVENT_RECORD ev_hf{};
        ev_hf.UserContext = &mgr;
        ev_hf.EventHeader.ProviderId = PAGE_FAULT_GUID;
        ev_hf.EventHeader.EventDescriptor.Opcode = KERNEL_OPCODE_HARDFAULT;
        ev_hf.EventHeader.ProcessId = 0xFFFFFFFFU;
        ev_hf.EventHeader.ThreadId = 0xFFFFFFFFU;
        ev_hf.EventHeader.TimeStamp.QuadPart = static_cast<LONGLONG>(fault_end_qpc);
        ev_hf.UserData = hf_payload;
        ev_hf.UserDataLength = sizeof(hf_payload);
        EtwSessionManager::on_event_record(&ev_hf);
    }

    // 4. Paired DiskIo where Init has sentinel PID and unmapped TID, Completion has valid ctx.pid (R1 #6)
    {
        const uint64_t irp = 0xFFFFAA0099001122ULL;
        const uint32_t unmapped_tid = 55555;
        const uint64_t init_qpc = t0 + ms_to_qpc_delta(20.0, qpc_freq);
        const uint64_t done_qpc = init_qpc + ms_to_qpc_delta(35.0, qpc_freq);

        uint8_t init_payload[12]{};
        std::memcpy(init_payload + 0, &irp, sizeof(irp));
        std::memcpy(init_payload + 8, &unmapped_tid, sizeof(unmapped_tid));
        EVENT_RECORD ev_init{};
        ev_init.UserContext = &mgr;
        ev_init.EventHeader.ProviderId = DISK_IO_GUID;
        ev_init.EventHeader.EventDescriptor.Opcode = KERNEL_OPCODE_DISK_READ_INIT;
        ev_init.EventHeader.ProcessId = 0xFFFFFFFFU;
        ev_init.EventHeader.ThreadId = 0xFFFFFFFFU;
        ev_init.EventHeader.TimeStamp.QuadPart = static_cast<LONGLONG>(init_qpc);
        ev_init.UserData = init_payload;
        ev_init.UserDataLength = sizeof(init_payload);
        EtwSessionManager::on_event_record(&ev_init);

        uint8_t done_payload[40]{};
        const uint32_t size_bytes = 16384;
        std::memcpy(done_payload + 8, &size_bytes, sizeof(size_bytes));
        std::memcpy(done_payload + 32, &irp, sizeof(irp));
        EVENT_RECORD ev_done{};
        ev_done.UserContext = &mgr;
        ev_done.EventHeader.ProviderId = DISK_IO_GUID;
        ev_done.EventHeader.EventDescriptor.Opcode = KERNEL_OPCODE_DISK_READ;
        ev_done.EventHeader.ProcessId = REAL_PID;
        ev_done.EventHeader.ThreadId = 0xFFFFFFFFU;
        ev_done.EventHeader.TimeStamp.QuadPart = static_cast<LONGLONG>(done_qpc);
        ev_done.UserData = done_payload;
        ev_done.UserDataLength = sizeof(done_payload);
        EtwSessionManager::on_event_record(&ev_done);
    }

    // 5. Paired DiskIo where Init has unmapped TID that gets mapped before a 40-byte sentinel Completion (R1 #6)
    {
        const uint64_t irp = 0xFFFFAA0099003344ULL;
        const uint32_t late_tid = 66666;
        const uint32_t late_pid = 9876;
        const uint64_t init_qpc = t0 + ms_to_qpc_delta(60.0, qpc_freq);
        const uint64_t map_qpc = init_qpc + ms_to_qpc_delta(2.0, qpc_freq);
        const uint64_t done_qpc = init_qpc + ms_to_qpc_delta(12.0, qpc_freq);

        uint8_t init_payload[12]{};
        std::memcpy(init_payload + 0, &irp, sizeof(irp));
        std::memcpy(init_payload + 8, &late_tid, sizeof(late_tid));
        EVENT_RECORD ev_init{};
        ev_init.UserContext = &mgr;
        ev_init.EventHeader.ProviderId = DISK_IO_GUID;
        ev_init.EventHeader.EventDescriptor.Opcode = KERNEL_OPCODE_DISK_WRITE_INIT;
        ev_init.EventHeader.ProcessId = 0xFFFFFFFFU;
        ev_init.EventHeader.ThreadId = 0xFFFFFFFFU;
        ev_init.EventHeader.TimeStamp.QuadPart = static_cast<LONGLONG>(init_qpc);
        ev_init.UserData = init_payload;
        ev_init.UserDataLength = sizeof(init_payload);
        EtwSessionManager::on_event_record(&ev_init);

        uint8_t thread_payload[8]{};
        std::memcpy(thread_payload + 0, &late_pid, sizeof(late_pid));
        std::memcpy(thread_payload + 4, &late_tid, sizeof(late_tid));
        EVENT_RECORD ev_map{};
        ev_map.UserContext = &mgr;
        ev_map.EventHeader.ProviderId = THREAD_GUID;
        ev_map.EventHeader.EventDescriptor.Opcode = KERNEL_OPCODE_THREAD_START;
        ev_map.EventHeader.TimeStamp.QuadPart = static_cast<LONGLONG>(map_qpc);
        ev_map.UserData = thread_payload;
        ev_map.UserDataLength = sizeof(thread_payload);
        EtwSessionManager::on_event_record(&ev_map);

        uint8_t done_payload[40]{};
        const uint32_t size_bytes = 8192;
        std::memcpy(done_payload + 8, &size_bytes, sizeof(size_bytes));
        std::memcpy(done_payload + 32, &irp, sizeof(irp));
        EVENT_RECORD ev_done{};
        ev_done.UserContext = &mgr;
        ev_done.EventHeader.ProviderId = DISK_IO_GUID;
        ev_done.EventHeader.EventDescriptor.Opcode = KERNEL_OPCODE_DISK_WRITE;
        ev_done.EventHeader.ProcessId = 0xFFFFFFFFU;
        ev_done.EventHeader.ThreadId = 0xFFFFFFFFU;
        ev_done.EventHeader.TimeStamp.QuadPart = static_cast<LONGLONG>(done_qpc);
        ev_done.UserData = done_payload;
        ev_done.UserDataLength = sizeof(done_payload);
        EtwSessionManager::on_event_record(&ev_done);
    }

    mgr.set_running_for_test(false);

    std::vector<EtwEventRecord> snap;
    recorder.snapshot(t0, t0 + ms_to_qpc_delta(100.0, qpc_freq), snap);
    STUTTO_ASSERT(snap.size() == 5);

    // Paired DiskIo Read
    STUTTO_ASSERT(snap[0].category == static_cast<uint16_t>(EventCategory::DISK));
    STUTTO_ASSERT(snap[0].pid == REAL_PID);
    STUTTO_ASSERT(snap[0].tid == REAL_TID);
    STUTTO_ASSERT(snap[0].duration_us >= 4900 && snap[0].duration_us <= 5100);

    // Unpaired DiskIo Write (offset 48)
    STUTTO_ASSERT(snap[1].category == static_cast<uint16_t>(EventCategory::DISK));
    STUTTO_ASSERT(snap[1].pid == REAL_PID);
    STUTTO_ASSERT(snap[1].tid == REAL_TID);
    STUTTO_ASSERT(snap[1].duration_us == 0);

    // HardFault (offset 32)
    STUTTO_ASSERT(snap[2].category == static_cast<uint16_t>(EventCategory::PAGE_FAULT));
    STUTTO_ASSERT(snap[2].pid == REAL_PID);
    STUTTO_ASSERT(snap[2].tid == REAL_TID);
    STUTTO_ASSERT(snap[2].duration_us >= 2900 && snap[2].duration_us <= 3100);

    // Paired DiskIo Read (Init pid=0 -> Completion ctx.pid=REAL_PID)
    STUTTO_ASSERT(snap[3].category == static_cast<uint16_t>(EventCategory::DISK));
    STUTTO_ASSERT(snap[3].pid == REAL_PID);
    STUTTO_ASSERT(snap[3].duration_us >= 34900 && snap[3].duration_us <= 35100);

    // Paired DiskIo Write (Init tid mapped later, 40-byte sentinel Completion)
    STUTTO_ASSERT(snap[4].category == static_cast<uint16_t>(EventCategory::DISK));
    STUTTO_ASSERT(snap[4].pid == 9876);
    STUTTO_ASSERT(snap[4].tid == 66666);
    STUTTO_ASSERT(snap[4].duration_us >= 11900 && snap[4].duration_us <= 12100);

    std::cout << "  -> DiskIo & HardFault 0xFFFFFFFF PID resolution PASSED.\n";
}

static void test_watermark_poison_guards() {
    std::cout << "[TEST] EtwSessionManager: Watermark poison guards (L-5)...\n";
    const uint64_t qpc_freq = get_qpc_frequency();
    FlightRecorder recorder(1024);
    TriggerConfig trig_cfg{};
    TriggerEngine engine(trig_cfg, qpc_freq);

    EtwSessionConfig cfg{};
    cfg.enable_dxgkrnl = true;
    EtwSessionManager mgr(recorder, engine, cfg);
    mgr.set_running_for_test(true);

    // Establish a known valid baseline watermark
    const uint64_t valid_qpc = 50000000ULL;
    {
        EVENT_RECORD ev{};
        ev.UserContext = &mgr;
        ev.EventHeader.ProviderId = DXGKRNL_PROVIDER_GUID;
        ev.EventHeader.EventDescriptor.Task = 11;
        ev.EventHeader.EventDescriptor.Id = 17;
        ev.EventHeader.EventDescriptor.Opcode = 0;
        ev.EventHeader.TimeStamp.QuadPart = static_cast<LONGLONG>(valid_qpc);
        EtwSessionManager::on_event_record(&ev);
    }
    STUTTO_ASSERT(mgr.last_processed_qpc() == valid_qpc);

    // 1. Negative timestamp must NOT poison watermark to uint64_t(-1)
    {
        EVENT_RECORD ev{};
        ev.UserContext = &mgr;
        ev.EventHeader.ProviderId = DXGKRNL_PROVIDER_GUID;
        ev.EventHeader.EventDescriptor.Task = 11;
        ev.EventHeader.EventDescriptor.Id = 17;
        ev.EventHeader.EventDescriptor.Opcode = 0;
        ev.EventHeader.TimeStamp.QuadPart = -12345LL;
        EtwSessionManager::on_event_record(&ev);
    }
    STUTTO_ASSERT(mgr.last_processed_qpc() == valid_qpc);

    // 2. Un-normalizable FILETIME header (sync_utc == 0, sync_qpc == 0 -> norm == 0) must NOT poison watermark
    {
        mgr.update_sync_time_for_test(0, 0);
        EVENT_RECORD ev{};
        ev.UserContext = &mgr;
        ev.EventHeader.ProviderId = DXGKRNL_PROVIDER_GUID;
        ev.EventHeader.EventDescriptor.Task = 11;
        ev.EventHeader.EventDescriptor.Id = 17;
        ev.EventHeader.EventDescriptor.Opcode = 0;
        ev.EventHeader.TimeStamp.QuadPart = static_cast<LONGLONG>(MIN_VALID_FILETIME + 1000000ULL);
        EtwSessionManager::on_event_record(&ev);
    }
    STUTTO_ASSERT(mgr.last_processed_qpc() == valid_qpc);

    mgr.set_running_for_test(false);
    std::cout << "  -> Watermark poison guards PASSED.\n";
}

static void test_try_attach_detach_pid_zero_rejected() {
    std::cout << "[TEST] TriggerEngine: try_attach_pid(0) and try_detach_pid(0) rejected (L-3)...\n";
    TriggerConfig cfg{};
    cfg.target_process_name = "game.exe";
    cfg.target_pid = 0;
    TriggerEngine engine(cfg, get_qpc_frequency());
    STUTTO_ASSERT(engine.is_target_waiting());
    STUTTO_ASSERT(!engine.try_attach_pid(0));
    STUTTO_ASSERT(!engine.try_detach_pid(0));
    STUTTO_ASSERT(engine.is_target_waiting());
    STUTTO_ASSERT(engine.active_target_pid() == 0);
    std::cout << "  -> Zero-PID attach/detach rejection PASSED.\n";
}

static void test_resolve_process_name_invalid_utf8() {
    std::cout << "[TEST] Validating resolve_process_name_to_pid rejects invalid UTF-8 cleanly (M-5)...\n";
    // Isolated invalid UTF-8 lead bytes/continuations produce empty target_wname on strict decode or must never crash/match all
    const std::string invalid_utf8("\xFF\xFE\x80", 3);
    const uint32_t pid = resolve_process_name_to_pid(invalid_utf8);
    STUTTO_ASSERT(pid == 0);
    STUTTO_ASSERT(resolve_process_name_to_pid("") == 0);
    std::cout << "  -> resolve_process_name_to_pid invalid UTF-8 guard PASSED.\n";
}

static void test_etw_error_formatting_and_orphan_pid_parser() {
    std::cout << "[TEST] Validating format_etw_start_error and orphan session PID parser (Issue #5)...\n";

    const uint32_t codes[] = { 0, 5, 87, 183, 1168, 1450, 9999 };
    for (uint32_t code : codes) {
        const std::string msg = format_etw_start_error(code);
        STUTTO_ASSERT(!msg.empty());
        // AGENTS.md §4: zero UTF-8 em dashes in user-facing strings
        STUTTO_ASSERT(msg.find("\xE2\x80\x94") == std::string::npos);
    }
    STUTTO_ASSERT(format_etw_start_error(0) == "Success");
    STUTTO_ASSERT(format_etw_start_error(5).find("Error 5:") != std::string::npos);
    STUTTO_ASSERT(format_etw_start_error(87).find("Error 87:") != std::string::npos);
    STUTTO_ASSERT(format_etw_start_error(183).find("Error 183:") != std::string::npos);
    STUTTO_ASSERT(format_etw_start_error(1168).find("Error 1168:") != std::string::npos);
    const std::string err1450 = format_etw_start_error(1450);
    STUTTO_ASSERT(err1450.find("Error 1450:") != std::string::npos);
    STUTTO_ASSERT(err1450.find("Insufficient system resources") != std::string::npos);
    STUTTO_ASSERT(format_etw_start_error(9999) == "Error 9999");

    auto expect_valid = [](std::wstring_view name, uint32_t expected) {
        uint32_t pid = 9999;
        const bool ok = detail::parse_stuttometer_session_pid(name, pid);
        STUTTO_ASSERT(ok);
        STUTTO_ASSERT(pid == expected);
    };
    auto expect_invalid = [](std::wstring_view name) {
        uint32_t pid = 9999; // Non-zero sentinel verifies parser clears out_pid on failure
        const bool ok = detail::parse_stuttometer_session_pid(name, pid);
        STUTTO_ASSERT(!ok);
        STUTTO_ASSERT(pid == 0);
    };

    expect_valid(L"StuttometerKernelSession_1", 1);
    expect_valid(L"StuttometerUserSession_1", 1);
    expect_valid(L"StuttometerKernelSession_1234", 1234);
    expect_valid(L"StuttometerKernelSession_4294967295", UINT32_MAX);
    expect_valid(L"StuttometerUserSession_4294967295", UINT32_MAX);

    expect_invalid(L"");
    expect_invalid(L"StuttometerKernelSession_0");
    expect_invalid(L"StuttometerUserSession_0");
    expect_invalid(L"StuttometerKernelSession_001234");
    expect_invalid(L"StuttometerUserSession_001234");
    expect_invalid(L"StuttometerKernelSession_0000");
    expect_invalid(L"StuttometerKernelSession_");
    expect_invalid(L"StuttometerUserSession_");
    expect_invalid(L" StuttometerKernelSession_1234");
    expect_invalid(L"StuttometerKernelSession_1234 ");
    expect_invalid(L"StuttometerKernelSession_ 1234");
    expect_invalid(L"StuttometerKernelSession_12 34");
    expect_invalid(L"StuttometerUserSession_1234\t");
    expect_invalid(L"StuttometerKernelSession_+1234");
    expect_invalid(L"StuttometerKernelSession_-1234");
    expect_invalid(L"StuttometerUserSession_+1");
    expect_invalid(L"StuttometerUserSession_-1");
    expect_invalid(L"StuttometerKernelSession_12a4");
    expect_invalid(L"StuttometerUserSession_12a4");
    expect_invalid(L"StuttometerUserSession_abc");
    expect_invalid(L"StuttometerKernelSession_4294967296");
    expect_invalid(L"StuttometerUserSession_4294967296");
    expect_invalid(L"StuttometerKernelSession_12345678901");
    expect_invalid(L"StuttometerUserSession_12345678901");
    expect_invalid(std::wstring_view(L"StuttometerKernelSession_12\0" L"34", 30));
    expect_invalid(std::wstring_view(L"StuttometerUserSession_1234\0", 28));
    expect_invalid(std::wstring_view(L"\0StuttometerKernelSession_1234", 30));
    expect_invalid(L"stuttometerkernelsession_1234");
    expect_invalid(L"STUTTOMETERUSERSESSION_1234");
    expect_invalid(L"StuttometerKernelSESSION_1234");
    expect_invalid(L"NT Kernel Logger");
    expect_invalid(L"OtherSession_1234");

    std::cout << "  -> format_etw_start_error & orphan session PID parser PASSED.\n";
}

static void test_phase1_lifecycle_ingestion_and_target_hardening() {
    std::cout << "[TEST] Validating Phase 1 ETW lifecycle, ingestion, TDH bounds & UTF-16 target hardening...\n";
    const uint64_t qpc_freq = get_qpc_frequency();

    // 1. Concurrent start()/stop() stress on all-disabled config (A-01, A-03)
    {
        EtwSessionConfig empty_cfg{};
        empty_cfg.enable_dxgi = false;
        empty_cfg.enable_audio = false;
        empty_cfg.enable_dxgkrnl = false;
        empty_cfg.enable_dwm_core = false;
        empty_cfg.enable_processor_power = false;
        empty_cfg.enable_antimalware = false;
        empty_cfg.enable_d3d12 = false;
        empty_cfg.enable_kernel_memory = false;
        empty_cfg.enable_kernel_process_events = false;
        empty_cfg.enable_kernel_dpc = false;
        empty_cfg.enable_kernel_disk = false;
        empty_cfg.enable_kernel_cswitch = false;
        empty_cfg.enable_kernel_profile = false;
        empty_cfg.enable_kernel_pagefault = false;

        FlightRecorder recorder(256);
        TriggerConfig tcfg{};
        TriggerEngine engine(tcfg, qpc_freq);
        EtwSessionManager mgr(recorder, engine, empty_cfg);

        std::vector<std::thread> threads;
        for (int i = 0; i < 4; ++i) {
            threads.emplace_back([&mgr, i]() {
                for (int iter = 0; iter < 50; ++iter) {
                    if ((iter + i) % 2 == 0) {
                        (void)mgr.start();
                    } else {
                        mgr.stop();
                    }
                }
            });
        }
        for (auto& t : threads) t.join();
        mgr.stop();
        STUTTO_ASSERT(!mgr.is_running());

        // on_trace_buffer returns FALSE when stopped or null, TRUE when running
        STUTTO_ASSERT(EtwSessionManager::on_trace_buffer(nullptr) == FALSE);
        EVENT_TRACE_LOGFILEW log{};
        log.Context = &mgr;
        STUTTO_ASSERT(EtwSessionManager::on_trace_buffer(&log) == FALSE);
        mgr.set_running_for_test(true);
        STUTTO_ASSERT(EtwSessionManager::on_trace_buffer(&log) == TRUE);
        mgr.set_running_for_test(false);
    }

    // 2. set_ndjson_writer() & prime_sync_time() running-state guards (A-38)
    {
        FlightRecorder recorder(256);
        TriggerConfig tcfg{};
        TriggerEngine engine(tcfg, qpc_freq);
        EtwSessionManager mgr(recorder, engine, EtwSessionConfig{});
        mgr.update_sync_time_for_test(123456789ULL, 987654321ULL);
        mgr.set_running_for_test(true);

        // prime_sync_time must no-op while running
        mgr.prime_sync_time();
        uint64_t out_utc = 0, out_qpc = 0;
        mgr.read_sync_time(out_utc, out_qpc);
        STUTTO_ASSERT(out_utc == 123456789ULL && out_qpc == 987654321ULL);

        // set_ndjson_writer must no-op while running
        const auto tmp_path = std::filesystem::temp_directory_path() / "stutto_phase1_guard_test.ndjson";
        std::error_code ec;
        std::filesystem::remove(tmp_path, ec);
        {
            auto writer = NdjsonWriter::create_for_file(tmp_path, 65536, 1);
            STUTTO_ASSERT(writer != nullptr);
            mgr.set_ndjson_writer(writer.get());
            EVENT_RECORD ev{};
            ev.UserContext = &mgr;
            ev.EventHeader.ProviderId = DXGKRNL_PROVIDER_GUID;
            ev.EventHeader.EventDescriptor.Task = 11;
            ev.EventHeader.EventDescriptor.Id = 17;
            ev.EventHeader.EventDescriptor.Opcode = 0;
            ev.EventHeader.TimeStamp.QuadPart = 10000000LL;
            EtwSessionManager::on_event_record(&ev);
            writer->stop();
        }
        // Only the initial meta line (or empty) should exist, zero DXGKRNL_VSYNCDPC lines
        {
            std::ifstream ifs(tmp_path);
            std::string line;
            while (std::getline(ifs, line)) {
                STUTTO_ASSERT(line.find("DXGKRNL_VSYNCDPC") == std::string::npos);
            }
        }
        std::filesystem::remove(tmp_path, ec);
        mgr.set_running_for_test(false);
    }

    // 3. Fail-closed on negative timestamp & un-normalizable FILETIME (A-05)
    {
        FlightRecorder recorder(256);
        TriggerConfig tcfg{};
        tcfg.target_pid = 4242;
        TriggerEngine engine(tcfg, qpc_freq);
        EtwSessionManager mgr(recorder, engine, EtwSessionConfig{});
        mgr.update_sync_time_for_test(0, 0);
        mgr.set_running_for_test(true);

        uint8_t flip_buf[48]{};
        EVENT_RECORD ev{};
        ev.UserContext = &mgr;
        ev.EventHeader.ProviderId = DXGKRNL_PROVIDER_GUID;
        ev.EventHeader.EventDescriptor.Task = 17;
        ev.EventHeader.EventDescriptor.Id = 116;
        ev.EventHeader.ProcessId = 4242;
        ev.EventHeader.ThreadId = 100;
        ev.UserData = flip_buf;
        ev.UserDataLength = sizeof(flip_buf);

        ev.EventHeader.TimeStamp.QuadPart = -500LL;
        EtwSessionManager::on_event_record(&ev);
        ev.EventHeader.TimeStamp.QuadPart = static_cast<LONGLONG>(MIN_VALID_FILETIME + 50000ULL);
        EtwSessionManager::on_event_record(&ev);

        STUTTO_ASSERT(recorder.current_head() == 0);
        STUTTO_ASSERT(mgr.last_processed_qpc() == 0);
        mgr.set_running_for_test(false);
    }

    // 4. 32-bit header rejection for MMIOFlip, DPC, Disk, HardFault (A-29)
    {
        FlightRecorder recorder(256);
        TriggerConfig tcfg{};
        TriggerEngine engine(tcfg, qpc_freq);
        EtwSessionManager mgr(recorder, engine, EtwSessionConfig{});
        mgr.set_running_for_test(true);

        uint8_t buf[64]{};
        const uint64_t ts = 50000000ULL;

        // MMIOFlip with 32-bit header
        {
            EVENT_RECORD ev{};
            ev.UserContext = &mgr;
            ev.EventHeader.Flags = EVENT_HEADER_FLAG_32_BIT_HEADER;
            ev.EventHeader.ProviderId = DXGKRNL_PROVIDER_GUID;
            ev.EventHeader.EventDescriptor.Task = 17;
            ev.EventHeader.EventDescriptor.Id = 116;
            ev.EventHeader.TimeStamp.QuadPart = static_cast<LONGLONG>(ts);
            ev.UserData = buf;
            ev.UserDataLength = sizeof(buf);
            EtwSessionManager::on_event_record(&ev);
        }
        // DPC with 32-bit header
        {
            uint64_t init_t = ts - 1000;
            uint64_t routine = 0xFFFFF80000001000ULL;
            std::memcpy(buf, &init_t, 8);
            std::memcpy(buf + 8, &routine, 8);
            EVENT_RECORD ev{};
            ev.UserContext = &mgr;
            ev.EventHeader.Flags = EVENT_HEADER_FLAG_32_BIT_HEADER;
            ev.EventHeader.ProviderId = PERFINFO_MOF_GUID;
            ev.EventHeader.EventDescriptor.Opcode = KERNEL_OPCODE_DPC;
            ev.EventHeader.TimeStamp.QuadPart = static_cast<LONGLONG>(ts);
            ev.UserData = buf;
            ev.UserDataLength = 16;
            EtwSessionManager::on_event_record(&ev);
        }
        // Disk Read with 32-bit header
        {
            EVENT_RECORD ev{};
            ev.UserContext = &mgr;
            ev.EventHeader.Flags = EVENT_HEADER_FLAG_32_BIT_HEADER;
            ev.EventHeader.ProviderId = DISK_IO_GUID;
            ev.EventHeader.EventDescriptor.Opcode = KERNEL_OPCODE_DISK_READ;
            ev.EventHeader.ProcessId = 1234;
            ev.EventHeader.TimeStamp.QuadPart = static_cast<LONGLONG>(ts);
            ev.UserData = buf;
            ev.UserDataLength = 52;
            EtwSessionManager::on_event_record(&ev);
        }
        // HardFault with 32-bit header
        {
            EVENT_RECORD ev{};
            ev.UserContext = &mgr;
            ev.EventHeader.Flags = EVENT_HEADER_FLAG_32_BIT_HEADER;
            ev.EventHeader.ProviderId = PAGE_FAULT_GUID;
            ev.EventHeader.EventDescriptor.Opcode = KERNEL_OPCODE_HARDFAULT;
            ev.EventHeader.ProcessId = 1234;
            ev.EventHeader.TimeStamp.QuadPart = static_cast<LONGLONG>(ts);
            ev.UserData = buf;
            ev.UserDataLength = 40;
            EtwSessionManager::on_event_record(&ev);
        }

        STUTTO_ASSERT(recorder.current_head() == 0);
        mgr.set_running_for_test(false);
    }

    // 5. TDH malformed-buffer parser bounds checks (A-32)
    {
        AudioGlitchSchema audio_s{};
        DwmGlitchSchema dwm_s{};
        uint8_t tiny[8]{};
        STUTTO_ASSERT(!detail::parse_audio_glitch_manifest_info(nullptr, 0, audio_s));
        STUTTO_ASSERT(!detail::parse_audio_glitch_manifest_info(tiny, sizeof(tiny), audio_s));
        STUTTO_ASSERT(!detail::parse_dwm_glitch_manifest_info(nullptr, 0, dwm_s));
        STUTTO_ASSERT(!detail::parse_dwm_glitch_manifest_info(tiny, sizeof(tiny), dwm_s));

        // Huge TopLevelPropertyCount exceeding buffer size must fail closed
        std::vector<uint8_t> bad_buf(sizeof(TRACE_EVENT_INFO) + 64, 0);
        auto* tei = reinterpret_cast<TRACE_EVENT_INFO*>(bad_buf.data());
        tei->EventDescriptor.Keyword = dwm_layout::schedule_glitch::KEYWORD;
        tei->TopLevelPropertyCount = 1000000U;
        STUTTO_ASSERT(!detail::parse_dwm_glitch_manifest_info(bad_buf.data(), bad_buf.size(), dwm_s));

        // Misaligned NameOffset must be safely skipped (returns false because required fields missing)
        tei->TopLevelPropertyCount = 1;
        tei->EventPropertyInfoArray[0].Flags = static_cast<PROPERTY_FLAGS>(0);
        tei->EventPropertyInfoArray[0].nonStructType.InType = TDH_INTYPE_UINT32;
        tei->EventPropertyInfoArray[0].count = 1;
        tei->EventPropertyInfoArray[0].NameOffset = static_cast<ULONG>(sizeof(TRACE_EVENT_INFO) + 1); // odd offset
        STUTTO_ASSERT(!detail::parse_dwm_glitch_manifest_info(bad_buf.data(), bad_buf.size(), dwm_s));
    }

    // 6. 0-tick cross-path dedup & clamped_qpc_delta_us overflow (A-33)
    {
        const PresentDeltaResult r = calculate_effective_present_duration(
            50000000ULL, 50000000ULL, 49999000ULL, qpc_freq, PAUSE_CEILING_US, 16.6667, 56, 43);
        STUTTO_ASSERT(r.is_duplicate_present_path);
        STUTTO_ASSERT(!r.is_baseline_reset);

        // Same-path 0-tick stays baseline reset
        const PresentDeltaResult r_same = calculate_effective_present_duration(
            50000000ULL, 50000000ULL, 49999000ULL, qpc_freq, PAUSE_CEILING_US, 16.6667, 43, 43);
        STUTTO_ASSERT(!r_same.is_duplicate_present_path);
        STUTTO_ASSERT(r_same.is_baseline_reset);

        // clamped_qpc_delta_us saturates cap_us > UINT32_MAX to UINT32_MAX
        const uint32_t sat = clamped_qpc_delta_us(UINT64_MAX, 0, 1, UINT64_MAX);
        STUTTO_ASSERT(sat == UINT32_MAX);
    }

    // 7. update_target_pid_and_name() + on_process_launched_utf16() concurrent retarget stress (A-22, A-28)
    {
        TriggerConfig tcfg{};
        tcfg.target_process_name = "alpha.exe";
        tcfg.target_pid = 0;
        TriggerEngine engine(tcfg, qpc_freq);
        STUTTO_ASSERT(engine.is_target_waiting());
        STUTTO_ASSERT(!engine.on_process_launched_utf16(100, L"beta.exe", 50000ULL));

        // Live retarget to "beta" (without .exe)
        engine.update_target_pid_and_name(0, "beta", true);
        STUTTO_ASSERT(engine.is_target_waiting());
        STUTTO_ASSERT(!engine.on_process_launched_utf16(100, L"alpha.exe", 60000ULL));
        STUTTO_ASSERT(engine.on_process_launched_utf16(200, L"BETA.EXE", 70000ULL));
        STUTTO_ASSERT(engine.active_target_pid() == 200);
        STUTTO_ASSERT(!engine.is_target_waiting());

        // Lock-free short-circuit on non-matching PID terminate
        engine.on_process_terminated(999);
        STUTTO_ASSERT(engine.active_target_pid() == 200);
        engine.on_process_terminated(200);
        STUTTO_ASSERT(engine.is_target_waiting());

        // Concurrent retarget + launch + terminate stress
        std::atomic<bool> stop{false};
        std::thread retargeter([&]() {
            for (int i = 0; i < 500; ++i) {
                engine.update_target_pid_and_name(0, (i % 2 == 0) ? "game_a.exe" : "game_b", true);
            }
            stop.store(true, std::memory_order_release);
        });
        std::thread launcher([&]() {
            uint32_t p = 1000;
            while (!stop.load(std::memory_order_acquire)) {
                if (engine.on_process_launched_utf16(p, L"GAME_B.EXE", 100000ULL + p)) {
                    engine.on_process_terminated(p);
                }
                ++p;
            }
        });
        retargeter.join();
        launcher.join();
    }

    std::cout << "  -> Phase 1 lifecycle, ingestion, TDH bounds & UTF-16 target hardening PASSED.\n";
}

static void test_phase2_privilege_and_error_hardening() {
    std::cout << "[TEST] Validating Phase 2 privilege_utils, error formatting & UTF-8 hardening...\n";

    // A-25: Elevated Error 5 message includes anti-cheat / policy hint and zero em dashes
    const std::string err5_elev = format_etw_start_error(ERROR_ACCESS_DENIED, true);
    STUTTO_ASSERT(err5_elev.find("Error 5:") != std::string::npos);
    STUTTO_ASSERT(err5_elev.find("anti-cheat") != std::string::npos);
    STUTTO_ASSERT(err5_elev.find("\xE2\x80\x94") == std::string::npos);

    // Non-elevated Error 5 keeps existing wording
    const std::string err5_std = format_etw_start_error(ERROR_ACCESS_DENIED, false);
    STUTTO_ASSERT(err5_std.find("run as Administrator") != std::string::npos);

    // A-36: Invalid UTF-8 rejected strictly via MB_ERR_INVALID_CHARS
    STUTTO_ASSERT(utf8_to_utf16("\xFF\xFE\x80").empty());
    STUTTO_ASSERT(utf8_to_utf16(std::string_view("\xC0\xAF", 2)).empty());
    STUTTO_ASSERT(utf8_to_utf16("notepad.exe") == L"notepad.exe");

    // A-25: Privilege helper out_err contract & anti-cheat driver hint helper callable safely
    uint32_t priv_err = 0xDEADBEEFU;
    const bool priv_ok = enable_system_profile_privilege(&priv_err);
    if (priv_ok) {
        STUTTO_ASSERT(priv_err == 0);
    } else {
        STUTTO_ASSERT(priv_err != 0xDEADBEEFU);
    }
    const std::string ac_hint = detect_loaded_anticheat_driver_hint();
    STUTTO_ASSERT(ac_hint.find("\xE2\x80\x94") == std::string::npos);

    // TriggerEngine::confirm_attached_pid() and target_transition_epoch() contract
    {
        TriggerConfig tcfg{};
        TriggerEngine engine(tcfg, get_qpc_frequency());
        engine.update_target_pid_and_name(0, "target.exe", true);
        const uint64_t e0 = engine.target_transition_epoch();
        STUTTO_ASSERT(!engine.confirm_attached_pid(0));
        STUTTO_ASSERT(!engine.confirm_attached_pid(1234));
        STUTTO_ASSERT(engine.is_target_waiting()); // confirm_attached_pid must never mutate state

        STUTTO_ASSERT(engine.try_attach_pid(1234));
        const uint64_t e1 = engine.target_transition_epoch();
        STUTTO_ASSERT(e1 == e0 + 1);
        STUTTO_ASSERT(engine.confirm_attached_pid(1234));
        STUTTO_ASSERT(!engine.confirm_attached_pid(5678));

        // Idempotent confirm does not bump epoch
        STUTTO_ASSERT(engine.try_attach_pid(1234));
        STUTTO_ASSERT(engine.target_transition_epoch() == e1);

        STUTTO_ASSERT(engine.try_detach_pid(1234));
        STUTTO_ASSERT(engine.target_transition_epoch() == e1 + 1);
        STUTTO_ASSERT(!engine.confirm_attached_pid(1234));
    }

    // A-34: resolve_process_name_to_pid rejects nonexistent and respects TTL safely
    STUTTO_ASSERT(resolve_process_name_to_pid("stutto_definitely_nonexistent_xyz_999.exe") == 0);
    STUTTO_ASSERT(resolve_process_name_to_pid("") == 0);

    std::cout << "  -> Phase 2 privilege_utils, error formatting & UTF-8 hardening PASSED.\n";
}

static void test_phase8_prewarm_persistent_sessions() {
    std::cout << "[TEST] Validating Phase 8 persistent pre-warm ETW session lifecycle & anti-bleed...\n";
    const uint64_t qpc_freq = get_qpc_frequency();

    // 1. Default/pre-warm constructor starts idle with no active capture bindings
    {
        EtwSessionManager mgr;
        STUTTO_ASSERT(!mgr.is_running());
        STUTTO_ASSERT(!mgr.is_prewarmed());
        STUTTO_ASSERT(!mgr.is_capturing());
        STUTTO_ASSERT(!mgr.is_user_session_active());
        STUTTO_ASSERT(!mgr.is_kernel_session_active());
        STUTTO_ASSERT(!mgr.has_active_capture_bindings_for_test());
    }

    // 2. Narrowed A-38 guard: set_ndjson_writer() & prime_sync_time() work when pre-warmed idle
    //    (running_ == true, capturing_ == false), and no-op while capturing_ == true.
    {
        FlightRecorder rec(256);
        TriggerEngine eng(TriggerConfig{}, qpc_freq);
        EtwSessionManager mgr(rec, eng, EtwSessionConfig{});
        mgr.update_sync_time_for_test(111111ULL, 222222ULL);
        mgr.bind_capture_for_test(&rec, &eng, /*capturing=*/false);
        mgr.set_running_for_test(false);
        // Set running=true while keeping capturing=false to simulate pre-warmed idle state.
        mgr.set_running_for_test(true);
        mgr.bind_capture_for_test(&rec, &eng, /*capturing=*/false);
        mgr.prime_sync_time();
        uint64_t utc1 = 0, qpc1 = 0;
        mgr.read_sync_time(utc1, qpc1);
        STUTTO_ASSERT(utc1 != 111111ULL);
        STUTTO_ASSERT(qpc1 != 222222ULL);

        // Now capturing=true: prime_sync_time must no-op.
        mgr.update_sync_time_for_test(333333ULL, 444444ULL);
        mgr.bind_capture_for_test(&rec, &eng, /*capturing=*/true);
        mgr.prime_sync_time();
        uint64_t utc2 = 0, qpc2 = 0;
        mgr.read_sync_time(utc2, qpc2);
        STUTTO_ASSERT(utc2 == 333333ULL);
        STUTTO_ASSERT(qpc2 == 444444ULL);
        mgr.bind_capture_for_test(nullptr, nullptr, false);
        mgr.set_running_for_test(false);
    }

    // 3. is_*_session_active() & last_processed_qpc() when kernel session handle is present
    //    with 0 kernel providers (minimal tier / DEGRADED_USER_ONLY).
    {
        EtwSessionManager mgr;
        // Synthetic non-zero handles (do NOT call stop() on these; clear before destruction).
        mgr.set_session_handles_for_test(static_cast<TRACEHANDLE>(0x101), static_cast<TRACEHANDLE>(0x202), 5000ULL, 0ULL);
        FlightRecorder rec(256);
        TriggerEngine eng(TriggerConfig{}, qpc_freq);
        mgr.bind_capture_for_test(&rec, &eng, /*capturing=*/true, /*user_prov_active=*/true, /*kernel_prov_active=*/false);
        STUTTO_ASSERT(mgr.is_user_session_active());
        STUTTO_ASSERT(!mgr.is_kernel_session_active());
        // Must return user watermark (5000), NOT stall on min(5000, 0) == 0.
        STUTTO_ASSERT(mgr.last_processed_qpc() == 5000ULL);
        mgr.set_session_handles_for_test(0, 0, 0, 0);
        mgr.bind_capture_for_test(nullptr, nullptr, false);
    }

    // 4. Stale pre-capture_start_qpc_ anti-bleed filter:
    //    - drops pre-capture non-DCStart events (including THREAD_GUID DCEND opcode 4 & non-THREAD opcode 3)
    //    - allows THREAD_GUID Thread_DCStart opcode 3 without advancing watermark when timestamp < start_qpc
    //    - allows FILETIME-normalized timestamps within 2 ms QPC slack
    {
        FlightRecorder rec(256);
        TriggerEngine eng(TriggerConfig{}, qpc_freq);
        EtwSessionManager mgr(rec, eng, EtwSessionConfig{});
        const uint64_t sync_utc = 133500000000000000ULL;
        const uint64_t sync_qpc = 1000ULL * qpc_freq;
        mgr.update_sync_time_for_test(sync_utc, sync_qpc);
        mgr.bind_capture_for_test(&rec, &eng, /*capturing=*/true);
        const uint64_t start_qpc = sync_qpc;
        mgr.set_capture_start_qpc_for_test(start_qpc);

        auto send_rec = [&](const GUID& prov, uint16_t id, uint8_t opcode, int64_t ts, const void* data, uint16_t len) {
            EVENT_RECORD ev{};
            ev.EventHeader.ProviderId = prov;
            ev.EventHeader.EventDescriptor.Id = id;
            ev.EventHeader.EventDescriptor.Opcode = opcode;
            ev.EventHeader.TimeStamp.QuadPart = ts;
            ev.EventHeader.ProcessId = 4242;
            ev.EventHeader.ThreadId = 8484;
            ev.UserData = const_cast<void*>(data);
            ev.UserDataLength = len;
            ev.UserContext = &mgr;
            EtwSessionManager::on_event_record(&ev);
        };

        // Pre-capture DXGKRNL VSyncDPC (opcode 0, < start_qpc) -> dropped
        send_rec(DXGKRNL_PROVIDER_GUID, 17, 0, static_cast<int64_t>(start_qpc - 1000), nullptr, 0);
        // Pre-capture non-THREAD_GUID with opcode 3 -> dropped
        send_rec(DXGI_PROVIDER_GUID, 99, KERNEL_OPCODE_THREAD_DCSTART, static_cast<int64_t>(start_qpc - 1000), nullptr, 0);
        // Pre-capture THREAD_GUID DCEND (opcode 4) -> dropped
        uint32_t th_payload[2] = { 4242U, 8484U };
        send_rec(THREAD_GUID, 0, KERNEL_OPCODE_THREAD_DCEND, static_cast<int64_t>(start_qpc - 1000), th_payload, sizeof(th_payload));
        STUTTO_ASSERT(rec.current_head() == 0);
        STUTTO_ASSERT(mgr.last_processed_qpc() == 0);

        // Pre-capture THREAD_GUID DCSTART (opcode 3) -> accepted for tid_to_pid_, MUST NOT advance watermark
        send_rec(THREAD_GUID, 0, KERNEL_OPCODE_THREAD_DCSTART, static_cast<int64_t>(start_qpc - 5000), th_payload, sizeof(th_payload));
        STUTTO_ASSERT(mgr.last_processed_qpc() == 0);

        // FILETIME-normalized event 1 ms BEFORE start_qpc (within 2 ms slack) -> accepted
        EVENT_RECORD ft_ev{};
        ft_ev.EventHeader.ProviderId = DXGKRNL_PROVIDER_GUID;
        ft_ev.EventHeader.EventDescriptor.Task = 11;
        ft_ev.EventHeader.EventDescriptor.Id = 17;
        ft_ev.EventHeader.EventDescriptor.Opcode = 0;
        ft_ev.EventHeader.TimeStamp.QuadPart = static_cast<int64_t>(sync_utc - 10000ULL); // -1 ms
        ft_ev.EventHeader.ProcessId = 4242;
        ft_ev.EventHeader.ThreadId = 8484;
        ft_ev.UserContext = &mgr;
        EtwSessionManager::on_event_record(&ft_ev);
        STUTTO_ASSERT(rec.current_head() == 1);

        // FILETIME-normalized event 5 ms BEFORE start_qpc (outside 2 ms slack) -> dropped
        ft_ev.EventHeader.TimeStamp.QuadPart = static_cast<int64_t>(sync_utc - 50000ULL); // -5 ms
        EtwSessionManager::on_event_record(&ft_ev);
        STUTTO_ASSERT(rec.current_head() == 1);

        // In-window QPC event -> accepted & advances watermark
        EVENT_RECORD ok_ev{};
        ok_ev.EventHeader.ProviderId = DXGKRNL_PROVIDER_GUID;
        ok_ev.EventHeader.EventDescriptor.Task = 11;
        ok_ev.EventHeader.EventDescriptor.Id = 17;
        ok_ev.EventHeader.EventDescriptor.Opcode = 0;
        ok_ev.EventHeader.TimeStamp.QuadPart = static_cast<int64_t>(start_qpc + 1000);
        ok_ev.EventHeader.ProcessId = 4242;
        ok_ev.EventHeader.ThreadId = 8484;
        ok_ev.UserContext = &mgr;
        EtwSessionManager::on_event_record(&ok_ev);
        STUTTO_ASSERT(rec.current_head() == 2);
        STUTTO_ASSERT(mgr.last_processed_qpc() == start_qpc + 1000);

        mgr.bind_capture_for_test(nullptr, nullptr, false);
    }

    // 5. begin_capture() rollback on all-disabled config clears capturing_ and active pointers
    {
        EtwSessionConfig empty_cfg{};
        empty_cfg.enable_dxgi = false;
        empty_cfg.enable_audio = false;
        empty_cfg.enable_dxgkrnl = false;
        empty_cfg.enable_dwm_core = false;
        empty_cfg.enable_processor_power = false;
        empty_cfg.enable_antimalware = false;
        empty_cfg.enable_d3d12 = false;
        empty_cfg.enable_kernel_memory = false;
        empty_cfg.enable_kernel_process_events = false;
        empty_cfg.enable_kernel_dpc = false;
        empty_cfg.enable_kernel_disk = false;
        empty_cfg.enable_kernel_cswitch = false;
        empty_cfg.enable_kernel_profile = false;
        empty_cfg.enable_kernel_pagefault = false;

        FlightRecorder rec(256);
        TriggerEngine eng(TriggerConfig{}, qpc_freq);
        EtwSessionManager mgr;
        const auto res = mgr.begin_capture(rec, eng, empty_cfg);
        STUTTO_ASSERT(res == SessionStartResult::FAILED);
        STUTTO_ASSERT(!mgr.is_capturing());
        STUTTO_ASSERT(!mgr.has_active_capture_bindings_for_test());
        mgr.shutdown_sessions();
    }

    // 6. Concurrent on_event_record() vs end_capture() callback-drain stress (no UAF, clean re-bind)
    {
        EtwSessionManager mgr;
        for (int cycle = 0; cycle < 10; ++cycle) {
            auto rec = std::make_unique<FlightRecorder>(256);
            auto eng = std::make_unique<TriggerEngine>(TriggerConfig{}, qpc_freq);
            mgr.bind_capture_for_test(rec.get(), eng.get(), /*capturing=*/true, false, false);
            mgr.set_capture_start_qpc_for_test(0);

            std::atomic<bool> stop_prod{false};
            std::thread producer([&]() {
                EVENT_RECORD ev{};
                ev.EventHeader.ProviderId = DXGKRNL_PROVIDER_GUID;
                ev.EventHeader.EventDescriptor.Task = 11;
                ev.EventHeader.EventDescriptor.Id = 17;
                ev.EventHeader.EventDescriptor.Opcode = 0;
                ev.EventHeader.TimeStamp.QuadPart = 1000000 + cycle;
                ev.EventHeader.ProcessId = 100;
                ev.EventHeader.ThreadId = 200;
                ev.UserContext = &mgr;
                while (!stop_prod.load(std::memory_order_relaxed)) {
                    EtwSessionManager::on_event_record(&ev);
                }
            });
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
            mgr.end_capture();
            STUTTO_ASSERT(!mgr.is_capturing());
            STUTTO_ASSERT(!mgr.has_active_capture_bindings_for_test());
            // Destroy recorder & engine while producer may still be looping into on_event_record.
            rec.reset();
            eng.reset();
            stop_prod.store(true, std::memory_order_relaxed);
            producer.join();
        }
    }

    // 7. shutdown_sessions_if_idle() refuses teardown during active capture and succeeds when idle (R1 #8)
    {
        FlightRecorder rec(256);
        TriggerEngine eng(TriggerConfig{}, qpc_freq);
        EtwSessionManager mgr;
        mgr.bind_capture_for_test(&rec, &eng, /*capturing=*/true, true, false);
        STUTTO_ASSERT(!mgr.shutdown_sessions_if_idle());
        STUTTO_ASSERT(mgr.is_capturing());
        STUTTO_ASSERT(mgr.has_active_capture_bindings_for_test());

        mgr.end_capture();
        STUTTO_ASSERT(!mgr.is_capturing());
        STUTTO_ASSERT(!mgr.has_active_capture_bindings_for_test());
        STUTTO_ASSERT(mgr.shutdown_sessions_if_idle());
    }

    // 8. begin_capture() preserves non-zero start error when StartTraceW fails (R1 #4)
    {
        EtwSessionConfig user_only_cfg{};
        user_only_cfg.enable_dxgi = true;
        user_only_cfg.enable_audio = false;
        user_only_cfg.enable_dxgkrnl = false;
        user_only_cfg.enable_dwm_core = false;
        user_only_cfg.enable_processor_power = false;
        user_only_cfg.enable_antimalware = false;
        user_only_cfg.enable_d3d12 = false;
        user_only_cfg.enable_kernel_memory = false;
        user_only_cfg.enable_kernel_process_events = false;
        user_only_cfg.enable_kernel_dpc = false;
        user_only_cfg.enable_kernel_disk = false;
        user_only_cfg.enable_kernel_cswitch = false;
        user_only_cfg.enable_kernel_profile = false;
        user_only_cfg.enable_kernel_pagefault = false;

        FlightRecorder rec(256);
        TriggerEngine eng(TriggerConfig{}, qpc_freq);
        EtwSessionManager mgr;
        const auto res = mgr.begin_capture(rec, eng, user_only_cfg);
        if (res == SessionStartResult::FAILED) {
            STUTTO_ASSERT(mgr.user_start_error() != 0);
        } else {
            STUTTO_ASSERT(res == SessionStartResult::SUCCESS);
            STUTTO_ASSERT(mgr.user_start_error() == 0);
            STUTTO_ASSERT(mgr.kernel_start_error() == 0);
            mgr.end_capture();
        }
        mgr.shutdown_sessions();
    }

    // 9. prewarm_sessions() is a no-op while capturing_ == true (Fix #3)
    {
        FlightRecorder rec(256);
        TriggerEngine eng(TriggerConfig{}, qpc_freq);
        EtwSessionManager mgr;
        mgr.bind_capture_for_test(&rec, &eng, /*capturing=*/true, true, false);
        const auto pw_res = mgr.prewarm_sessions(true);
        STUTTO_ASSERT(pw_res == SessionStartResult::SUCCESS);
        STUTTO_ASSERT(mgr.is_capturing());
        STUTTO_ASSERT(mgr.has_active_capture_bindings_for_test());
        STUTTO_ASSERT(mgr.user_start_error() == 0);
        STUTTO_ASSERT(mgr.kernel_start_error() == 0);
        mgr.end_capture();
        STUTTO_ASSERT(!mgr.is_capturing());
        STUTTO_ASSERT(!mgr.has_active_capture_bindings_for_test());
    }

    // 10. antimalware_paths_ survives end_capture() for post-quiescence correlation and clears on clear_resolved_path_cache() (Fix #7)
    {
        FlightRecorder rec(256);
        TriggerEngine eng(TriggerConfig{}, qpc_freq);
        EtwSessionManager mgr(rec, eng);
        mgr.set_running_for_test(true);

        const GUID act = { 0x11111111, 0x2222, 0x3333, { 0x44, 0x55, 0x66, 0x77, 0x88, 0x99, 0xAA, 0xBB } };
        auto emit_am = [&](uint16_t id, uint8_t opcode, uint64_t qpc, const void* ud, USHORT ud_len) {
            EVENT_RECORD ev{};
            ev.UserContext = &mgr;
            ev.EventHeader.ProviderId = ANTIMALWARE_ENGINE_GUID;
            ev.EventHeader.ActivityId = act;
            ev.EventHeader.Flags = EVENT_HEADER_FLAG_64_BIT_HEADER;
            ev.EventHeader.EventDescriptor.Id = id;
            ev.EventHeader.EventDescriptor.Task = 4;
            ev.EventHeader.EventDescriptor.Version = 1;
            ev.EventHeader.EventDescriptor.Opcode = opcode;
            ev.EventHeader.TimeStamp.QuadPart = static_cast<LONGLONG>(qpc);
            ev.EventHeader.ProcessId = 4444;
            ev.EventHeader.ThreadId = 5555;
            ev.UserData = const_cast<void*>(ud);
            ev.UserDataLength = ud_len;
            EtwSessionManager::on_event_record(&ev);
        };

        std::vector<uint8_t> buf(4, 0);
        const std::wstring path = L"\\Device\\HarddiskVolume3\\Games\\post_stop.bin";
        const auto* p = reinterpret_cast<const uint8_t*>(path.c_str());
        buf.insert(buf.end(), p, p + (path.size() + 1) * sizeof(wchar_t));
        emit_am(5, 1, 1000000ULL, nullptr, 0);
        emit_am(6, 2, 1050000ULL, buf.data(), static_cast<USHORT>(buf.size()));

        uint64_t drops = 0;
        auto snap = rec.snapshot(900000ULL, 1100000ULL, &drops);
        STUTTO_ASSERT(snap.size() == 1);
        STUTTO_ASSERT(snap[0].payload.payload_u64 != 0);

        wchar_t out_path[260]{};
        // No-op while capturing_ == true
        mgr.clear_resolved_path_cache();
        STUTTO_ASSERT(mgr.resolve(snap[0].payload.payload_u64, snap[0].qpc_timestamp, out_path));
        STUTTO_ASSERT(std::wstring_view(out_path) == path);

        mgr.end_capture();

        STUTTO_ASSERT(mgr.resolve(snap[0].payload.payload_u64, snap[0].qpc_timestamp, out_path));
        STUTTO_ASSERT(std::wstring_view(out_path) == path);

        mgr.clear_resolved_path_cache();
        STUTTO_ASSERT(!mgr.resolve(snap[0].payload.payload_u64, snap[0].qpc_timestamp, out_path));
    }

    std::cout << "  -> Phase 8 persistent pre-warm ETW session tests PASSED.\n";
}

// Regression (Fix 4): Paired DiskIo completion with PID=0xFFFFFFFF and issuing_tid=0 must retain
// non-zero duration_us in FlightRecorder and correlate as System Disk I/O (PID 4).
static void test_paired_disk_io_pid_zero_retained() {
    std::cout << "[TEST] Regression (Fix 4): Paired pid==0 System Disk I/O retained...\n";
    const uint64_t qpc_freq = get_qpc_frequency();
    FlightRecorder recorder(1024, qpc_freq);
    TriggerConfig trig_cfg{};
    TriggerEngine engine(trig_cfg, qpc_freq);
    EtwSessionConfig cfg{};
    cfg.enable_kernel_disk = true;
    EtwSessionManager mgr(recorder, engine, cfg);
    mgr.set_running_for_test(true);

    const uint64_t irp = 0xFFFFBB0099887766ULL;
    const uint64_t init_qpc = 10ULL * qpc_freq;
    const uint64_t done_qpc = init_qpc + ms_to_qpc_delta(120.0, qpc_freq);
    const uint32_t zero_tid = 0;

    uint8_t init_payload[12]{};
    std::memcpy(init_payload + 0, &irp, sizeof(irp));
    std::memcpy(init_payload + 8, &zero_tid, sizeof(zero_tid));
    EVENT_RECORD ev_init{};
    ev_init.UserContext = &mgr;
    ev_init.EventHeader.ProviderId = DISK_IO_GUID;
    ev_init.EventHeader.EventDescriptor.Opcode = KERNEL_OPCODE_DISK_READ_INIT;
    ev_init.EventHeader.ProcessId = 0xFFFFFFFFU;
    ev_init.EventHeader.ThreadId = 0xFFFFFFFFU;
    ev_init.EventHeader.TimeStamp.QuadPart = static_cast<LONGLONG>(init_qpc);
    ev_init.UserData = init_payload;
    ev_init.UserDataLength = sizeof(init_payload);
    EtwSessionManager::on_event_record(&ev_init);

    uint8_t done_payload[40]{};
    const uint32_t size_bytes = 131072;
    std::memcpy(done_payload + 8, &size_bytes, sizeof(size_bytes));
    std::memcpy(done_payload + 32, &irp, sizeof(irp));
    EVENT_RECORD ev_done{};
    ev_done.UserContext = &mgr;
    ev_done.EventHeader.ProviderId = DISK_IO_GUID;
    ev_done.EventHeader.EventDescriptor.Opcode = KERNEL_OPCODE_DISK_READ;
    ev_done.EventHeader.ProcessId = 0xFFFFFFFFU;
    ev_done.EventHeader.ThreadId = 0xFFFFFFFFU;
    ev_done.EventHeader.TimeStamp.QuadPart = static_cast<LONGLONG>(done_qpc);
    ev_done.UserData = done_payload;
    ev_done.UserDataLength = sizeof(done_payload);
    EtwSessionManager::on_event_record(&ev_done);

    mgr.set_running_for_test(false);

    std::vector<EtwEventRecord> snap;
    uint64_t drops = 0;
    recorder.snapshot(init_qpc, done_qpc + qpc_freq, snap, &drops);
    bool found_disk = false;
    for (const auto& r : snap) {
        if (static_cast<EventCategory>(r.category) == EventCategory::DISK) {
            found_disk = true;
            STUTTO_ASSERT(r.pid == 0);
            STUTTO_ASSERT(r.duration_us >= 100000U);
        }
    }
    STUTTO_ASSERT(found_disk);
    std::cout << "  -> Paired pid==0 System Disk I/O retained PASSED.\n";
}

// Regression (Fix 10): One-way DXGI 43 -> 56 -> 56 MPO promotion at 400 FPS must not synthesize
// a 5.0ms (2x) frame duration spike, while alternating 43 -> 56 -> 43 -> 56 stays deduplicated.
static void test_dxgi_one_way_mpo_promotion_no_2x_spike() {
    std::cout << "[TEST] Regression (Fix 10): One-way DXGI 43->56->56 promotion @ 400 FPS...\n";
    const uint64_t qpc_freq = get_qpc_frequency();
    FlightRecorder recorder(1024, qpc_freq);
    TriggerConfig trig_cfg{};
    trig_cfg.target_pid = 1234;
    trig_cfg.vblank_interval_ms = 16.67; // 60 Hz -> dup_max_us = 3000 us
    TriggerEngine engine(trig_cfg, qpc_freq);
    EtwSessionManager mgr(recorder, engine);
    mgr.set_running_for_test(true);

    struct DxgiStart64 {
        uint64_t swapchain;
        uint32_t flags;
        uint32_t sync_interval;
    };
    DxgiStart64 start_payload{ 0xCAFE9999ULL, 0U, 0U };
    int32_t stop_ok = 0;
    auto send_dxgi = [&](uint16_t id, uint64_t ts, void* data, uint16_t len) {
        EVENT_RECORD ev{};
        ev.UserContext = &mgr;
        ev.EventHeader.ProviderId = DXGI_PROVIDER_GUID;
        ev.EventHeader.EventDescriptor.Id = id;
        ev.EventHeader.ProcessId = 1234;
        ev.EventHeader.ThreadId = 5678;
        ev.EventHeader.TimeStamp.QuadPart = static_cast<LONGLONG>(ts);
        ev.UserData = data;
        ev.UserDataLength = len;
        EtwSessionManager::on_event_record(&ev);
    };

    const uint64_t t0 = 10ULL * qpc_freq;
    const uint64_t f_ticks = ms_to_qpc_delta(2.5, qpc_freq); // 400 FPS
    const uint64_t api_ticks = ms_to_qpc_delta(0.2, qpc_freq);

    // One-way promotion: 43 -> 56 -> 56 -> 56
    send_dxgi(42, t0, &start_payload, sizeof(start_payload));
    send_dxgi(43, t0 + api_ticks, &stop_ok, sizeof(stop_ok));
    send_dxgi(55, t0 + f_ticks, &start_payload, sizeof(start_payload));
    send_dxgi(56, t0 + f_ticks + api_ticks, &stop_ok, sizeof(stop_ok));
    send_dxgi(55, t0 + 2 * f_ticks, &start_payload, sizeof(start_payload));
    send_dxgi(56, t0 + 2 * f_ticks + api_ticks, &stop_ok, sizeof(stop_ok));
    send_dxgi(55, t0 + 3 * f_ticks, &start_payload, sizeof(start_payload));
    send_dxgi(56, t0 + 3 * f_ticks + api_ticks, &stop_ok, sizeof(stop_ok));

    mgr.set_running_for_test(false);

    std::vector<EtwEventRecord> snap;
    uint64_t drops = 0;
    recorder.snapshot(t0, t0 + 4 * f_ticks, snap, &drops);
    for (const auto& r : snap) {
        if (static_cast<EventCategory>(r.category) == EventCategory::DXGI) {
            STUTTO_ASSERT(r.duration_us < 3500U); // Must NOT synthesize ~5000us spike
        }
    }
    std::cout << "  -> One-way DXGI 43->56->56 promotion @ 400 FPS PASSED.\n";
}

int main() {
    std::cout << "=== Stuttometer ETW Session Manager Tests ===\n";
    try {
        test_session_manager_initial_state();
        test_swapchain_key_and_thread_key_uniqueness();
        test_multithreaded_dxgi_present_pacing();
        test_orphaned_present_stop_fallback();
        test_session_manager_lifecycle_stop();
        test_granular_session_teardown();
        test_resolve_process_name_caching();
        test_fixed_table_tombstone_collision_and_update();
        test_fixed_table_in_place_update();
        test_fixed_table_concurrent_tombstone_stress();
        test_fixed_table_key_zero_rejection();
        test_calculate_effective_present_duration();
        test_packed_atomic_target_state();
        test_trigger_engine_cas_process_attachment();
        test_thread_switch_out_table();
        test_session_manager_insertion_failures();
        test_guid_activity_id_validation();
        test_out_of_order_dwm_debounce_logic();
        test_cswitch_tid_recycling_pid_check();
        test_provider_permutation_config();
        test_environment_self_check_in_memory();
        test_etw_session_ndjson_streaming();
        test_dwm_glitch_deduplication_flag_verification();
        test_clock_resync_seqlock_concurrency();
        test_synthetic_ordered_drain_invariant();
        test_kernel_process_start_image_name_parsing();
        test_trigger_engine_stale_writer_generation_guard();
        test_trigger_engine_stale_writer_concurrent_claimed_race();
        test_working_set_trim_cross_thread_correlation();
        test_mpo_duplicate_path_adversarial_matrix();
        test_dpc_12byte_payload_rejection();
        test_kernel_mof_guid_routing();
        test_dpc_cross_domain_timestamp_translation();
        test_dpc_pre_sync_underflow_guard();
        test_page_fault_all_domain_translations();
        test_hardfault_qpc_header_filetime_payload();
        test_antimalware_userdata_path_extraction();
        test_set_associative_cache_lru_and_crud();
        test_cswitch_target_pid_short_circuit();
        test_kernel_process_start_layout_drift_latch();
        test_nt_thread_tid_to_pid_and_cswitch_sentinel_pid();
        test_ndjson_writer_meta_source_detached_on_destroy_and_rebind();
        test_dxgi_present_32bit_wow64_payload_parsing();
        test_start_initializes_sync_time_and_notifies_ndjson_resync();
        test_hardfault_negative_initial_time_and_filetime_to_qpc_overflow_guards();
        test_trigger_engine_stale_writer_cooldown_and_zero_post_window();
        test_trigger_engine_target_transition_mixed_writer_stress();
        test_build_provider_context_respects_provider_status();
        test_dxgi_nested_and_interleaved_mpo_pairing();
        test_out_of_order_timestamp_non_regression();
        test_dxgi_failed_hresult_present_test_and_sub_us_dedup();
        test_task17_short_payload_page_sat_32bit_d3d12_vidmm_and_zero_alloc();
        test_d3d12_task66_task67_null_and_nested_activity_id();
        test_antimalware_nested_tasks_shared_activity_id();
        test_dwm_drift_latch_and_out_of_order_dedup();
        test_power_event37_longcapinfo_19byte_layout();
        test_kernel_memory_ws_trim_v0_v1_and_nonzero_status_cleanup();
        test_dxgkrnl_vsync_dpc_task11_id17();
        test_dxgi_untargeted_dwm_filtered_from_triggers();
        test_audio_glitch_filtering_routing_and_zero_alloc();
        test_isr_msi_opcode50_unpacking();
        test_disk_and_hardfault_sentinel_pid_resolution();
        test_watermark_poison_guards();
        test_try_attach_detach_pid_zero_rejected();
        test_resolve_process_name_invalid_utf8();
        test_etw_error_formatting_and_orphan_pid_parser();
        test_phase1_lifecycle_ingestion_and_target_hardening();
        test_phase2_privilege_and_error_hardening();
        test_phase8_prewarm_persistent_sessions();
        test_paired_disk_io_pid_zero_retained();
        test_dxgi_one_way_mpo_promotion_no_2x_spike();
        std::cout << ">>> All ETW Session Manager tests PASSED! <<<\n\n";
        return 0;
    } catch (const std::exception& e) {
        std::cerr << "\n[TEST FAILED] Exception: " << e.what() << "\n";
        return 1;
    }
}


