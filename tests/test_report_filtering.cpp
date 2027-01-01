#include "test_common.hpp"
#include "test_alloc_guard.hpp"
#include <limits>
#include <cstdint>
#include <chrono>
#include "stuttometer/privilege_utils.hpp"
#include "stuttometer/filtered_event_ring.hpp"
#include "stuttometer/trigger_engine.hpp"
#include "stuttometer/session_benchmark.hpp"
#include "stuttometer/correlator.hpp"
#include <thread>
#include <vector>
#include <atomic>
#include <iostream>

using namespace stuttometer;

void test_filtered_event_layout() {
    std::cout << "[TEST] Running test_filtered_event_layout...\n";
    static_assert(sizeof(FilteredEvent) == 56, "FilteredEvent must be exactly 56 bytes");
    static_assert(alignof(FilteredEvent) == 8, "FilteredEvent must be 8-byte aligned");
    static_assert(offsetof(FilteredEvent, qpc_timestamp) == 0);
    static_assert(offsetof(FilteredEvent, duration_ms) == 8);
    static_assert(offsetof(FilteredEvent, baseline_avg_ms) == 16);
    static_assert(offsetof(FilteredEvent, spike_ratio) == 24);
    static_assert(offsetof(FilteredEvent, target_pid) == 32);
    static_assert(offsetof(FilteredEvent, target_tid) == 36);
    static_assert(offsetof(FilteredEvent, reason) == 40);
    static_assert(offsetof(FilteredEvent, source) == 42);
    static_assert(offsetof(FilteredEvent, severity) == 44);
    static_assert(offsetof(FilteredEvent, cpu_index) == 45);
    static_assert(offsetof(FilteredEvent, filter_kind) == 46);
    STUTTO_ASSERT(sizeof(FilteredEvent) == 56);
    STUTTO_ASSERT(alignof(FilteredEvent) == 8);
}

void test_spsc_sanity() {
    std::cout << "[TEST] Running test_spsc_sanity...\n";
    FilteredEventRing ring;

    FilteredEvent dummy;
    STUTTO_ASSERT(!ring.pop(dummy)); // Pop on empty returns false

    FilteredEvent ev1{};
    ev1.qpc_timestamp   = 1000000;
    ev1.duration_ms     = 16.6;
    ev1.baseline_avg_ms = 8.3;
    ev1.spike_ratio     = 2.0;
    ev1.target_pid      = 1234;
    ev1.target_tid      = 5678;
    ev1.reason          = static_cast<uint16_t>(TriggerReason::RELATIVE_SPIKE);
    ev1.source          = static_cast<uint16_t>(TriggerSource::DXGI_PRESENT_STUTTER);
    ev1.severity        = static_cast<uint8_t>(MetricSeverity::WARNING);
    ev1.cpu_index       = 3;
    ev1.filter_kind     = static_cast<uint8_t>(FilterKind::SEVERITY_GATE);

    ring.push(ev1);

    FilteredEvent out{};
    STUTTO_ASSERT(ring.pop(out));
    STUTTO_ASSERT(out.qpc_timestamp == 1000000);
    STUTTO_ASSERT(out.duration_ms == 16.6);
    STUTTO_ASSERT(out.baseline_avg_ms == 8.3);
    STUTTO_ASSERT(out.spike_ratio == 2.0);
    STUTTO_ASSERT(out.target_pid == 1234);
    STUTTO_ASSERT(out.target_tid == 5678);
    STUTTO_ASSERT(out.reason == static_cast<uint16_t>(TriggerReason::RELATIVE_SPIKE));
    STUTTO_ASSERT(out.source == static_cast<uint16_t>(TriggerSource::DXGI_PRESENT_STUTTER));
    STUTTO_ASSERT(out.severity == static_cast<uint8_t>(MetricSeverity::WARNING));
    STUTTO_ASSERT(out.cpu_index == 3);
    STUTTO_ASSERT(out.filter_kind == static_cast<uint8_t>(FilterKind::SEVERITY_GATE));

    STUTTO_ASSERT(!ring.pop(dummy)); // Ring is empty again
}

void test_inflight_ticket_hold() {
    std::cout << "[TEST] Running test_inflight_ticket_hold...\n";
    FilteredEventRing ring;

    // Simulate writer having claimed cell 0 (sequence = 1, writing in progress)
    ring.set_cell_sequence_for_test(0, 1);
    ring.set_write_pos_for_test(1);
    ring.set_read_pos_for_test(0);

    FilteredEvent out{};
    bool popped = ring.pop(out);
    STUTTO_ASSERT(!popped);
    STUTTO_ASSERT(ring.get_read_pos_for_test() == 0); // Reader did not advance!

    // Writer finishes writing (sequence = 2, ready)
    FilteredEvent ev{};
    ev.qpc_timestamp = 42;
    ring.set_cell_event_for_test(0, ev);
    ring.set_cell_sequence_for_test(0, 2);

    popped = ring.pop(out);
    STUTTO_ASSERT(popped);
    STUTTO_ASSERT(out.qpc_timestamp == 42);
    STUTTO_ASSERT(ring.get_read_pos_for_test() == 1); // Reader advanced!
}

void test_lapped_cell_drain() {
    std::cout << "[TEST] Running test_lapped_cell_drain...\n";
    FilteredEventRing ring;

    // Cell 0 is lapped by a writer from a later cycle (sequence > expected_ready)
    // For r=0, expected_writing=1, expected_ready=2.
    // Set cell 0 sequence to 10 (a future cycle), and cell 1 sequence to 4 (ready for r=1).
    FilteredEvent ev1{};
    ev1.qpc_timestamp = 999;
    ring.set_cell_event_for_test(1, ev1);

    ring.set_cell_sequence_for_test(0, 10); // Lapped dead cell
    ring.set_cell_sequence_for_test(1, 4);  // Valid ready cell for read index 1
    ring.set_write_pos_for_test(2);
    ring.set_read_pos_for_test(0);

    FilteredEvent out{};
    bool popped = ring.pop(out);
    // Reader should skip cell 0 and drain cell 1
    STUTTO_ASSERT(popped);
    STUTTO_ASSERT(out.qpc_timestamp == 999);
    STUTTO_ASSERT(ring.dropped_filtered() == 1);
    STUTTO_ASSERT(ring.get_read_pos_for_test() == 2);
}

void test_abandoned_ticket_wraparound_recovery() {
    std::cout << "[TEST] Running test_abandoned_ticket_wraparound_recovery...\n";
    FilteredEventRing ring;

    // Set cell 1 ready for r=1 (expected_ready = 4), while cell 0 remains at sequence 0 (< expected_writing 1).
    FilteredEvent ev1{};
    ev1.qpc_timestamp = 777;
    ring.set_cell_event_for_test(1, ev1);
    ring.set_cell_sequence_for_test(0, 0);
    ring.set_cell_sequence_for_test(1, 4);
    ring.set_read_pos_for_test(0);

    // 1. Before wraparound (cur_w - r <= CAPACITY): reader must wait and not advance past r=0.
    ring.set_write_pos_for_test(2);
    FilteredEvent out{};
    STUTTO_ASSERT(!ring.pop(out));
    STUTTO_ASSERT(ring.get_read_pos_for_test() == 0);
    STUTTO_ASSERT(ring.dropped_filtered() == 0);

    ring.set_write_pos_for_test(FilteredEventRing::CAPACITY);
    STUTTO_ASSERT(!ring.pop(out));
    STUTTO_ASSERT(ring.get_read_pos_for_test() == 0);
    STUTTO_ASSERT(ring.dropped_filtered() == 0);

    // 2. After wraparound (cur_w - r > CAPACITY): ticket 0 is definitively lapped; drop and drain cell 1.
    ring.set_write_pos_for_test(FilteredEventRing::CAPACITY + 1);
    STUTTO_ASSERT(ring.pop(out));
    STUTTO_ASSERT(out.qpc_timestamp == 777);
    STUTTO_ASSERT(ring.get_read_pos_for_test() == 2);
    STUTTO_ASSERT(ring.dropped_filtered() == 1);
}

void test_heavily_lapped_fast_forward() {
    std::cout << "[TEST] Running test_heavily_lapped_fast_forward...\n";
    FilteredEventRing ring;

    // Push CAPACITY + 500 events without popping so reader at r=0 is lapped by 500 slots.
    constexpr uint64_t OVERRUN = 500;
    for (uint64_t i = 0; i < FilteredEventRing::CAPACITY + OVERRUN; ++i) {
        FilteredEvent ev{};
        ev.qpc_timestamp = i + 1;
        ring.push(ev);
    }

    // First pop must fast-forward directly to cur_w - CAPACITY (ticket OVERRUN)
    // in a single pass, preserving all CAPACITY newest events and accounting skipped slots.
    FilteredEvent out{};
    STUTTO_ASSERT(ring.pop(out));
    constexpr uint64_t EXPECTED_FIRST_TICKET = OVERRUN;
    STUTTO_ASSERT(out.qpc_timestamp == EXPECTED_FIRST_TICKET + 1);
    STUTTO_ASSERT(ring.get_read_pos_for_test() == EXPECTED_FIRST_TICKET + 1);
    STUTTO_ASSERT(ring.dropped_filtered() == EXPECTED_FIRST_TICKET);

    // Drain remaining CAPACITY - 1 events (tickets 501..755).
    for (uint64_t t = EXPECTED_FIRST_TICKET + 1; t < FilteredEventRing::CAPACITY + OVERRUN; ++t) {
        STUTTO_ASSERT(ring.pop(out));
        STUTTO_ASSERT(out.qpc_timestamp == t + 1);
    }
    STUTTO_ASSERT(!ring.pop(out));
    STUTTO_ASSERT(ring.get_read_pos_for_test() == FilteredEventRing::CAPACITY + OVERRUN);
    STUTTO_ASSERT(ring.dropped_filtered() == EXPECTED_FIRST_TICKET);

    // Also verify seq1 < expected_writing fast-forward when unstarted slot is lapped by > CAPACITY.
    FilteredEventRing ring2;
    constexpr uint64_t JUMP_TARGET = OVERRUN;
    FilteredEvent ev_target{};
    ev_target.qpc_timestamp = 9999;
    ring2.set_cell_event_for_test(JUMP_TARGET, ev_target);
    ring2.set_cell_sequence_for_test(JUMP_TARGET, (JUMP_TARGET * 2) + 2);
    ring2.set_read_pos_for_test(0);
    ring2.set_write_pos_for_test(FilteredEventRing::CAPACITY + OVERRUN);

    FilteredEvent out2{};
    STUTTO_ASSERT(ring2.pop(out2));
    STUTTO_ASSERT(out2.qpc_timestamp == 9999);
    STUTTO_ASSERT(ring2.get_read_pos_for_test() == JUMP_TARGET + 1);
    STUTTO_ASSERT(ring2.dropped_filtered() == JUMP_TARGET);
}

void test_mpsc_concurrency_stress() {
    std::cout << "[TEST] Running test_mpsc_concurrency_stress (4 producers, 4000 total events)...\n";
    FilteredEventRing ring;
    constexpr int NUM_PRODUCERS = 4;
    constexpr int EVENTS_PER_PRODUCER = 1000;
    constexpr int TOTAL_EVENTS = NUM_PRODUCERS * EVENTS_PER_PRODUCER;

    std::atomic<bool> start_signal{false};
    std::atomic<bool> producers_done{false};
    std::vector<std::thread> producers;
    producers.reserve(NUM_PRODUCERS);

    for (int p = 0; p < NUM_PRODUCERS; ++p) {
        producers.emplace_back([&ring, &start_signal, p]() {
            while (!start_signal.load(std::memory_order_acquire)) {
                std::this_thread::yield();
            }
            for (int i = 0; i < EVENTS_PER_PRODUCER; ++i) {
                FilteredEvent ev{};
                const uint64_t val = (static_cast<uint64_t>(p) << 32) | static_cast<uint64_t>(i);
                ev.qpc_timestamp = val;
                ev.duration_ms = static_cast<double>(val) * 1.5;
                ev.baseline_avg_ms = 10.0;
                ev.spike_ratio = 1.0;
                ev.target_pid = static_cast<uint32_t>(p);
                ev.target_tid = static_cast<uint32_t>(i);
                ev.reason = static_cast<uint16_t>(TriggerReason::STATIC_THRESHOLD);
                ev.source = static_cast<uint16_t>(TriggerSource::DXGI_PRESENT_STUTTER);
                ev.severity = static_cast<uint8_t>(MetricSeverity::WARNING);
                ev.cpu_index = static_cast<uint8_t>(p % 8);
                ev.filter_kind = static_cast<uint8_t>(FilterKind::SEVERITY_GATE);
                ring.push(ev);
            }
        });
    }

    uint64_t popped_count = 0;
    uint64_t torn_reads = 0;

    std::thread consumer([&ring, &producers_done, &popped_count, &torn_reads]() {
        FilteredEvent out{};
        while (!producers_done.load(std::memory_order_acquire)) {
            while (ring.pop(out)) {
                ++popped_count;
                // Verify event consistency (0 torn reads)
                const double expected_dur = static_cast<double>(out.qpc_timestamp) * 1.5;
                if (out.duration_ms != expected_dur ||
                    out.target_pid != static_cast<uint32_t>(out.qpc_timestamp >> 32) ||
                    out.target_tid != static_cast<uint32_t>(out.qpc_timestamp & 0xFFFFFFFFULL)) {
                    ++torn_reads;
                }
            }
            std::this_thread::yield();
        }
        // Drain remaining
        while (ring.get_read_pos_for_test() < ring.get_write_pos_for_test()) {
            if (ring.pop(out)) {
                ++popped_count;
                const double expected_dur = static_cast<double>(out.qpc_timestamp) * 1.5;
                if (out.duration_ms != expected_dur ||
                    out.target_pid != static_cast<uint32_t>(out.qpc_timestamp >> 32) ||
                    out.target_tid != static_cast<uint32_t>(out.qpc_timestamp & 0xFFFFFFFFULL)) {
                    ++torn_reads;
                }
            } else {
                std::this_thread::yield();
            }
        }
    });

    start_signal.store(true, std::memory_order_release);

    for (auto& th : producers) {
        th.join();
    }
    producers_done.store(true, std::memory_order_release);
    consumer.join();

    const uint64_t dropped = ring.dropped_filtered();
    std::cout << "  -> Popped: " << popped_count << ", Dropped: " << dropped
              << ", Total accounted: " << (popped_count + dropped)
              << ", write_pos: " << ring.get_write_pos_for_test()
              << ", read_pos: " << ring.get_read_pos_for_test() << "\n";
    STUTTO_ASSERT(torn_reads == 0);
    STUTTO_ASSERT(popped_count + dropped == TOTAL_EVENTS);
}

void test_trigger_engine_preclaim_gate() {
    std::cout << "[TEST] Running test_trigger_engine_preclaim_gate...\n";
    TriggerConfig config{};
    config.present_threshold_ms = 16.67;
    config.min_report_severity = ReportSeverity::WARNING;
    const uint64_t qpc_freq = 10000000;

    TriggerEngine engine(config, qpc_freq);
    STUTTO_ASSERT(engine.filtered_reports() == 0);
    STUTTO_ASSERT(engine.filtered_stall_ms() == 0);

    // Warm up the baseline with 10 normal frames (16.6ms each)
    uint64_t ts = 1000000;
    for (int i = 0; i < 10; ++i) {
        engine.on_dxgi_present(1234, 5678, 16.6, ts);
        ts += 166000;
    }

    // Now introduce a micro-stutter (duration 20.0ms: spike_ratio ~ 1.2x, duration < 1.5*16.67=25ms -> NORMAL)
    // Under min_report_severity == WARNING, this must be filtered!
    bool triggered = engine.on_dxgi_present(1234, 5678, 20.0, ts);
    // Even if detector evaluates it, because severity is NORMAL, the pre-claim gate must filter it
    STUTTO_ASSERT(!triggered);
    STUTTO_ASSERT(engine.current_state() == TriggerState::ARMED);
    STUTTO_ASSERT(engine.suppressed_trigger_count() == 0);
    STUTTO_ASSERT(engine.filtered_reports() == 1);
    STUTTO_ASSERT(engine.filtered_stall_ms() == 20); // 20.0 ms

    FilteredEvent fe{};
    STUTTO_ASSERT(engine.pop_filtered_event(fe));
    STUTTO_ASSERT(fe.filter_kind == static_cast<uint8_t>(FilterKind::SEVERITY_GATE));
    STUTTO_ASSERT(fe.severity == static_cast<uint8_t>(MetricSeverity::NORMAL));
    STUTTO_ASSERT(fe.duration_ms == 20.0);
}

static void test_diagnostic_toggles() {
    std::cout << "[TEST] Running test_diagnostic_toggles...\n";
    const uint64_t qpc_freq = 10000000ULL;
    TriggerConfig config{};
    config.present_threshold_ms = 50.0;
    config.min_report_severity = ReportSeverity::ALL;
    config.enable_relative_spike = false;
    config.enable_kernel_frame_stall = false;
    config.enable_dwm_glitch = false;

    TriggerEngine engine(config, qpc_freq);
    engine.update_target_pid(1234);

    STUTTO_ASSERT(!engine.enable_relative_spike());
    STUTTO_ASSERT(!engine.enable_kernel_frame_stall());
    STUTTO_ASSERT(!engine.enable_dwm_glitch());

    // 1. Ingest DXGI frames: 10 warmup at 16.6ms, then 35ms spike (ratio > 2.0x, but < 50ms static threshold)
    uint64_t ts = 1000000ULL;
    for (int i = 0; i < 10; ++i) {
        engine.on_dxgi_present(1234, 5678, 16.6, ts);
        ts += 166000ULL;
    }
    bool dxgi_trig = engine.on_dxgi_present(1234, 5678, 35.0, ts);
    STUTTO_ASSERT(!dxgi_trig); // Suppressed by enable_relative_spike = false

    // 2. Ingest Kernel frame stall: must be suppressed immediately by enable_kernel_frame_stall = false
    bool kern_trig = engine.on_kernel_frame_stall(1234, 5678, 60.0, ts + 100000ULL, 0, 0);
    STUTTO_ASSERT(!kern_trig);

    // 3. Ingest DWM glitch: must be suppressed immediately by enable_dwm_glitch = false
    bool dwm_trig = engine.on_dwm_glitch(888, 999, 3, 50.0, ts + 200000ULL, 0);
    STUTTO_ASSERT(!dwm_trig);

    std::cout << "  -> Diagnostic toggles verification PASSED.\n";
}

static void test_trigger_engine_judder_filtered_stall_exclusion() {
    std::cout << "[TEST] Running test_trigger_engine_judder_filtered_stall_exclusion...\n";
    const uint64_t qpc_freq = 10000000ULL;
    TriggerConfig config{};
    config.present_threshold_ms = 16.67;
    config.min_report_severity = ReportSeverity::WARNING;

    TriggerEngine engine(config, qpc_freq);
    STUTTO_ASSERT(engine.filtered_reports() == 0);
    STUTTO_ASSERT(engine.filtered_stall_ms() == 0);

    // 1. Ingest relative spike filtered event (20.0ms) -> both count and stall time increment
    engine.record_filtered_event_for_test(
        TriggerSource::DXGI_PRESENT_STUTTER,
        TriggerReason::RELATIVE_SPIKE,
        20.0, 1234, 5678);
    STUTTO_ASSERT(engine.filtered_reports() == 1);
    STUTTO_ASSERT(engine.filtered_stall_ms() == 20);

    // 2. Ingest judder filtered event (2500.0ms) -> count increments, stall time DOES NOT increment
    engine.record_filtered_event_for_test(
        TriggerSource::FRAME_PACING_JUDDER,
        TriggerReason::CADENCE_JUDDER,
        2500.0, 1234, 5678);
    STUTTO_ASSERT(engine.filtered_reports() == 2);
    STUTTO_ASSERT(engine.filtered_stall_ms() == 20); // Remains 20ms, not 2520ms!

    std::cout << "  -> Judder filtered stall exclusion PASSED.\n";
}

static void test_saturating_double_to_unsigned_conversions() {
    std::cout << "[TEST] Running test_saturating_double_to_unsigned_conversions...\n";
    const double qnan = std::numeric_limits<double>::quiet_NaN();
    const double pinf = std::numeric_limits<double>::infinity();
    const double ninf = -std::numeric_limits<double>::infinity();

    STUTTO_ASSERT(stuttometer::saturating_double_to_u32(qnan) == 0);
    STUTTO_ASSERT(stuttometer::saturating_double_to_u32(ninf) == 0);
    STUTTO_ASSERT(stuttometer::saturating_double_to_u32(-5.0) == 0);
    STUTTO_ASSERT(stuttometer::saturating_double_to_u32(pinf) == UINT32_MAX);
    STUTTO_ASSERT(stuttometer::saturating_double_to_u32(1e20) == UINT32_MAX);
    STUTTO_ASSERT(stuttometer::saturating_double_to_u32(42.5) == 42U);

    STUTTO_ASSERT(stuttometer::saturating_double_to_u64(qnan) == 0);
    STUTTO_ASSERT(stuttometer::saturating_double_to_u64(ninf) == 0);
    STUTTO_ASSERT(stuttometer::saturating_double_to_u64(-5.0) == 0);
    STUTTO_ASSERT(stuttometer::saturating_double_to_u64(pinf) == UINT64_MAX);
    STUTTO_ASSERT(stuttometer::saturating_double_to_u64(18446744073709551616.0) == UINT64_MAX);
    STUTTO_ASSERT(stuttometer::saturating_double_to_u64(1e30) == UINT64_MAX);

    STUTTO_ASSERT(stuttometer::ms_to_qpc_delta(qnan, 10000000ULL) == 0);
    STUTTO_ASSERT(stuttometer::ms_to_qpc_delta(-10.0, 10000000ULL) == 0);
    STUTTO_ASSERT(stuttometer::ms_to_qpc_delta(ninf, 10000000ULL) == 0);
    STUTTO_ASSERT(stuttometer::ms_to_qpc_delta(pinf, 10000000ULL) == UINT64_MAX);

    TriggerConfig config{};
    config.min_report_severity = ReportSeverity::WARNING;
    TriggerEngine engine(config, 10000000ULL);
    engine.record_filtered_event_for_test(TriggerSource::DXGI_PRESENT_STUTTER, TriggerReason::RELATIVE_SPIKE, qnan, 1, 1);
    engine.record_filtered_event_for_test(TriggerSource::DXGI_PRESENT_STUTTER, TriggerReason::RELATIVE_SPIKE, -25.0, 1, 1);
    STUTTO_ASSERT(engine.filtered_reports() == 2);
    STUTTO_ASSERT(engine.filtered_stall_ms() == 0);

    std::cout << "  -> Saturating double-to-unsigned conversions PASSED.\n";
}

void test_abandoned_ticket_spin_timeout_no_stall() {
    std::cout << "[TEST] Running test_abandoned_ticket_spin_timeout_no_stall...\n";
    FilteredEventRing ring;

    // Force cell 0 to an odd (in-flight) sequence from an earlier generation,
    // so push() for ticket 0 hits MAX_SPINS and marks ticket 0 explicitly abandoned.
    ring.set_cell_sequence_for_test(0, 1); // odd sequence; wait: writing_seq for w=0 is 1, so start at w=CAPACITY
    ring.set_write_pos_for_test(FilteredEventRing::CAPACITY);
    ring.set_read_pos_for_test(FilteredEventRing::CAPACITY);
    // Slot 0 has odd sequence 1 (< writing_seq for w=256 which is 513) -> push(256) spins and abandons!
    FilteredEvent ev0{};
    ev0.qpc_timestamp = 111;
    ring.push(ev0); // claims w=256, spins on odd seq=1, publishes abandoned_ticket_[0] = 257

    // Next ticket (w=257) lands on slot 1 (even sequence 0) and publishes cleanly.
    FilteredEvent ev1{};
    ev1.qpc_timestamp = 222;
    ring.push(ev1);

    // Even with cur_w - r == 2 (< CAPACITY), pop() must skip abandoned ticket 256 and drain ticket 257!
    FilteredEvent out{};
    STUTTO_ASSERT(ring.pop(out));
    STUTTO_ASSERT(out.qpc_timestamp == 222);
    STUTTO_ASSERT(ring.dropped_filtered() == 1);
    STUTTO_ASSERT(ring.get_read_pos_for_test() == FilteredEventRing::CAPACITY + 2);

    // Verify exact-match (ab == r + 1): a stale earlier-generation abandoned marker (257) in slot 0
    // must NEVER skip a slow in-flight producer for a later generation (r = 2 * CAPACITY = 512).
    const uint64_t next_gen_r = FilteredEventRing::CAPACITY * 2;
    ring.set_read_pos_for_test(next_gen_r);
    ring.set_write_pos_for_test(next_gen_r + 1); // cur_w - r == 1 < CAPACITY
    // Slot 0 still holds seq=1 (< expected_writing = 1025) and stale abandoned_ticket_[0] == 257 (!= 513).
    STUTTO_ASSERT(!ring.pop(out));
    STUTTO_ASSERT(ring.get_read_pos_for_test() == next_gen_r);
    STUTTO_ASSERT(ring.dropped_filtered() == 1);
    std::cout << "  -> Abandoned ticket spin-timeout recovery & exact-match guard PASSED.\n";
}

void test_exact_capacity_burst_zero_drops() {
    std::cout << "[TEST] Running test_exact_capacity_burst_zero_drops...\n";
    FilteredEventRing ring;

    for (uint64_t i = 0; i < FilteredEventRing::CAPACITY; ++i) {
        FilteredEvent ev{};
        ev.qpc_timestamp = 1000 + i;
        ev.target_pid = static_cast<uint32_t>(i);
        ring.push(ev);
    }

    FilteredEvent out{};
    for (uint64_t i = 0; i < FilteredEventRing::CAPACITY; ++i) {
        STUTTO_ASSERT(ring.pop(out));
        STUTTO_ASSERT(out.qpc_timestamp == 1000 + i);
        STUTTO_ASSERT(out.target_pid == static_cast<uint32_t>(i));
    }
    STUTTO_ASSERT(!ring.pop(out));
    STUTTO_ASSERT(ring.dropped_filtered() == 0);
}

void test_single_lap_preserves_oldest_valid_event() {
    std::cout << "[TEST] Running test_single_lap_preserves_oldest_valid_event...\n";
    FilteredEventRing ring;

    for (uint64_t i = 0; i < FilteredEventRing::CAPACITY + 1; ++i) {
        FilteredEvent ev{};
        ev.qpc_timestamp = i + 1;
        ring.push(ev);
    }

    FilteredEvent out{};
    STUTTO_ASSERT(ring.pop(out));
    STUTTO_ASSERT(out.qpc_timestamp == 2); // ticket 1 preserved; only ticket 0 dropped
    STUTTO_ASSERT(ring.dropped_filtered() == 1);

    for (uint64_t i = 2; i < FilteredEventRing::CAPACITY + 1; ++i) {
        STUTTO_ASSERT(ring.pop(out));
        STUTTO_ASSERT(out.qpc_timestamp == i + 1);
    }
    STUTTO_ASSERT(!ring.pop(out));
    STUTTO_ASSERT(ring.dropped_filtered() == 1);
}

void test_full_ring_consecutive_lapped_cells_drains_cleanly() {
    std::cout << "[TEST] Running test_full_ring_consecutive_lapped_cells_drains_cleanly...\n";
    FilteredEventRing ring;

    ring.set_read_pos_for_test(0);
    ring.set_write_pos_for_test(FilteredEventRing::CAPACITY);

    for (size_t i = 0; i < FilteredEventRing::CAPACITY - 1; ++i) {
        ring.set_cell_sequence_for_test(i, 10000); // seq1 > expected_ready, cur_w - r <= CAPACITY
    }
    FilteredEvent ev_last{};
    ev_last.qpc_timestamp = 424242;
    ring.set_cell_event_for_test(FilteredEventRing::CAPACITY - 1, ev_last);
    ring.set_cell_sequence_for_test(
        FilteredEventRing::CAPACITY - 1,
        (FilteredEventRing::CAPACITY - 1) * 2 + 2);

    FilteredEvent out{};
    STUTTO_ASSERT(ring.pop(out));
    STUTTO_ASSERT(out.qpc_timestamp == 424242);
    STUTTO_ASSERT(ring.get_read_pos_for_test() == FilteredEventRing::CAPACITY);
    STUTTO_ASSERT(ring.dropped_filtered() == FilteredEventRing::CAPACITY - 1);
}

void test_mpsc_heavy_overrun_seqlock_integrity() {
    std::cout << "[TEST] Running test_mpsc_heavy_overrun_seqlock_integrity...\n";
    FilteredEventRing ring;
    constexpr int NUM_PRODUCERS = 4;
    constexpr uint64_t EVENTS_PER_PRODUCER = 25000;
    constexpr uint64_t TOTAL_EVENTS = NUM_PRODUCERS * EVENTS_PER_PRODUCER;

    std::atomic<bool> start{false};
    std::atomic<int> done_producers{0};

    std::vector<std::thread> producers;
    producers.reserve(NUM_PRODUCERS);
    for (int p = 0; p < NUM_PRODUCERS; ++p) {
        producers.emplace_back([&, p]() {
            while (!start.load(std::memory_order_acquire)) {
                std::this_thread::yield();
            }
            for (uint64_t i = 1; i <= EVENTS_PER_PRODUCER; ++i) {
                FilteredEvent ev{};
                ev.qpc_timestamp = i;
                ev.duration_ms = static_cast<double>(i) * 0.25;
                ev.baseline_avg_ms = static_cast<double>(p + 1) * 1.5;
                ev.spike_ratio = static_cast<double>(i % 97) * 0.5;
                ev.target_pid = static_cast<uint32_t>(1000 + p);
                ev.target_tid = static_cast<uint32_t>(2000 + (i % 100));
                ev.reason = static_cast<uint16_t>((p * 7 + i) & 0xFFFF);
                ev.source = static_cast<uint16_t>((p + 3) & 0xFFFF);
                ev.severity = static_cast<uint8_t>((i + p) & 0xFF);
                ev.cpu_index = static_cast<uint8_t>(p);
                ev.filter_kind = static_cast<uint8_t>(i & 1);
                ring.push(ev);
            }
            done_producers.fetch_add(1, std::memory_order_release);
        });
    }

    uint64_t popped = 0;
    std::atomic<bool> consumer_error{false};
    std::thread consumer([&]() {
        while (!start.load(std::memory_order_acquire)) {
            std::this_thread::yield();
        }
        auto verify_record = [&](const FilteredEvent& rec) {
            const int p = static_cast<int>(rec.cpu_index);
            const uint64_t i = rec.qpc_timestamp;
            if (p < 0 || p >= NUM_PRODUCERS ||
                i < 1 || i > EVENTS_PER_PRODUCER ||
                rec.target_pid != static_cast<uint32_t>(1000 + p) ||
                rec.target_tid != static_cast<uint32_t>(2000 + (i % 100)) ||
                rec.duration_ms != static_cast<double>(i) * 0.25 ||
                rec.baseline_avg_ms != static_cast<double>(p + 1) * 1.5 ||
                rec.spike_ratio != static_cast<double>(i % 97) * 0.5 ||
                rec.reason != static_cast<uint16_t>((p * 7 + i) & 0xFFFF) ||
                rec.source != static_cast<uint16_t>((p + 3) & 0xFFFF) ||
                rec.severity != static_cast<uint8_t>((i + p) & 0xFF) ||
                rec.filter_kind != static_cast<uint8_t>(i & 1)) {
                consumer_error.store(true, std::memory_order_relaxed);
            }
        };

        FilteredEvent out{};
        while (done_producers.load(std::memory_order_acquire) < NUM_PRODUCERS) {
            if (ring.pop(out)) {
                ++popped;
                verify_record(out);
            } else {
                std::this_thread::sleep_for(std::chrono::microseconds(10));
            }
        }
        while (ring.pop(out)) {
            ++popped;
            verify_record(out);
        }
    });

    start.store(true, std::memory_order_release);
    for (auto& t : producers) t.join();
    consumer.join();

    STUTTO_ASSERT(!consumer_error.load(std::memory_order_relaxed));
    STUTTO_ASSERT(popped + ring.dropped_filtered() == TOTAL_EVENTS);
    STUTTO_ASSERT(ring.dropped_filtered() > 0);
}

void test_push_and_pop_zero_allocations() {
    std::cout << "[TEST] Running test_push_and_pop_zero_allocations...\n";
    FilteredEventRing ring;

    // Verify allocation hook fires when enabled.
    g_allocation_detected = false;
    g_disallow_allocations = true;
    void* volatile probe = ::operator new(32);
    g_disallow_allocations = false;
    ::operator delete(probe);
    STUTTO_ASSERT(g_allocation_detected);

    FilteredEvent ev{};
    ev.qpc_timestamp = 12345;
    FilteredEvent out{};

    g_allocation_detected = false;
    g_disallow_allocations = true;

    // 1. Normal push & pop
    ring.push(ev);
    STUTTO_ASSERT(ring.pop(out));

    // 2. Fast-path stale push drop & lapped pop fast-forward
    for (size_t i = 0; i < FilteredEventRing::CAPACITY + 5; ++i) {
        ring.push(ev);
    }
    STUTTO_ASSERT(ring.pop(out));

    // 3. Spin-timeout abandonment in push & abandoned skip in pop
    const uint64_t r_cur = ring.get_read_pos_for_test();
    ring.set_write_pos_for_test(r_cur);
    ring.set_cell_sequence_for_test(r_cur, (r_cur * 2) + 1); // odd in-flight
    ring.push(ev); // spins 256x and abandons r_cur
    ring.set_cell_sequence_for_test(r_cur, r_cur * 2); // unstarted (< expected_writing)
    STUTTO_ASSERT(!ring.pop(out)); // skips abandoned r_cur

    g_disallow_allocations = false;
    STUTTO_ASSERT(!g_allocation_detected);
}

void test_record_filtered_event_zero_allocations() {
    std::cout << "[TEST] Running test_record_filtered_event_zero_allocations...\n";
    stuttometer::test::verify_alloc_guard_active();

    TriggerConfig cfg{};
    cfg.target_pid = 1234;
    cfg.vblank_interval_ms = DEFAULT_60HZ_VBLANK_MS;
    cfg.min_report_severity = ReportSeverity::WARNING;
    cfg.window_post_ms = 0.0;
    const uint64_t qpc_freq = 10000000ULL;
    TriggerEngine engine(cfg, qpc_freq);

    SessionBenchmark bench(qpc_freq);
    bench.retarget(1234);
    engine.set_benchmark_sink(&bench);

    // Warm up 10 clean DXGI present frames
    uint64_t qpc = 10000000ULL;
    for (int i = 0; i < 10; ++i) {
        qpc += ms_to_qpc_delta(16.666, qpc_freq);
        engine.on_dxgi_present(1234, 1, 16.666, qpc, 100);
    }

    {
        stuttometer::test::ScopedNoAllocGuard guard;
        engine.record_filtered_event_for_test(
            TriggerSource::DXGI_PRESENT_STUTTER, TriggerReason::RELATIVE_SPIKE, 24.0, 1234, 1);
        engine.record_filtered_event_for_test(
            TriggerSource::FRAME_PACING_JUDDER, TriggerReason::CADENCE_JUDDER, 50.0, 1234, 1);
        qpc += ms_to_qpc_delta(24.0, qpc_freq);
        engine.on_dxgi_present(1234, 1, 24.0, qpc, 100);
        engine.on_dwm_glitch(1234, 1, 1, 10.0, qpc + 1000, 0);
        STUTTO_ASSERT(!guard.detected());
    }

    STUTTO_ASSERT(engine.filtered_reports() >= 2);
    auto snap = bench.get_summary();
    STUTTO_ASSERT(snap.minor_stutters >= 2);
    std::cout << "  -> record_filtered_event zero-allocation check PASSED.\n";
}

void test_pop_concurrent_flood_bounded_and_post_drain_exact() {
    std::cout << "[TEST] Running test_pop_concurrent_flood_bounded_and_post_drain_exact...\n";
    FilteredEventRing ring;
    constexpr int NUM_PRODUCERS = 4;
    constexpr uint64_t EVENTS_PER_PRODUCER = 50000;
    constexpr uint64_t TOTAL_EVENTS = NUM_PRODUCERS * EVENTS_PER_PRODUCER;

    std::atomic<bool> start{false};
    std::atomic<int> done_producers{0};

    std::vector<std::thread> producers;
    producers.reserve(NUM_PRODUCERS);
    for (int p = 0; p < NUM_PRODUCERS; ++p) {
        producers.emplace_back([&, p]() {
            while (!start.load(std::memory_order_acquire)) {
                std::this_thread::yield();
            }
            for (uint64_t i = 1; i <= EVENTS_PER_PRODUCER; ++i) {
                FilteredEvent ev{};
                ev.qpc_timestamp = i;
                ev.target_pid = static_cast<uint32_t>(5000 + p);
                ev.target_tid = static_cast<uint32_t>(i & 0xFFFF);
                ev.cpu_index = static_cast<uint8_t>(p);
                ev.duration_ms = static_cast<double>(i) * 0.5;
                ring.push(ev);
            }
            done_producers.fetch_add(1, std::memory_order_release);
        });
    }

    std::atomic<bool> consumer_error{false};
    auto verify_rec = [&](const FilteredEvent& rec) {
        const int p = static_cast<int>(rec.cpu_index);
        const uint64_t i = rec.qpc_timestamp;
        if (p < 0 || p >= NUM_PRODUCERS ||
            i < 1 || i > EVENTS_PER_PRODUCER ||
            rec.target_pid != static_cast<uint32_t>(5000 + p) ||
            rec.target_tid != static_cast<uint32_t>(i & 0xFFFF) ||
            rec.duration_ms != static_cast<double>(i) * 0.5) {
            consumer_error.store(true, std::memory_order_relaxed);
        }
    };

    uint64_t popped = 0;
    const auto t0 = std::chrono::steady_clock::now();
    std::thread consumer([&]() {
        while (!start.load(std::memory_order_acquire)) {
            std::this_thread::yield();
        }
        FilteredEvent out{};
        while (done_producers.load(std::memory_order_acquire) < NUM_PRODUCERS) {
            if (ring.pop(out)) {
                ++popped;
                verify_rec(out);
            }
        }
        while (ring.pop(out)) {
            ++popped;
            verify_rec(out);
        }
    });

    start.store(true, std::memory_order_release);
    for (auto& t : producers) t.join();
    consumer.join();
    const auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - t0).count();

    STUTTO_ASSERT(!consumer_error.load(std::memory_order_relaxed));
    STUTTO_ASSERT(elapsed_ms < 10000);
    STUTTO_ASSERT(popped + ring.dropped_filtered() == TOTAL_EVENTS);
    std::cout << "  -> Concurrent flood bounded (" << elapsed_ms << " ms) & post-drain exact PASSED.\n";
}

void test_abandoned_ticket_monotonic_max_no_regression() {
    std::cout << "[TEST] Running test_abandoned_ticket_monotonic_max_no_regression...\n";
    FilteredEventRing ring;
    ring.set_cell_sequence_for_test(0, 1); // odd in-flight

    // Newer generation w = 2 * CAPACITY marks abandoned_ticket_[0] = 2 * CAPACITY + 1
    FilteredEvent ev_new{};
    ev_new.qpc_timestamp = 2222;
    ring.set_write_pos_for_test(FilteredEventRing::CAPACITY * 2);
    ring.push(ev_new);
    STUTTO_ASSERT(ring.get_abandoned_ticket_for_test(0) == FilteredEventRing::CAPACITY * 2 + 1);

    // Delayed earlier generation w = CAPACITY must NOT regress abandoned_ticket_[0]
    FilteredEvent ev_old{};
    ev_old.qpc_timestamp = 1111;
    ring.set_write_pos_for_test(FilteredEventRing::CAPACITY);
    ring.push(ev_old);
    STUTTO_ASSERT(ring.get_abandoned_ticket_for_test(0) == FilteredEventRing::CAPACITY * 2 + 1);

    // Restore write_pos_ and publish ticket (2 * CAPACITY + 1) on slot 1
    FilteredEvent ev_ok{};
    ev_ok.qpc_timestamp = 3333;
    ring.set_write_pos_for_test(FilteredEventRing::CAPACITY * 2 + 2);
    ring.set_cell_event_for_test(1, ev_ok);
    ring.set_cell_sequence_for_test(1, (FilteredEventRing::CAPACITY * 2 + 1) * 2 + 2);

    // Exact match skips 2 * CAPACITY and drains 2 * CAPACITY + 1
    ring.set_read_pos_for_test(FilteredEventRing::CAPACITY * 2);
    FilteredEvent out{};
    STUTTO_ASSERT(ring.pop(out));
    STUTTO_ASSERT(out.qpc_timestamp == 3333);
    STUTTO_ASSERT(ring.dropped_filtered() == 1);

    // Earlier reader at r = CAPACITY fast-forwards via (cur_w - r) > CAPACITY to safe_r = cur_w - CAPACITY
    ring.set_read_pos_for_test(FilteredEventRing::CAPACITY);
    (void)ring.pop(out);
    STUTTO_ASSERT(ring.get_read_pos_for_test() == FilteredEventRing::CAPACITY + 2);
    STUTTO_ASSERT(ring.dropped_filtered() == 3);
    std::cout << "  -> Abandoned ticket monotonic-max no-regression PASSED.\n";
}

void test_inflight_writing_lapped_fast_forward() {
    std::cout << "[TEST] Running test_inflight_writing_lapped_fast_forward (Case 5)...\n";
    FilteredEventRing ring;

    // Simulate producer P0 stalled mid-write on r = 0 (seq1 == expected_writing == 1)
    ring.set_cell_sequence_for_test(0, 1);
    ring.set_write_pos_for_test(1);
    ring.set_read_pos_for_test(0);

    // Push CAPACITY + 20 newer events while cell[0] stays odd (1)
    const uint64_t extra = FilteredEventRing::CAPACITY + 20;
    for (uint64_t i = 1; i <= extra; ++i) {
        FilteredEvent ev{};
        ev.qpc_timestamp = 10000 + i;
        ring.push(ev);
    }

    // Drain while cell[0].sequence is still 1: must NOT stall at r = 0
    uint64_t drained = 0;
    uint64_t last_ts = 0;
    FilteredEvent out{};
    while (ring.pop(out)) {
        ++drained;
        last_ts = out.qpc_timestamp;
    }
    STUTTO_ASSERT(drained > 0);
    STUTTO_ASSERT(last_ts == 10000 + extra);
    STUTTO_ASSERT(ring.get_read_pos_for_test() == ring.get_write_pos_for_test());
    STUTTO_ASSERT(drained + ring.dropped_filtered() == ring.get_write_pos_for_test());

    // Simulate delayed P0 finishing (even seq = 2); next CAPACITY pushes drain with zero extra drops
    const uint64_t drops_before = ring.dropped_filtered();
    ring.set_cell_sequence_for_test(0, 2);
    for (uint64_t i = 1; i <= FilteredEventRing::CAPACITY; ++i) {
        FilteredEvent ev{};
        ev.qpc_timestamp = 20000 + i;
        ring.push(ev);
    }
    uint64_t drained2 = 0;
    while (ring.pop(out)) {
        ++drained2;
    }
    STUTTO_ASSERT(drained2 == FilteredEventRing::CAPACITY);
    STUTTO_ASSERT(ring.dropped_filtered() == drops_before);
    std::cout << "  -> Mid-write preemption lapped fast-forward (Case 5) PASSED.\n";
}

// Regression (Fix 8): STATIC_ONLY trigger mode must NOT be gated by relative warn_ratio once
// baseline is populated (Frame 0 and Frame 10 must both classify 32ms @ 60Hz as WARNING).
static void test_static_only_severity_not_gated_by_warn_ratio() {
    std::cout << "[TEST] Regression (Fix 8): STATIC_ONLY severity not gated by warn_ratio...\n";
    const uint64_t qpc_freq = 10000000ULL;
    const auto profile = stuttometer::PacingProfile::AUTO_ADAPTIVE;
    const double cfg_warn_ratio = stuttometer::resolve_configured_warn_ratio(
        profile, stuttometer::DEFAULT_SPIKE_MULTIPLIER);

    // Frame 0 (no baseline yet)
    {
        stuttometer::RollingFrameStats stats{};
        stuttometer::reset_frame_stats(stats, 1000);
        auto r = stuttometer::evaluate_frame_pacing(
            stats, 32.0, 2000000ULL, qpc_freq,
            stuttometer::FrameTriggerMode::STATIC_ONLY,
            stuttometer::DEFAULT_SPIKE_MULTIPLIER, stuttometer::DEFAULT_MIN_SPIKE_DELTA_MS,
            false, 0.50, 21.0, profile, 3);
        STUTTO_ASSERT(r.is_stutter);
        STUTTO_ASSERT(r.reason == stuttometer::TriggerReason::STATIC_THRESHOLD);
        STUTTO_ASSERT(r.spike_ratio == 0.0);

        stuttometer::TriggerInfo trig{};
        trig.source = stuttometer::TriggerSource::DXGI_PRESENT_STUTTER;
        trig.reason = r.reason;
        trig.duration_ms = 32.0;
        trig.baseline_avg_ms = r.baseline_avg_ms;
        trig.spike_ratio = r.spike_ratio;
        STUTTO_ASSERT(stuttometer::classify_severity(trig, 16.67, cfg_warn_ratio) == stuttometer::MetricSeverity::WARNING);
    }

    // Frame 10+ (established 60 FPS baseline = 16.67ms; 32ms/16.67ms = 1.92 < 2.0)
    {
        stuttometer::RollingFrameStats stats{};
        stuttometer::reset_frame_stats(stats, 1000);
        uint64_t qpc = 1000000ULL;
        for (int i = 0; i < 16; ++i) {
            qpc += stuttometer::ms_to_qpc_delta(16.67, qpc_freq);
            auto rc = stuttometer::evaluate_frame_pacing(
                stats, 16.67, qpc, qpc_freq,
                stuttometer::FrameTriggerMode::STATIC_ONLY,
                stuttometer::DEFAULT_SPIKE_MULTIPLIER, stuttometer::DEFAULT_MIN_SPIKE_DELTA_MS,
                false, 0.50, 21.0, profile, 3);
            STUTTO_ASSERT(!rc.is_stutter);
        }
        qpc += stuttometer::ms_to_qpc_delta(32.0, qpc_freq);
        auto r = stuttometer::evaluate_frame_pacing(
            stats, 32.0, qpc, qpc_freq,
            stuttometer::FrameTriggerMode::STATIC_ONLY,
            stuttometer::DEFAULT_SPIKE_MULTIPLIER, stuttometer::DEFAULT_MIN_SPIKE_DELTA_MS,
            false, 0.50, 21.0, profile, 3);
        STUTTO_ASSERT(r.is_stutter);
        STUTTO_ASSERT(r.reason == stuttometer::TriggerReason::STATIC_THRESHOLD);
        STUTTO_ASSERT(r.spike_ratio == 0.0);
        STUTTO_ASSERT(r.baseline_avg_ms > 15.0);

        stuttometer::TriggerInfo trig{};
        trig.source = stuttometer::TriggerSource::DXGI_PRESENT_STUTTER;
        trig.reason = r.reason;
        trig.duration_ms = 32.0;
        trig.baseline_avg_ms = r.baseline_avg_ms;
        trig.spike_ratio = r.spike_ratio;
        STUTTO_ASSERT(stuttometer::classify_severity(trig, 16.67, cfg_warn_ratio) == stuttometer::MetricSeverity::WARNING);
    }
    std::cout << "  -> STATIC_ONLY severity consistency PASSED.\n";
}

int main() {
    try {
        test_filtered_event_layout();
        test_spsc_sanity();
        test_inflight_ticket_hold();
        test_lapped_cell_drain();
        test_abandoned_ticket_wraparound_recovery();
        test_heavily_lapped_fast_forward();
        test_mpsc_concurrency_stress();
        test_trigger_engine_preclaim_gate();
        test_diagnostic_toggles();
        test_trigger_engine_judder_filtered_stall_exclusion();
        test_saturating_double_to_unsigned_conversions();
        test_abandoned_ticket_spin_timeout_no_stall();
        test_exact_capacity_burst_zero_drops();
        test_single_lap_preserves_oldest_valid_event();
        test_full_ring_consecutive_lapped_cells_drains_cleanly();
        test_mpsc_heavy_overrun_seqlock_integrity();
        test_push_and_pop_zero_allocations();
        test_record_filtered_event_zero_allocations();
        test_pop_concurrent_flood_bounded_and_post_drain_exact();
        test_abandoned_ticket_monotonic_max_no_regression();
        test_inflight_writing_lapped_fast_forward();
        test_static_only_severity_not_gated_by_warn_ratio();
        std::cout << "[PASS] All test_report_filtering tests passed successfully!\n";
        return 0;
    } catch (const std::exception& ex) {
        std::cerr << "[FAIL] test_report_filtering: " << ex.what() << "\n";
        return 1;
    }
}
