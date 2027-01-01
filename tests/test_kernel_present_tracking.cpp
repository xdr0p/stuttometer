#include "test_common.hpp"
#include "stuttometer/etw_session.hpp"
#include "stuttometer/trigger_engine.hpp"
#include "stuttometer/correlator.hpp"
#include "stuttometer/json_reporter.hpp"
#include "stuttometer/privilege_utils.hpp"
#include "stuttometer/session_benchmark.hpp"
#include "stuttometer/ndjson_writer.hpp"
#include <stuttometer/internal/dxgkrnl_layout.hpp>
#include "stuttometer/internal/transition_thresholds.hpp"
#include <nlohmann/json.hpp>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <unordered_set>

static void test_make_flip_key_distribution() {
    std::cout << "[TEST] Validating make_flip_key hash combiner & injectivity...\n";

    std::unordered_set<uint64_t> keys;
    for (uint32_t vidpn = 0; vidpn < 32; ++vidpn) {
        uint64_t k = stuttometer::make_flip_key(vidpn);
        STUTTO_ASSERT(k != 0);
        STUTTO_ASSERT(keys.find(k) == keys.end());
        keys.insert(k);

        // F2 invariant: allocation pointers must map to identical key for the same VidPn
        uint64_t k_alloc1 = stuttometer::make_flip_key(vidpn, 0x10000ULL);
        uint64_t k_alloc2 = stuttometer::make_flip_key(vidpn, 0x20000ULL);
        STUTTO_ASSERT(k == k_alloc1);
        STUTTO_ASSERT(k_alloc1 == k_alloc2);

        // F10 invariant: Same vidpn, different pid -> distinct keys
        uint64_t k_pid_a = stuttometer::make_flip_key(vidpn, 0, 1000);
        uint64_t k_pid_b = stuttometer::make_flip_key(vidpn, 0, 2000);
        STUTTO_ASSERT(k_pid_a != k_pid_b);

        // F10 invariant: Same vidpn, same pid, different allocation_ptr -> identical keys
        STUTTO_ASSERT(stuttometer::make_flip_key(vidpn, 0x10000, 1000)
                   == stuttometer::make_flip_key(vidpn, 0x20000, 1000));
    }

    std::cout << "  -> Generated " << keys.size() << " unique flip keys with 0 collisions. PASSED.\n";
}

static void test_kernel_frame_stall_trigger_and_upgrade() {
    std::cout << "[TEST] Validating TriggerEngine KERNEL_FRAME_STALL & thread-safe trigger upgrade...\n";

    const uint64_t qpc_freq = stuttometer::get_qpc_frequency();
    stuttometer::TriggerConfig cfg;
    cfg.present_threshold_ms = 5.0; // 200 FPS -> effective threshold = 5.0 + 0.5 = 5.5ms
    cfg.frame_trigger_mode = stuttometer::FrameTriggerMode::STATIC_ONLY;
    cfg.window_pre_ms = 250.0;
    cfg.window_post_ms = 30.0;

    stuttometer::TriggerEngine engine(cfg, qpc_freq);
    const uint64_t base_qpc = stuttometer::get_current_qpc();

    // 1. Normal frame (5.0ms < 5.5ms effective threshold) -> no trigger
    STUTTO_ASSERT(!engine.on_kernel_frame_stall(100, 200, 5.0, base_qpc, 0));
    STUTTO_ASSERT(engine.current_state() == stuttometer::TriggerState::ARMED);

    // 2. Direct GPU frame stall (35.0ms) -> triggers KERNEL_FRAME_STALL
    STUTTO_ASSERT(engine.on_kernel_frame_stall(100, 200, 35.0, base_qpc, 0));
    STUTTO_ASSERT(engine.current_state() == stuttometer::TriggerState::COLLECTING_POST);

    stuttometer::TriggerInfo trig_info;
    uint64_t from_qpc = 0;
    uint64_t to_qpc = 0;

    // Advance past probe-tier post-window (35.0ms >= PROBE_MIN_DURATION_MS 15.0ms -> 350ms probe window)
    const uint64_t poll_qpc = base_qpc + stuttometer::ms_to_qpc_delta(stuttometer::transition_thresholds::PROBE_WINDOW_MS + 10.0, qpc_freq);
    STUTTO_ASSERT(engine.poll_state(poll_qpc, trig_info, from_qpc, to_qpc));
    STUTTO_ASSERT(trig_info.source == stuttometer::TriggerSource::KERNEL_FRAME_STALL);
    STUTTO_ASSERT(trig_info.duration_ms == 35.0);

    // Reset via report completion
    engine.on_report_completed(poll_qpc);
    engine.poll_state(poll_qpc + stuttometer::ms_to_qpc_delta(1100.0, qpc_freq), trig_info, from_qpc, to_qpc);
    STUTTO_ASSERT(engine.current_state() == stuttometer::TriggerState::ARMED);

    // 3. Trigger Upgrade: CPU Present triggers first, GPU Frame Stall arrives during COLLECTING_POST
    const uint64_t base_qpc2 = poll_qpc + stuttometer::ms_to_qpc_delta(1200.0, qpc_freq);
    STUTTO_ASSERT(engine.on_dxgi_present(100, 200, 6.0, base_qpc2, 0, /*cpu_index=*/1));
    STUTTO_ASSERT(engine.current_state() == stuttometer::TriggerState::COLLECTING_POST);

    // GPU stall of 45.0ms arrives during COLLECTING_POST with distinct TID (777) and CPU (5)
    STUTTO_ASSERT(engine.on_kernel_frame_stall(100, /*tid=*/777, 45.0, base_qpc2 + stuttometer::ms_to_qpc_delta(2.0, qpc_freq), 0, /*cpu_index=*/5));

    // Subsequent smaller GPU frame of 10.0ms arrives during COLLECTING_POST -> must NOT overwrite 45.0ms or its TID/CPU
    STUTTO_ASSERT(engine.on_kernel_frame_stall(100, /*tid=*/888, 10.0, base_qpc2 + stuttometer::ms_to_qpc_delta(5.0, qpc_freq), 0, /*cpu_index=*/7));

    // Poll after post-window -> should be safely upgraded to KERNEL_FRAME_STALL with worst-case 45.0ms duration and DxgKrnl TID/CPU
    const uint64_t poll_qpc2 = base_qpc2 + stuttometer::ms_to_qpc_delta(35.0, qpc_freq);
    STUTTO_ASSERT(engine.poll_state(poll_qpc2, trig_info, from_qpc, to_qpc));
    STUTTO_ASSERT(trig_info.source == stuttometer::TriggerSource::KERNEL_FRAME_STALL);
    STUTTO_ASSERT(trig_info.duration_ms == 45.0);
    STUTTO_ASSERT(trig_info.target_tid == 777);
    STUTTO_ASSERT(trig_info.cpu_index == 5);

    // Reset via report completion
    engine.on_report_completed(poll_qpc2);
    engine.poll_state(poll_qpc2 + stuttometer::ms_to_qpc_delta(1100.0, qpc_freq), trig_info, from_qpc, to_qpc);
    STUTTO_ASSERT(engine.current_state() == stuttometer::TriggerState::ARMED);

    // 4. Trigger Non-Downgrade: CPU Present triggers first with large 50.0ms stutter, minor GPU stall of 15.0ms arrives during COLLECTING_POST
    const uint64_t base_qpc3 = poll_qpc2 + stuttometer::ms_to_qpc_delta(1200.0, qpc_freq);
    STUTTO_ASSERT(engine.on_dxgi_present(100, 200, 50.0, base_qpc3, 0, /*cpu_index=*/2));
    STUTTO_ASSERT(engine.current_state() == stuttometer::TriggerState::COLLECTING_POST);

    // Minor GPU stall of 15.0ms arrives during COLLECTING_POST with distinct TID/CPU
    STUTTO_ASSERT(engine.on_kernel_frame_stall(100, /*tid=*/999, 15.0, base_qpc3 + stuttometer::ms_to_qpc_delta(2.0, qpc_freq), 0, /*cpu_index=*/6));

    // Poll after probe-tier post-window (50.0ms >= PROBE_MIN_DURATION_MS 15.0ms -> 350ms probe window)
    const uint64_t poll_qpc3 = base_qpc3 + stuttometer::ms_to_qpc_delta(stuttometer::transition_thresholds::PROBE_WINDOW_MS + 10.0, qpc_freq);
    STUTTO_ASSERT(engine.poll_state(poll_qpc3, trig_info, from_qpc, to_qpc));
    STUTTO_ASSERT(trig_info.source == stuttometer::TriggerSource::DXGI_PRESENT_STUTTER);
    STUTTO_ASSERT(trig_info.duration_ms == 50.0);
    STUTTO_ASSERT(trig_info.target_tid == 200);
    STUTTO_ASSERT(trig_info.cpu_index == 2);

    std::cout << "  -> KERNEL_FRAME_STALL and staged Trigger Upgrade (with non-downgrade guarantee) PASSED.\n";
}

static void test_last_flip_table_lifecycle() {
    std::cout << "[TEST] Validating FixedInFlightTable<LastFlipEntry> lifecycle & eviction...\n";

    stuttometer::FixedInFlightTable<stuttometer::LastFlipEntry, 2048> table;
    const uint64_t qpc1 = 1000000;
    const uint64_t k1 = stuttometer::make_flip_key(0, 0xABCDEF00);

    table.insert(k1, { qpc1, 1234, 5678 });

    stuttometer::LastFlipEntry found{};
    STUTTO_ASSERT(table.lookup(k1, found));
    STUTTO_ASSERT(found.last_flip_qpc == qpc1);
    STUTTO_ASSERT(found.pid == 1234);

    // Evict after max age
    const uint64_t max_age = 500000;
    table.evict_stale(qpc1 + max_age + 100, max_age, [](const stuttometer::LastFlipEntry& e) { return e.last_flip_qpc; });

    stuttometer::LastFlipEntry after_evict{};
    STUTTO_ASSERT(!table.lookup(k1, after_evict));
    STUTTO_ASSERT(table.unpaired_evictions() == 1);

    std::cout << "  -> LastFlipTable insertion, lookup, and stale eviction PASSED.\n";
}

static void test_gpu_pipeline_stall_correlation_and_json() {
    std::cout << "[TEST] Validating gpu_pipeline_stall correlation & JSON export schema...\n";

    const uint64_t qpc_freq = stuttometer::get_qpc_frequency();
    stuttometer::DriverSymbolResolver resolver;
    stuttometer::CorrelationEngine correlator(resolver);
    stuttometer::JsonReporter reporter;

    stuttometer::TriggerInfo trigger;
    trigger.source = stuttometer::TriggerSource::KERNEL_FRAME_STALL;
    trigger.trigger_timestamp_qpc = stuttometer::get_current_qpc();
    trigger.duration_ms = 42.0;
    trigger.target_pid = 1234;
    trigger.target_tid = 5678;

    std::vector<stuttometer::EtwEventRecord> snapshot;
    // Add some DxgKrnl events
    for (int i = 0; i < 5; ++i) {
        stuttometer::EtwEventRecord rec{};
        rec.category = static_cast<uint16_t>(stuttometer::EventCategory::DXGKRNL_MMIOFLIP);
        rec.qpc_timestamp = trigger.trigger_timestamp_qpc - (i * 1000);
        snapshot.push_back(rec);
    }
    {
        stuttometer::EtwEventRecord vsync{};
        vsync.category = static_cast<uint16_t>(stuttometer::EventCategory::DXGKRNL_VSYNCDPC);
        vsync.qpc_timestamp = trigger.trigger_timestamp_qpc;
        snapshot.push_back(vsync);
    }
    {
        stuttometer::EtwEventRecord dwm{};
        dwm.category = static_cast<uint16_t>(stuttometer::EventCategory::DWM_GLITCH);
        dwm.qpc_timestamp = trigger.trigger_timestamp_qpc;
        snapshot.push_back(dwm);
    }

    stuttometer::ProviderContext p_ctx;
    p_ctx.user_dxgkrnl_active = true;
    p_ctx.user_dwm_active = true;

    auto report = correlator.correlate(snapshot, trigger, qpc_freq, p_ctx, 0, 0, 0, 0);

    STUTTO_ASSERT(report.event_counts.dxgkrnl_mmioflip == 5);
    STUTTO_ASSERT(report.event_counts.dxgkrnl_vsyncdpc == 1);
    STUTTO_ASSERT(report.event_counts.dwm_glitch == 1);
    STUTTO_ASSERT(!report.diagnoses.empty());
    STUTTO_ASSERT(report.diagnoses[0].hypothesis == "gpu_pipeline_stall");
    STUTTO_ASSERT(report.diagnoses[0].confidence >= 0.60);

    // Verify JSON serialization contains the new categories
    std::string json_str = reporter.to_json_string(report, false);
    STUTTO_ASSERT(json_str.find("DXGKRNL_MMIOFLIP") != std::string::npos);
    STUTTO_ASSERT(json_str.find("DXGKRNL_VSYNCDPC") != std::string::npos);
    STUTTO_ASSERT(json_str.find("DWM_GLITCH") != std::string::npos);
    STUTTO_ASSERT(json_str.find("user_dxgkrnl") != std::string::npos);
    STUTTO_ASSERT(json_str.find("user_dwm") != std::string::npos);
    STUTTO_ASSERT(json_str.find("gpu_pipeline_stall") != std::string::npos);

    std::cout << "  -> gpu_pipeline_stall correlation and JSON category schema PASSED.\n";
}

static void test_gpu_pre_window_scaling() {
    std::cout << "[TEST] Validating GPU pre-window proportional scaling & bounds...\n";

    const uint64_t qpc_freq = 10000000ULL; // 10 MHz

    // 1. Large pre-window (1000ms): GPU window should scale to 1200ms (not truncated to 500ms)
    {
        stuttometer::TriggerConfig cfg;
        cfg.present_threshold_ms = 10.0;
        cfg.frame_trigger_mode = stuttometer::FrameTriggerMode::STATIC_ONLY;
        cfg.window_pre_ms = 1000.0;
        cfg.window_post_ms = 0.0;
        stuttometer::TriggerEngine engine(cfg, qpc_freq);

        const uint64_t trig_ts = 50000000ULL; // 5.0s
        STUTTO_ASSERT(engine.on_kernel_frame_stall(100, 200, 14.0, trig_ts, 0));

        stuttometer::TriggerInfo info;
        uint64_t from_qpc = 0, to_qpc = 0;
        STUTTO_ASSERT(engine.poll_state(trig_ts, info, from_qpc, to_qpc));
        
        uint64_t expected_delta = stuttometer::ms_to_qpc_delta(1200.0, qpc_freq);
        STUTTO_ASSERT(from_qpc == (trig_ts - expected_delta));
    }

    // 2. Minimum pre-window (50ms): GPU window clamps to 250ms minimum lookback
    {
        stuttometer::TriggerConfig cfg;
        cfg.present_threshold_ms = 10.0;
        cfg.frame_trigger_mode = stuttometer::FrameTriggerMode::STATIC_ONLY;
        cfg.window_pre_ms = 50.0;
        cfg.window_post_ms = 0.0;
        stuttometer::TriggerEngine engine(cfg, qpc_freq);

        const uint64_t trig_ts = 50000000ULL;
        STUTTO_ASSERT(engine.on_kernel_frame_stall(100, 200, 14.0, trig_ts, 0));

        stuttometer::TriggerInfo info;
        uint64_t from_qpc = 0, to_qpc = 0;
        STUTTO_ASSERT(engine.poll_state(trig_ts, info, from_qpc, to_qpc));

        uint64_t expected_delta = stuttometer::ms_to_qpc_delta(250.0, qpc_freq);
        STUTTO_ASSERT(from_qpc == (trig_ts - expected_delta));
    }

    // 3. Default pre-window (250ms): GPU window scales 1.5x to 375ms
    {
        stuttometer::TriggerConfig cfg;
        cfg.present_threshold_ms = 10.0;
        cfg.frame_trigger_mode = stuttometer::FrameTriggerMode::STATIC_ONLY;
        cfg.window_pre_ms = 250.0;
        cfg.window_post_ms = 0.0;
        stuttometer::TriggerEngine engine(cfg, qpc_freq);

        const uint64_t trig_ts = 50000000ULL;
        STUTTO_ASSERT(engine.on_kernel_frame_stall(100, 200, 14.0, trig_ts, 0));

        stuttometer::TriggerInfo info;
        uint64_t from_qpc = 0, to_qpc = 0;
        STUTTO_ASSERT(engine.poll_state(trig_ts, info, from_qpc, to_qpc));

        uint64_t expected_delta = stuttometer::ms_to_qpc_delta(375.0, qpc_freq);
        STUTTO_ASSERT(from_qpc == (trig_ts - expected_delta));
    }

    std::cout << "  -> GPU pre-window proportional scaling (50ms->250ms, 250ms->375ms, 1000ms->1200ms) PASSED.\n";
}

static void test_dwm_glitch_trigger_attribution() {
    std::cout << "[TEST] Validating TriggerEngine DWM_GLITCH attribution & thresholding at 60Hz and 120Hz...\n";

    const uint64_t qpc_freq = stuttometer::get_qpc_frequency();
    stuttometer::TriggerConfig cfg;
    cfg.present_threshold_ms = 16.67; // 60 Hz baseline
    cfg.window_pre_ms = 250.0;
    cfg.window_post_ms = 30.0;
    cfg.target_pid = 4321; // Configured target game PID

    stuttometer::TriggerEngine engine(cfg, qpc_freq);
    const uint64_t base_qpc = stuttometer::get_current_qpc();

    // 1. Duration below effective threshold (16.67 - 0.833 = 15.837ms) -> 14.0ms rejected
    STUTTO_ASSERT(!engine.on_dwm_glitch(888, 999, 1, 14.0, base_qpc, 0));

    // 2. 1-vblank glitch at 60Hz (16.67ms) -> accepted and attributed to target PID 4321, TID 0
    STUTTO_ASSERT(engine.on_dwm_glitch(888, 999, 1, 16.67, base_qpc, 1));

    stuttometer::TriggerInfo info;
    uint64_t from_qpc = 0, to_qpc = 0;
    const uint64_t poll_qpc = base_qpc + stuttometer::ms_to_qpc_delta(stuttometer::transition_thresholds::PROBE_WINDOW_MS + 10.0, qpc_freq);
    STUTTO_ASSERT(engine.poll_state(poll_qpc, info, from_qpc, to_qpc));
    STUTTO_ASSERT(info.source == stuttometer::TriggerSource::DWM_GLITCH);
    STUTTO_ASSERT(info.target_pid == 4321);
    STUTTO_ASSERT(info.target_tid == 0);
    STUTTO_ASSERT(info.duration_ms == 16.67);

    // 3. High refresh rate 120Hz test (explicit vblank_interval_ms = 8.33)
    stuttometer::TriggerConfig cfg120;
    cfg120.present_threshold_ms = 8.33;
    cfg120.vblank_interval_ms = 8.33;
    cfg120.window_pre_ms = 250.0;
    cfg120.window_post_ms = 30.0;
    cfg120.target_pid = 4321;

    stuttometer::TriggerEngine engine120(cfg120, qpc_freq);
    const uint64_t base120_qpc = stuttometer::get_current_qpc();
    // 1-vblank glitch at 120Hz (8.33ms) -> must NOT be dropped!
    STUTTO_ASSERT(engine120.on_dwm_glitch(888, 999, 1, 8.33, base120_qpc, 0));

    std::cout << "  -> DWM_GLITCH target attribution and 1-vblank thresholding (60Hz & 120Hz) PASSED.\n";
}

static void test_trigger_engine_single_emission_guarantee() {
    std::cout << "[TEST] Validating TriggerEngine single-emission contract in FROZEN state...\n";

    const uint64_t qpc_freq = stuttometer::get_qpc_frequency();
    stuttometer::TriggerConfig cfg;
    cfg.present_threshold_ms = 10.0;
    cfg.frame_trigger_mode = stuttometer::FrameTriggerMode::STATIC_ONLY;
    cfg.window_pre_ms = 250.0;
    cfg.window_post_ms = 30.0;
    cfg.cooldown_ms = 500.0;

    stuttometer::TriggerEngine engine(cfg, qpc_freq);
    const uint64_t base_qpc = stuttometer::get_current_qpc();

    // Trigger stutter (14.0 ms < PROBE_MIN_DURATION_MS 15.0 ms -> uses configured 30 ms post-window)
    STUTTO_ASSERT(engine.on_dxgi_present(1234, 5678, 14.0, base_qpc, 0));

    stuttometer::TriggerInfo trig;
    uint64_t from_qpc = 0, to_qpc = 0;
    const uint64_t poll_qpc = base_qpc + stuttometer::ms_to_qpc_delta(stuttometer::transition_thresholds::PROBE_WINDOW_MS + 10.0, qpc_freq);

    // 1st poll -> transitions to FROZEN and returns true
    STUTTO_ASSERT(engine.poll_state(poll_qpc, trig, from_qpc, to_qpc));
    STUTTO_ASSERT(engine.current_state() == stuttometer::TriggerState::FROZEN);

    // 2nd poll in FROZEN state before on_report_completed -> MUST return false (single emission)
    stuttometer::TriggerInfo trig2;
    STUTTO_ASSERT(!engine.poll_state(poll_qpc + 10, trig2, from_qpc, to_qpc));
    STUTTO_ASSERT(!engine.poll_state(poll_qpc + 20, trig2, from_qpc, to_qpc));

    // Complete report
    engine.on_report_completed(poll_qpc + 30);
    STUTTO_ASSERT(engine.current_state() == stuttometer::TriggerState::COOLDOWN);

    // After cooldown expiry, must return to ARMED and accept new triggers
    const uint64_t after_cooldown = poll_qpc + 30 + stuttometer::ms_to_qpc_delta(600.0, qpc_freq);
    STUTTO_ASSERT(!engine.poll_state(after_cooldown, trig, from_qpc, to_qpc));
    STUTTO_ASSERT(engine.current_state() == stuttometer::TriggerState::ARMED);

    STUTTO_ASSERT(engine.on_dxgi_present(1234, 5678, 30.0, after_cooldown, 0));
    std::cout << "  -> Single-emission guarantee in FROZEN state PASSED.\n";
}

static void test_static_trigger_on_pacing_table_exhaustion() {
    std::cout << "[TEST] Validating static threshold trigger fallback on pacing table exhaustion...\n";

    const uint64_t qpc_freq = stuttometer::get_qpc_frequency();
    stuttometer::TriggerConfig cfg;
    cfg.present_threshold_ms = 20.0;
    cfg.window_pre_ms = 250.0;
    cfg.window_post_ms = 30.0;
    cfg.frame_trigger_mode = stuttometer::FrameTriggerMode::STATIC_ONLY;

    stuttometer::TriggerEngine engine(cfg, qpc_freq);
    const uint64_t base_qpc = stuttometer::get_current_qpc();

    // Verify a 50ms frame triggers even with large static thresholds
    bool triggered = engine.on_dxgi_present(9999, 8888, 50.0, base_qpc, 0x99998888ULL);
    STUTTO_ASSERT(triggered);

    stuttometer::TriggerInfo trig;
    uint64_t from_qpc = 0, to_qpc = 0;
    const uint64_t poll_qpc = base_qpc + stuttometer::ms_to_qpc_delta(stuttometer::transition_thresholds::PROBE_WINDOW_MS + 10.0, qpc_freq);
    STUTTO_ASSERT(engine.poll_state(poll_qpc, trig, from_qpc, to_qpc));
    STUTTO_ASSERT(trig.source == stuttometer::TriggerSource::DXGI_PRESENT_STUTTER);
    STUTTO_ASSERT(trig.reason == stuttometer::TriggerReason::STATIC_THRESHOLD);
    STUTTO_ASSERT(trig.duration_ms == 50.0);

    std::cout << "  -> Static threshold trigger fallback PASSED.\n";
}

static void test_dxgkrnl_task17_flip_parsing_and_dwm_filtering() {
    std::cout << "[TEST] Validating DxgKrnl Task 17 (Event 116) offset parsing & DWM filtering...\n";

    stuttometer::FlightRecorder recorder(1024);
    stuttometer::TriggerConfig trig_cfg;
    trig_cfg.target_pid = 5555;
    stuttometer::TriggerEngine engine(trig_cfg, 10000000);

    stuttometer::EtwSessionConfig cfg;
    cfg.enable_dxgkrnl = true;

    stuttometer::EtwSessionManager mgr(recorder, engine, cfg);
    mgr.set_running_for_test(true);

    // Event 116 (Task 17 MMIOFlip) layout:
    // Offset 0:  pDxgAdapter (8 bytes)
    // Offset 8:  VidPnSourceId (4 bytes)
    // Offset 12: FlipSubmitSequence (4 bytes)
    // Offset 16: FlipToDriverAllocation (8 bytes)
    // Offset 24: FlipToPhysicalAddress (8 bytes)
    // Offset 32: FlipToSegmentId (4 bytes)
    // Offset 36: FlipPresentId (4 bytes)
    // Total min length: 40 bytes
    uint8_t payload[48]{};
    const uint32_t expected_vidpn = 2;
    const uint64_t expected_alloc = 0xABCD1234DEADBEEFULL;
    const uint32_t expected_present_id = 4242;

    std::memcpy(payload + stuttometer::dxgkrnl_layout::task17::OFFSET_VIDPN_SOURCE_ID, &expected_vidpn, 4);
    std::memcpy(payload + stuttometer::dxgkrnl_layout::task17::OFFSET_FLIP_TO_DRIVER_ALLOCATION, &expected_alloc, 8);
    std::memcpy(payload + stuttometer::dxgkrnl_layout::task17::OFFSET_FLIP_PRESENT_ID, &expected_present_id, 4);

    // 1. Normal game flip (PID 5555)
    EVENT_RECORD ev_game{};
    ev_game.UserContext = &mgr;
    ev_game.EventHeader.ProviderId = stuttometer::DXGKRNL_PROVIDER_GUID;
    ev_game.EventHeader.EventDescriptor.Task = 17;
    ev_game.EventHeader.EventDescriptor.Id = 116;
    ev_game.EventHeader.ProcessId = 5555;
    ev_game.EventHeader.ThreadId = 1234;
    ev_game.EventHeader.TimeStamp.QuadPart = 10000000;
    ev_game.UserData = payload;
    ev_game.UserDataLength = sizeof(payload);

    stuttometer::EtwSessionManager::on_event_record(&ev_game);

    uint64_t drops = 0;
    auto snap = recorder.snapshot(10000000, 10000000, &drops);
    STUTTO_ASSERT(drops == 0);
    STUTTO_ASSERT(snap.size() == 1);
    STUTTO_ASSERT(snap[0].category == static_cast<uint16_t>(stuttometer::EventCategory::DXGKRNL_MMIOFLIP));
    STUTTO_ASSERT(snap[0].auxiliary_data == expected_alloc);
    STUTTO_ASSERT(snap[0].payload.dxgi.present_flags == expected_vidpn);
    STUTTO_ASSERT(snap[0].payload.dxgi.frame_index == expected_present_id);

    // 2. DWM / System flip (PID 4)
    EVENT_RECORD ev_system{};
    ev_system.UserContext = &mgr;
    ev_system.EventHeader.ProviderId = stuttometer::DXGKRNL_PROVIDER_GUID;
    ev_system.EventHeader.EventDescriptor.Task = 17;
    ev_system.EventHeader.EventDescriptor.Id = 116;
    ev_system.EventHeader.ProcessId = 4; // System / DWM
    ev_system.EventHeader.ThreadId = 5678;
    ev_system.EventHeader.TimeStamp.QuadPart = 10500000; // 50ms later
    ev_system.UserData = payload;
    ev_system.UserDataLength = sizeof(payload);

    stuttometer::EtwSessionManager::on_event_record(&ev_system);

    auto snap2 = recorder.snapshot(10000000, 10500000, &drops);
    STUTTO_ASSERT(snap2.size() == 2); // Pushed to flight recorder
    STUTTO_ASSERT(engine.current_state() == stuttometer::TriggerState::ARMED); // Filtered from engine
    STUTTO_ASSERT(engine.suppressed_trigger_count() == 0);

    mgr.set_running_for_test(false);
    std::cout << "  -> DxgKrnl Task 17 offset parsing & DWM filtering PASSED.\n";
}

static void test_display_refresh_query() {
    std::cout << "[TEST] Validating query_display_refresh_info resilience & fallbacks...\n";

    // 1. Current process / foreground display query (PID 0)
    auto info_zero = stuttometer::query_display_refresh_info(0);
    STUTTO_ASSERT(info_zero.refresh_rate_hz > 0.0);
    STUTTO_ASSERT(info_zero.vblank_interval_ms > 0.0);
    STUTTO_ASSERT(std::abs(info_zero.vblank_interval_ms - (1000.0 / info_zero.refresh_rate_hz)) < 0.01);
    std::cout << "  -> PID 0 resolved: " << info_zero.refresh_rate_hz << " Hz (" 
              << info_zero.vblank_interval_ms << " ms vblank, " 
              << (info_zero.query_succeeded ? "monitor" : "fallback") << ").\n";

    // 2. Non-existent PID (0xFFFFFFFE) -> fallback without crash
    auto info_nonexistent = stuttometer::query_display_refresh_info(0xFFFFFFFE);
    STUTTO_ASSERT(info_nonexistent.refresh_rate_hz > 0.0);
    STUTTO_ASSERT(info_nonexistent.vblank_interval_ms > 0.0);
    STUTTO_ASSERT(std::abs(info_nonexistent.vblank_interval_ms - (1000.0 / info_nonexistent.refresh_rate_hz)) < 0.01);
    std::cout << "  -> PID 0xFFFFFFFE safely resolved: " << info_nonexistent.refresh_rate_hz << " Hz.\n";

    // 3. Current process ID -> safe resolution without crash
    auto info_self = stuttometer::query_display_refresh_info(GetCurrentProcessId());
    STUTTO_ASSERT(info_self.refresh_rate_hz > 0.0);
    STUTTO_ASSERT(info_self.vblank_interval_ms > 0.0);
    STUTTO_ASSERT(std::abs(info_self.vblank_interval_ms - (1000.0 / info_self.refresh_rate_hz)) < 0.01);
    std::cout << "  -> Self PID resolved: " << info_self.refresh_rate_hz << " Hz.\n";

    std::cout << "  -> query_display_refresh_info PASSED.\n";
}

static void test_dwm_pipeline_high_refresh() {
    std::cout << "[TEST] Validating end-to-end DWM pipeline with 240Hz vblank interval...\n";

    constexpr double VBLANK_240HZ_MS = 1000.0 / 240.0; // ~4.16667 ms
    stuttometer::TriggerConfig cfg;
    cfg.present_threshold_ms = 16.67; // User stutter threshold remains 16.67 ms
    cfg.vblank_interval_ms = VBLANK_240HZ_MS; // Physical hardware vblank is ~4.167 ms
    cfg.target_pid = 7777;
    cfg.window_pre_ms = 250.0;
    cfg.window_post_ms = 30.0;

    const uint64_t qpc_freq = 10000000;
    stuttometer::TriggerEngine engine(cfg, qpc_freq);
    STUTTO_ASSERT(std::abs(engine.vblank_interval_ms() - VBLANK_240HZ_MS) < 1e-6);

    const uint64_t base_qpc = stuttometer::get_current_qpc();

    // Sub-threshold glitch (< 3.667 ms) rejected
    STUTTO_ASSERT(!engine.on_dwm_glitch(100, 200, 1, 3.0, base_qpc, 0));

    // Single 240Hz vblank glitch (4.167 ms) accepted even though present_threshold_ms = 16.67 ms!
    STUTTO_ASSERT(engine.on_dwm_glitch(100, 200, 1, VBLANK_240HZ_MS, base_qpc, 0));

    stuttometer::TriggerInfo trig;
    uint64_t from_qpc = 0, to_qpc = 0;
    const uint64_t poll_qpc = stuttometer::get_current_qpc()
                            + stuttometer::ms_to_qpc_delta(35.0, qpc_freq);
    STUTTO_ASSERT(engine.poll_state(poll_qpc, trig, from_qpc, to_qpc));
    STUTTO_ASSERT(trig.source == stuttometer::TriggerSource::DWM_GLITCH);
    STUTTO_ASSERT(trig.target_pid == 7777);
    STUTTO_ASSERT(std::abs(trig.duration_ms - VBLANK_240HZ_MS) < 1e-3);
    STUTTO_ASSERT(std::abs(trig.baseline_avg_ms - VBLANK_240HZ_MS) < 1e-3);
    STUTTO_ASSERT(std::abs(trig.spike_ratio - 1.0) < 1e-3);
    STUTTO_ASSERT(std::abs(trig.baseline_fps - 240.0) < 0.1);

    // Now test full ETW pipeline through EtwSessionManager with synthesized duration
    stuttometer::FlightRecorder recorder(1024);
    stuttometer::TriggerEngine engine2(cfg, qpc_freq);
    stuttometer::EtwSessionConfig etw_cfg;
    etw_cfg.enable_dwm_core = true;

    stuttometer::EtwSessionManager mgr(recorder, engine2, etw_cfg);
    mgr.set_running_for_test(true);

    // Synthesize DWM SCHEDULE_GLITCH event: Task 17, Id 24, Op 0, Ver 0, 3 missed vblanks at 240 Hz
    uint8_t dwm_payload[96]{};
    const uint32_t induced = 0;
    const uint64_t ev_qpc_period = static_cast<uint64_t>(std::llround((VBLANK_240HZ_MS / 1000.0) * qpc_freq));
    const uint64_t t_glitch = ev_qpc_period * 3ULL;
    std::memcpy(dwm_payload + stuttometer::dwm_layout::schedule_glitch::OFFSET_INDUCED, &induced, sizeof(induced));
    std::memcpy(dwm_payload + stuttometer::dwm_layout::schedule_glitch::OFFSET_TGLITCH, &t_glitch, sizeof(t_glitch));
    std::memcpy(dwm_payload + stuttometer::dwm_layout::schedule_glitch::OFFSET_QPC_FREQUENCY, &qpc_freq, sizeof(qpc_freq));
    std::memcpy(dwm_payload + stuttometer::dwm_layout::schedule_glitch::OFFSET_QPC_PERIOD, &ev_qpc_period, sizeof(ev_qpc_period));

    EVENT_RECORD ev_dwm{};
    ev_dwm.UserContext = &mgr;
    ev_dwm.EventHeader.ProviderId = stuttometer::DWM_CORE_PROVIDER_GUID;
    ev_dwm.EventHeader.EventDescriptor.Task = stuttometer::dwm_layout::schedule_glitch::TASK_ID;
    ev_dwm.EventHeader.EventDescriptor.Id = stuttometer::dwm_layout::schedule_glitch::EVENT_ID;
    ev_dwm.EventHeader.EventDescriptor.Opcode = stuttometer::dwm_layout::schedule_glitch::OPCODE;
    ev_dwm.EventHeader.EventDescriptor.Version = stuttometer::dwm_layout::schedule_glitch::VERSION;
    ev_dwm.EventHeader.ProcessId = 1000;
    ev_dwm.EventHeader.ThreadId = 2000;
    ev_dwm.EventHeader.TimeStamp.QuadPart = 20000000;
    ev_dwm.UserData = dwm_payload;
    ev_dwm.UserDataLength = sizeof(dwm_payload);

    stuttometer::EtwSessionManager::on_event_record(&ev_dwm);

    // Verify flight recorder duration parsed from tGlitch as ~3 * 4.16667 ms = 12.5 ms
    uint64_t drops = 0;
    auto snap = recorder.snapshot(20000000, 20000000, &drops);
    STUTTO_ASSERT(snap.size() == 1);
    STUTTO_ASSERT(snap[0].category == static_cast<uint16_t>(stuttometer::EventCategory::DWM_GLITCH));
    const double expected_dur_ms = (static_cast<double>(t_glitch) * 1000.0) / static_cast<double>(qpc_freq);
    const uint32_t expected_dur_us = static_cast<uint32_t>(expected_dur_ms * 1000.0);
    STUTTO_ASSERT(std::abs(static_cast<int>(snap[0].duration_us) - static_cast<int>(expected_dur_us)) <= 1);
    STUTTO_ASSERT(snap[0].payload.dwm.missed_vblanks == 3);

    // Verify engine triggered with proper duration and spike ratio
    stuttometer::TriggerInfo trig2;
    const uint64_t poll2_qpc = stuttometer::get_current_qpc()
                             + stuttometer::ms_to_qpc_delta(35.0, qpc_freq);
    STUTTO_ASSERT(engine2.poll_state(poll2_qpc, trig2, from_qpc, to_qpc));
    STUTTO_ASSERT(trig2.source == stuttometer::TriggerSource::DWM_GLITCH);
    STUTTO_ASSERT(std::abs(trig2.duration_ms - expected_dur_ms) < 1e-3);
    STUTTO_ASSERT(std::abs(trig2.spike_ratio - 3.0) < 1e-2);

    // Test missed_vblanks == 0 (tGlitch == 0) -> MUST NOT synthesize a fake stall or push to FlightRecorder
    stuttometer::FlightRecorder recorder3(1024);
    stuttometer::TriggerEngine engine3(cfg, qpc_freq);
    stuttometer::EtwSessionManager mgr3(recorder3, engine3, etw_cfg);
    mgr3.set_running_for_test(true);

    uint8_t dwm_payload0[96]{};
    std::memcpy(dwm_payload0 + stuttometer::dwm_layout::schedule_glitch::OFFSET_QPC_FREQUENCY, &qpc_freq, sizeof(qpc_freq));
    std::memcpy(dwm_payload0 + stuttometer::dwm_layout::schedule_glitch::OFFSET_QPC_PERIOD, &ev_qpc_period, sizeof(ev_qpc_period));
    ev_dwm.UserContext = &mgr3;
    ev_dwm.UserData = dwm_payload0;
    ev_dwm.EventHeader.TimeStamp.QuadPart = 30000000;
    stuttometer::EtwSessionManager::on_event_record(&ev_dwm);

    auto snap3 = recorder3.snapshot(30000000, 30000000, &drops);
    STUTTO_ASSERT(snap3.size() == 0);

    mgr.set_running_for_test(false);
    mgr3.set_running_for_test(false);
    std::cout << "  -> End-to-end DWM pipeline 240Hz PASSED.\n";
}

// ============================================================
// Helper: synthesize a DXGI Present Start event (42 or 55)
// ============================================================
static void push_present_start(
    stuttometer::EtwSessionManager& mgr,
    uint16_t event_id, // 42 or 55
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

// ============================================================
// Helper: synthesize a DXGI Present Stop event (43 or 56)
// ============================================================
static void push_present_stop(
    stuttometer::EtwSessionManager& mgr,
    uint16_t event_id, // 43 or 56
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

// ============================================================
// 4.1 — Standard + MPO interleaving dedup
// ============================================================
static void test_dxgi_mpo_standard_interleaving_dedup() {
    std::cout << "[TEST] 4.1 MPO/standard interleaving dedup: baseline sanity & zero post-warmup triggers...\n";

    const uint64_t qpc_freq = 10000000ULL; // 10 MHz synthetic
    stuttometer::FlightRecorder recorder(4096);
    stuttometer::TriggerConfig trig_cfg;
    trig_cfg.target_pid = 1234;
    trig_cfg.present_threshold_ms = 5.0; // 200 Hz vblank-derived
    trig_cfg.frame_trigger_mode = stuttometer::FrameTriggerMode::HYBRID;
    trig_cfg.pacing_profile = stuttometer::PacingProfile::AUTO_ADAPTIVE;
    trig_cfg.cooldown_ms = 100.0; // Fast cooldown so warmup triggers drain quickly
    stuttometer::TriggerEngine engine(trig_cfg, qpc_freq);

    stuttometer::EtwSessionConfig cfg;
    cfg.enable_dxgi = true;
    stuttometer::EtwSessionManager mgr(recorder, engine, cfg);
    mgr.set_running_for_test(true);

    const uint32_t pid = 1234;
    const uint32_t tid_std = 100; // Standard present thread
    const uint32_t tid_mpo = 200; // MPO present thread
    const uint64_t swapchain = 0x00007FF7DEAD0000ULL;

    // ~120 FPS = 8.333 ms per frame = 83333 QPC ticks at 10 MHz (1 ms = 10000 ticks)
    const uint64_t frame_ticks = 83333; // ~8.333 ms

    // Standard Start-Stop: 0.5 ms API duration; MPO arrives ~0.2 ms after Standard Stop
    // Intra-frame delta (Stop43 → Stop56) ≈ 0.7 ms < dup_max_us (clamped [2ms, 3ms])
    const uint64_t std_api_dur = 5000; // 0.5 ms in ticks at 10 MHz
    const uint64_t mpo_api_dur = 2000; // 0.2 ms in ticks

    uint64_t t = 10000000ULL; // starting QPC
    const int frames = 200;

    int warmup_triggers = 0;
    int post_warmup_triggers = 0;

    for (int i = 0; i < frames; ++i) {
        // Drain any trigger from the previous iteration before sending the next frame
        if (engine.current_state() != stuttometer::TriggerState::ARMED) {
            if (i < 8) {
                ++warmup_triggers;
            }
            stuttometer::TriggerInfo dummy_trig;
            uint64_t fq = 0, tq = 0;
            engine.poll_state(t + stuttometer::ms_to_qpc_delta(35.0, qpc_freq), dummy_trig, fq, tq);
            engine.on_report_completed(t + stuttometer::ms_to_qpc_delta(35.0, qpc_freq));
            // Advance t past the cooldown (100 ms)
            t += stuttometer::ms_to_qpc_delta(120.0, qpc_freq);
        }

        // Standard path: 42 at T, 43 at T+0.5ms
        uint64_t std_start = t;
        uint64_t std_stop  = t + std_api_dur;
        push_present_start(mgr, 42, pid, tid_std, std_start, swapchain);
        push_present_stop (mgr, 43, pid, tid_std, std_stop);

        // MPO path: 55 at T+0.5ms, 56 at T+0.7ms (intra-frame delta ~0.7ms < dup_max_us threshold)
        uint64_t mpo_start = std_stop;
        uint64_t mpo_stop  = std_stop + mpo_api_dur;
        push_present_start(mgr, 55, pid, tid_mpo, mpo_start, swapchain);
        push_present_stop (mgr, 56, pid, tid_mpo, mpo_stop);

        t += frame_ticks;

        // Count post-warmup triggers (only after baseline is established)
        if (i >= 8 && engine.current_state() != stuttometer::TriggerState::ARMED) {
            ++post_warmup_triggers;
        }
    }

    // Post-warmup: after baseline is established (sample_count >= 8), no triggers from normal ~8.33 ms frames
    STUTTO_ASSERT(warmup_triggers == 0);
    STUTTO_ASSERT(post_warmup_triggers == 0);
    std::cout << "  -> warmup_triggers=" << warmup_triggers << " (0 expected with sample_count >= 4 adaptive floor lift)\n";

    // Drain any final pending state
    if (engine.current_state() != stuttometer::TriggerState::ARMED) {
        stuttometer::TriggerInfo dummy_trig;
        uint64_t fq = 0, tq = 0;
        engine.poll_state(t + stuttometer::ms_to_qpc_delta(200.0, qpc_freq), dummy_trig, fq, tq);
        engine.on_report_completed(t + stuttometer::ms_to_qpc_delta(200.0, qpc_freq));
        t += stuttometer::ms_to_qpc_delta(200.0, qpc_freq);
    }

    // Verify: the rolling baseline is near 8.33 ms (not sub-1 ms garbage from duplicate ingestion)
    uint64_t swapchain_key = stuttometer::make_swapchain_key(pid, swapchain);
    double baseline_ms = engine.current_stream_baseline_ms_for_test(swapchain_key, pid, 0);
    STUTTO_ASSERT(baseline_ms > 5.0);  // Well above the sub-1 ms artifact range
    STUTTO_ASSERT(baseline_ms < 15.0); // Sane upper bound

    // Verify: flight recorder has records for all Stop events (43 and 56)
    uint64_t drops = 0;
    auto snap = recorder.snapshot(10000000ULL, t, &drops);
    STUTTO_ASSERT(drops == 0);
    // 200 frames × 2 Stop events = 400 records (43 and 56); the exact count holds
    // because flight_recorder_.push() is unconditional for both 43 and 56
    STUTTO_ASSERT(snap.size() == 400);

    // Verify: 56 Stop events are tagged DXGI_DUPLICATE_PRESENT_PATH (post-first-frame 56s are dups)
    int dup_count = 0;
    int real_count = 0;
    for (const auto& rec : snap) {
        if (rec.flags & stuttometer::EventFlags::DXGI_DUPLICATE_PRESENT_PATH) {
            ++dup_count;
        } else {
            ++real_count;
        }
    }
    // Conservative assertion: at least 190 of the 200 56-Stop events are tagged as duplicates
    STUTTO_ASSERT(dup_count >= 190);
    STUTTO_ASSERT(real_count >= 1);

    mgr.set_running_for_test(false);
    std::cout << "  -> MPO/standard interleaving dedup (200 frames, baseline=" << baseline_ms
              << " ms, dup_tagged=" << dup_count << ") PASSED.\n";
}

// ============================================================
// 4.2 — Interleaved 42→55→43→56 ordering: 56 tagged as dup,
//       one authoritative frame per cycle
// ============================================================
static void test_dxgi_interleaved_start_stop_pairing() {
    std::cout << "[TEST] 4.2 Interleaved 42→55→43→56 ordering: 56 tagged as DXGI_DUPLICATE_PRESENT_PATH...\n";

    const uint64_t qpc_freq = 10000000ULL;
    stuttometer::FlightRecorder recorder(1024);
    stuttometer::TriggerConfig trig_cfg;
    trig_cfg.target_pid = 5555;
    trig_cfg.frame_trigger_mode = stuttometer::FrameTriggerMode::HYBRID;
    stuttometer::TriggerEngine engine(trig_cfg, qpc_freq);

    stuttometer::EtwSessionConfig cfg;
    cfg.enable_dxgi = true;
    stuttometer::EtwSessionManager mgr(recorder, engine, cfg);
    mgr.set_running_for_test(true);

    const uint32_t pid = 5555;
    const uint32_t tid_std = 300;
    const uint32_t tid_mpo = 301;
    const uint64_t swapchain = 0xABCDEF001234ULL;

    // Frame 1 (two cycles to warm baseline so frame 2 is not a reset):
    // Cycle A: 42→43 (canonical)
    const uint64_t frame_ticks = 83333; // ~8.33 ms at 10 MHz
    uint64_t t = 10000000ULL;

    // Standard and MPO events must be on separate threads for in-flight pairing to work.
    // (This matches the design: in-flight tracking is keyed by (pid, tid).)
    // Warm up with one clean standard 42→43 first (so next Stop is not a baseline reset)
    push_present_start(mgr, 42, pid, tid_std, t, swapchain);
    push_present_stop (mgr, 43, pid, tid_std, t + 5000);
    t += frame_ticks;

    // Interleaved frame: standard 42→43 on tid_std, MPO 55→56 on tid_mpo.
    // The 56 Stop arrives 0.3 ms after the 43 Stop on the same swapchain → sub-1 ms delta
    // → tagged as DXGI_DUPLICATE_PRESENT_PATH by calculate_effective_present_duration.
    uint64_t std_start = t;
    uint64_t std_stop  = t + 5000;
    uint64_t mpo_start = t + 5000;
    uint64_t mpo_stop  = t + 8000;

    push_present_start(mgr, 42, pid, tid_std, std_start, swapchain);
    push_present_stop (mgr, 43, pid, tid_std, std_stop);
    push_present_start(mgr, 55, pid, tid_mpo, mpo_start, swapchain);
    push_present_stop (mgr, 56, pid, tid_mpo, mpo_stop);

    uint64_t drops = 0;
    auto snap = recorder.snapshot(10000000ULL, mpo_stop, &drops);

    // We should have records for both stops of the interleaved frame
    // (plus the warm-up 43 = 3 records total; but first 43 is baseline-reset so may have no flags)
    // Find the 56-Stop record (which should be the most recent DXGI Stop in snap)
    int dup_tagged = 0;
    for (const auto& rec : snap) {
        if (rec.category == static_cast<uint16_t>(stuttometer::EventCategory::DXGI) &&
            (rec.flags & stuttometer::EventFlags::DXGI_DUPLICATE_PRESENT_PATH)) {
            ++dup_tagged;
        }
    }
    // The 56 Stop (intra-frame delta ~0.3 ms) must be tagged
    STUTTO_ASSERT(dup_tagged >= 1);

    // Engine must not have triggered from the sub-1 ms duplicate
    STUTTO_ASSERT(engine.current_state() == stuttometer::TriggerState::ARMED);

    mgr.set_running_for_test(false);
    std::cout << "  -> Interleaved 42→55→43→56: " << dup_tagged
              << " duplicate(s) tagged. PASSED.\n";
}

// ============================================================
// 4.3 — MPO-only path: no false dedup, baseline stays correct
// ============================================================
static void test_dxgi_mpo_only_path() {
    std::cout << "[TEST] 4.3 MPO-only path (55/56 only): no false dedup, baseline correct...\n";

    const uint64_t qpc_freq = 10000000ULL;
    stuttometer::FlightRecorder recorder(2048);
    stuttometer::TriggerConfig trig_cfg;
    trig_cfg.target_pid = 7777;
    trig_cfg.frame_trigger_mode = stuttometer::FrameTriggerMode::HYBRID;
    stuttometer::TriggerEngine engine(trig_cfg, qpc_freq);

    stuttometer::EtwSessionConfig cfg;
    cfg.enable_dxgi = true;
    stuttometer::EtwSessionManager mgr(recorder, engine, cfg);
    mgr.set_running_for_test(true);

    const uint32_t pid = 7777;
    const uint32_t tid = 400;
    const uint64_t swapchain = 0x1111222233334444ULL;
    const uint64_t frame_ticks = 83333; // ~8.33 ms
    const uint64_t api_dur = 3000;      // 0.3 ms API duration

    uint64_t t = 20000000ULL;
    const int frames = 60;
    for (int i = 0; i < frames; ++i) {
        push_present_start(mgr, 55, pid, tid, t, swapchain);
        push_present_stop (mgr, 56, pid, tid, t + api_dur);
        t += frame_ticks;
    }

    // No stutter triggers
    stuttometer::TriggerInfo trig;
    uint64_t from_qpc = 0, to_qpc = 0;
    bool triggered = engine.poll_state(t + stuttometer::ms_to_qpc_delta(35.0, qpc_freq), trig, from_qpc, to_qpc);
    STUTTO_ASSERT(!triggered);

    // Baseline correct (~8.33 ms) — not sub-1 ms
    uint64_t sc_key = stuttometer::make_swapchain_key(pid, swapchain);
    double baseline_ms = engine.current_stream_baseline_ms_for_test(sc_key, pid, 0);
    STUTTO_ASSERT(baseline_ms > 5.0 && baseline_ms < 15.0);

    // No records tagged as duplicate
    uint64_t drops = 0;
    auto snap = recorder.snapshot(20000000ULL, t, &drops);
    STUTTO_ASSERT(snap.size() == 60);
    for (const auto& rec : snap) {
        STUTTO_ASSERT(!(rec.flags & stuttometer::EventFlags::DXGI_DUPLICATE_PRESENT_PATH));
    }

    mgr.set_running_for_test(false);
    std::cout << "  -> MPO-only path: baseline=" << baseline_ms << " ms, 0 duplicates. PASSED.\n";
}

// ============================================================
// 4.4 — Standard-only path: behaviour unchanged from pre-fix
// ============================================================
static void test_dxgi_standard_only_path_unchanged() {
    std::cout << "[TEST] 4.4 Standard-only path (42/43): behaviour unchanged from pre-fix...\n";

    const uint64_t qpc_freq = 10000000ULL;
    stuttometer::FlightRecorder recorder(2048);
    stuttometer::TriggerConfig trig_cfg;
    trig_cfg.target_pid = 8888;
    trig_cfg.frame_trigger_mode = stuttometer::FrameTriggerMode::HYBRID;
    stuttometer::TriggerEngine engine(trig_cfg, qpc_freq);

    stuttometer::EtwSessionConfig cfg;
    cfg.enable_dxgi = true;
    stuttometer::EtwSessionManager mgr(recorder, engine, cfg);
    mgr.set_running_for_test(true);

    const uint32_t pid = 8888;
    const uint32_t tid = 500;
    const uint64_t swapchain = 0xAAAABBBBCCCCDDDDULL;
    const uint64_t frame_ticks = 83333; // ~8.33 ms
    const uint64_t api_dur = 5000;      // 0.5 ms

    uint64_t t = 30000000ULL;
    const int frames = 60;
    for (int i = 0; i < frames; ++i) {
        push_present_start(mgr, 42, pid, tid, t, swapchain);
        push_present_stop (mgr, 43, pid, tid, t + api_dur);
        t += frame_ticks;
    }

    // No stutter triggers
    stuttometer::TriggerInfo trig;
    uint64_t from_qpc = 0, to_qpc = 0;
    bool triggered = engine.poll_state(t + stuttometer::ms_to_qpc_delta(35.0, qpc_freq), trig, from_qpc, to_qpc);
    STUTTO_ASSERT(!triggered);

    // Baseline correct (~8.33 ms)
    uint64_t sc_key = stuttometer::make_swapchain_key(pid, swapchain);
    double baseline_ms = engine.current_stream_baseline_ms_for_test(sc_key, pid, 0);
    STUTTO_ASSERT(baseline_ms > 5.0 && baseline_ms < 15.0);

    // No duplicates tagged
    uint64_t drops = 0;
    auto snap = recorder.snapshot(30000000ULL, t, &drops);
    STUTTO_ASSERT(snap.size() == 60);
    for (const auto& rec : snap) {
        STUTTO_ASSERT(!(rec.flags & stuttometer::EventFlags::DXGI_DUPLICATE_PRESENT_PATH));
    }

    mgr.set_running_for_test(false);
    std::cout << "  -> Standard-only path: baseline=" << baseline_ms << " ms, 0 duplicates. PASSED.\n";
}

// ============================================================
// 4.5 — Duplicate events must NOT appear in the frame timeline
// ============================================================
static void test_dxgi_duplicate_not_in_frame_timeline() {
    std::cout << "[TEST] 4.5 DXGI_DUPLICATE_PRESENT_PATH events not in frame timeline...\n";

    const uint64_t qpc_freq = 10000000ULL;
    stuttometer::FlightRecorder recorder(4096);
    stuttometer::TriggerConfig trig_cfg;
    trig_cfg.target_pid = 9999;
    trig_cfg.present_threshold_ms = 50.0; // Very high — we want to trigger manually
    trig_cfg.frame_trigger_mode = stuttometer::FrameTriggerMode::STATIC_ONLY;
    stuttometer::TriggerEngine engine(trig_cfg, qpc_freq);

    stuttometer::EtwSessionConfig cfg;
    cfg.enable_dxgi = true;
    stuttometer::EtwSessionManager mgr(recorder, engine, cfg);
    mgr.set_running_for_test(true);

    const uint32_t pid = 9999;
    const uint32_t tid_std = 600;
    const uint32_t tid_mpo = 700;
    const uint64_t swapchain = 0xFEEDFACECAFEBABEULL;
    const uint64_t frame_ticks = 83333;
    const uint64_t std_api_dur = 15000; // 1.5 ms API duration. Must exceed 1.0 ms so that the
                                        // first Stop's timeline entry (which carries only its API
                                        // duration, not an inter-Stop delta) satisfies the
                                        // >= 1.0 ms timeline assertion below. Subsequent frames
                                        // use inter-Stop deltas (~8.33 ms).
    const uint64_t mpo_api_dur = 2000;

    // Feed 30 normal frames, then 1 stutter frame (200 ms)
    uint64_t t = 40000000ULL;
    for (int i = 0; i < 30; ++i) {
        push_present_start(mgr, 42, pid, tid_std, t, swapchain);
        push_present_stop (mgr, 43, pid, tid_std, t + std_api_dur);
        push_present_start(mgr, 55, pid, tid_mpo, t + std_api_dur, swapchain);
        push_present_stop (mgr, 56, pid, tid_mpo, t + std_api_dur + mpo_api_dur);
        t += frame_ticks;
    }

    // Synthesize a genuine 200 ms stutter frame via static threshold
    // (We need to trigger the engine; inject directly since STATIC_ONLY with 50ms threshold and 200ms frame)
    engine.on_dxgi_present(pid, tid_std, 200.0, t, stuttometer::make_swapchain_key(pid, swapchain));
    t += stuttometer::ms_to_qpc_delta(200.0, qpc_freq);

    // Poll to get the trigger
    stuttometer::TriggerInfo trig{};
    uint64_t from_qpc = 0, to_qpc = 0;
    // poll_state compares against post_target_qpc_, which the trigger engine stores
    // using real get_current_qpc() (QPC domain, post-FileTime-domain fix), NOT the synthetic ETW
    // timestamp passed to on_dxgi_present().
    //
    // Probe Extension Invariant (D5):
    // The 200 ms stall (>= 100 ms, >= 8x baseline, target_pid != 0) is eligible for the adaptive
    // probe window (PROBE_WINDOW_MS = 350 ms). An intermediate poll at +35 ms must return false because
    // the engine is still actively in COLLECTING_POST extending the post window.
    const uint64_t early_poll_qpc = stuttometer::get_current_qpc()
                                  + stuttometer::ms_to_qpc_delta(35.0, qpc_freq);
    STUTTO_ASSERT(!engine.poll_state(early_poll_qpc, trig, from_qpc, to_qpc));

    // Advancing past PROBE_WINDOW_MS + margin transitions to FROZEN and yields the trigger.
    const uint64_t poll_qpc = stuttometer::get_current_qpc()
                            + stuttometer::ms_to_qpc_delta(stuttometer::transition_thresholds::PROBE_WINDOW_MS + 50.0, qpc_freq);
    bool triggered = engine.poll_state(poll_qpc, trig, from_qpc, to_qpc);
    STUTTO_ASSERT(triggered);

    // Get snapshot from flight recorder
    uint64_t drops = 0;
    auto snap = recorder.snapshot(from_qpc, to_qpc, &drops);

    // Run correlator and check that no FrameTimelinePoint carries DXGI_DUPLICATE_PRESENT_PATH
    stuttometer::DriverSymbolResolver resolver;
    stuttometer::CorrelationEngine correlator(resolver);
    stuttometer::CorrelateOptions opts;
    opts.present_threshold_ms = trig_cfg.present_threshold_ms;
    opts.window_pre_ms = trig_cfg.window_pre_ms;
    opts.window_post_ms = trig_cfg.window_post_ms;
    stuttometer::ProviderContext p_ctx;
    p_ctx.user_dxgi_active = true;
    auto report = correlator.correlate(snap, trig, qpc_freq, opts, p_ctx);

    // All FrameTimelinePoints must NOT have DXGI_DUPLICATE_PRESENT_PATH in their source record
    // (The correlator filters them; we verify the frame_timeline contains no sub-1ms points)
    for (const auto& pt : report.frame_timeline) {
        // Duplicates had effective_dur_us < 1000; real frames are >= ~8000 us
        // Sub-ms entries in the timeline are the symptom of the unfixed bug
        STUTTO_ASSERT(pt.duration_ms >= 1.0 || pt.is_trigger_frame);
    }

    // Additionally: no point in the timeline should have a duration wildly different from the majority
    // (a bimodal distribution would indicate unfixed interleaving)
    if (report.frame_timeline.size() >= 4) {
        int sub_ms_count = 0;
        for (const auto& pt : report.frame_timeline) {
            if (pt.duration_ms < 1.0 && !pt.is_trigger_frame) {
                ++sub_ms_count;
            }
        }
        STUTTO_ASSERT(sub_ms_count == 0);
    }

    engine.on_report_completed(poll_qpc);
    mgr.set_running_for_test(false);
    std::cout << "  -> Frame timeline has " << report.frame_timeline.size()
              << " point(s), 0 sub-1ms non-trigger entries. PASSED.\n";
}

// ============================================================
// 4.6 — SessionBenchmark isolated from duplicate present paths
// ============================================================
static void test_session_benchmark_isolated_from_duplicates() {
    std::cout << "[TEST] 4.6 SessionBenchmark not skewed by duplicate present path events...\n";

    const uint64_t qpc_freq = 10000000ULL;
    stuttometer::FlightRecorder recorder(4096);
    stuttometer::TriggerConfig trig_cfg;
    trig_cfg.target_pid = 3333;
    trig_cfg.present_threshold_ms = 5.0;
    trig_cfg.frame_trigger_mode = stuttometer::FrameTriggerMode::HYBRID;
    trig_cfg.pacing_profile = stuttometer::PacingProfile::AUTO_ADAPTIVE;
    stuttometer::TriggerEngine engine(trig_cfg, qpc_freq);

    // Attach a SessionBenchmark sink
    stuttometer::SessionBenchmark bench(qpc_freq);
    bench.set_pacing_context(stuttometer::PacingProfile::AUTO_ADAPTIVE, trig_cfg.present_threshold_ms, 2.0, 4.0);
    bench.retarget(trig_cfg.target_pid);
    engine.set_benchmark_sink(&bench);

    stuttometer::EtwSessionConfig cfg;
    cfg.enable_dxgi = true;
    stuttometer::EtwSessionManager mgr(recorder, engine, cfg);
    mgr.set_running_for_test(true);

    const uint32_t pid = 3333;
    const uint32_t tid_std = 800;
    const uint32_t tid_mpo = 900;
    const uint64_t swapchain = 0xDEADBEEF12340000ULL;
    const uint64_t frame_ticks = 83333; // ~8.33 ms at 10 MHz
    const uint64_t std_api_dur = 5000;
    const uint64_t mpo_api_dur = 2000;

    uint64_t t = 50000000ULL;
    const int frames = 120; // 1 second at 120 FPS

    for (int i = 0; i < frames; ++i) {
        push_present_start(mgr, 42, pid, tid_std, t, swapchain);
        push_present_stop (mgr, 43, pid, tid_std, t + std_api_dur);
        push_present_start(mgr, 55, pid, tid_mpo, t + std_api_dur, swapchain);
        push_present_stop (mgr, 56, pid, tid_mpo, t + std_api_dur + mpo_api_dur);
        t += frame_ticks;
    }

    auto summary = bench.get_summary();

    // avg_fps should reflect the true ~120 FPS, not ~2000+ FPS from duplicate ingestion
    // With duplicates excluded, 120 frames × ~8.33 ms = ~120 FPS
    // With duplicates included (buggy): baseline collapses to ~0.5 ms → ~2000 FPS
    STUTTO_ASSERT(summary.frametimes.avg_fps > 50.0);   // Must be in plausible range
    STUTTO_ASSERT(summary.frametimes.avg_fps < 500.0);  // Must NOT be 2000+ FPS

    engine.set_benchmark_sink(nullptr);
    mgr.set_running_for_test(false);
    std::cout << "  -> SessionBenchmark avg_fps=" << summary.frametimes.avg_fps
              << " (expected ~120 FPS, not 2000+). PASSED.\n";
}

// ============================================================
// 4.7 — HYBRID adaptive static floor at high refresh
// ============================================================
static void test_hybrid_static_floor_adaptive_high_refresh() {
    std::cout << "[TEST] 4.7 HYBRID adaptive static floor: 8.5 ms frames do not trip STATIC_THRESHOLD at 200 Hz...\n";

    const uint64_t qpc_freq = stuttometer::get_qpc_frequency();

    // --- Part A: HYBRID mode with 200 Hz vblank threshold ---
    {
        stuttometer::TriggerConfig cfg;
        cfg.present_threshold_ms = 5.0; // 200 Hz vblank-derived
        cfg.frame_trigger_mode   = stuttometer::FrameTriggerMode::HYBRID;
        cfg.pacing_profile       = stuttometer::PacingProfile::AUTO_ADAPTIVE;
        cfg.target_pid           = 0; // monitor-all

        stuttometer::TriggerEngine engine(cfg, qpc_freq);
        const uint64_t base_qpc = stuttometer::get_current_qpc();
        const double normal_frame_ms = 8.5; // 120 FPS game on 200 Hz display

        // Feed 16 clean frames. Warmup frames 0-3 are silent (sample_count < 4, dur < 200ms).
        // At sample_count >= 4, the adaptive static floor lifts above 8.5ms (mean + delta).
        // Therefore, all 16 normal-cadence frames produce zero triggers without requiring drainage.
        int trigger_count = 0;
        uint64_t t = base_qpc;
        for (int i = 0; i < 16; ++i) {
            t += stuttometer::ms_to_qpc_delta(normal_frame_ms, qpc_freq);
            bool trig = engine.on_dxgi_present(1000, 2000, normal_frame_ms, t, 0);
            if (trig) {
                ++trigger_count;
            }
        }
        STUTTO_ASSERT(trigger_count == 0);
        STUTTO_ASSERT(engine.current_state() == stuttometer::TriggerState::ARMED);

        // Now send a genuine stutter (25 ms) — must trigger
        t += stuttometer::ms_to_qpc_delta(25.0, qpc_freq);
        bool stutter_triggered = engine.on_dxgi_present(1000, 2000, 25.0, t, 0);
        STUTTO_ASSERT(stutter_triggered);
        STUTTO_ASSERT(engine.current_state() != stuttometer::TriggerState::ARMED);
    }

    // --- Part B: STATIC_ONLY mode must still trigger on 8.5 ms at 200 Hz threshold ---
    {
        stuttometer::TriggerConfig cfg;
        cfg.present_threshold_ms = 5.0; // effective threshold = 5.0 + 0.25 = 5.25 ms
        cfg.frame_trigger_mode   = stuttometer::FrameTriggerMode::STATIC_ONLY;
        cfg.target_pid           = 0;

        stuttometer::TriggerEngine engine(cfg, qpc_freq);
        const uint64_t base_qpc = stuttometer::get_current_qpc();

        // Warm up 8 frames first so baseline is established
        uint64_t t = base_qpc;
        for (int i = 0; i < 8; ++i) {
            t += stuttometer::ms_to_qpc_delta(8.5, qpc_freq);
            engine.on_dxgi_present(1000, 2000, 8.5, t, 0);
            // Reset if triggered so we can keep going
            if (engine.current_state() != stuttometer::TriggerState::ARMED) {
                stuttometer::TriggerInfo dummy_trig;
                uint64_t fq = 0, tq = 0;
                engine.poll_state(t + stuttometer::ms_to_qpc_delta(35.0, qpc_freq), dummy_trig, fq, tq);
                engine.on_report_completed(t + stuttometer::ms_to_qpc_delta(35.0, qpc_freq));
                // Advance past cooldown
                t += stuttometer::ms_to_qpc_delta(1100.0, qpc_freq);
                // Re-poll past the cooldown deadline so the state machine returns to ARMED.
                // Without this, on_report_completed leaves the engine stuck in COOLDOWN,
                // and every subsequent on_dxgi_present call fails its ARMED claim.
                engine.poll_state(t + stuttometer::ms_to_qpc_delta(35.0, qpc_freq), dummy_trig, fq, tq);
            }
        }

        // In STATIC_ONLY mode with 5.25 ms effective threshold, an 8.5 ms frame MUST trigger
        // (the adaptive floor must NOT apply here)
        t += stuttometer::ms_to_qpc_delta(8.5, qpc_freq);
        // Reset state first so ARMED
        if (engine.current_state() != stuttometer::TriggerState::ARMED) {
            stuttometer::TriggerInfo dummy_trig;
            uint64_t fq = 0, tq = 0;
            engine.poll_state(t, dummy_trig, fq, tq);
            engine.on_report_completed(t);
            t += stuttometer::ms_to_qpc_delta(1100.0, qpc_freq);
            // Re-poll past the cooldown deadline to restore ARMED (same reason as above).
            engine.poll_state(t + stuttometer::ms_to_qpc_delta(35.0, qpc_freq), dummy_trig, fq, tq);
        }
        bool static_triggered = engine.on_dxgi_present(1000, 2000, 8.5, t, 0);
        STUTTO_ASSERT(static_triggered); // STATIC_ONLY must still trigger on 8.5 ms >= 5.25 ms threshold

        // --- Part C: DYNAMIC_ONLY mode must NOT trigger STATIC_THRESHOLD ---
        {
            stuttometer::TriggerConfig cfg2;
            cfg2.present_threshold_ms = 5.0;
            cfg2.frame_trigger_mode   = stuttometer::FrameTriggerMode::DYNAMIC_ONLY;
            cfg2.target_pid           = 0;

            stuttometer::TriggerEngine engine2(cfg2, qpc_freq);
            const uint64_t t2 = stuttometer::get_current_qpc();
            bool dynamic_triggered = false;
            uint64_t tt = t2;
            for (int i = 0; i < 20; ++i) {
                tt += stuttometer::ms_to_qpc_delta(8.5, qpc_freq);
                if (engine2.on_dxgi_present(1000, 2000, 8.5, tt, 0)) {
                    dynamic_triggered = true;
                }
            }
            // DYNAMIC_ONLY: no STATIC_THRESHOLD possible; normal frames at stable cadence must not trigger
            STUTTO_ASSERT(!dynamic_triggered);
        }
    }

    std::cout << "  -> HYBRID adaptive static floor (200 Hz/120 FPS): normal frames safe, stutter triggers, STATIC_ONLY unaffected. PASSED.\n";
}


static void test_missed_vblank_floors() {
    std::cout << "[TEST] Validating DWM and Kernel missed-vblank floors and VBLANK_FLOOR recording...\n";

    const uint64_t qpc_freq = stuttometer::get_qpc_frequency();
    stuttometer::TriggerConfig cfg;
    cfg.present_threshold_ms = 16.67;
    cfg.window_post_ms = 30.0;
    cfg.vblank_interval_ms = 16.666;
    cfg.target_pid = 5555;
    cfg.dwm_min_missed_vblanks = 2;
    cfg.kernel_frame_stall_min_missed_vblanks = 2;

    stuttometer::TriggerEngine engine(cfg, qpc_freq);
    engine.update_target_pid(5555);
    const uint64_t base_qpc = stuttometer::get_current_qpc();

    // 1. DWM glitch with missed_vblanks = 1 (< 2 minimum floor)
    // Must be rejected by floor and recorded with FilterKind::VBLANK_FLOOR
    bool dwm1 = engine.on_dwm_glitch(888, 999, 1, 16.67, base_qpc, 0);
    STUTTO_ASSERT(!dwm1);
    STUTTO_ASSERT(engine.filtered_reports() == 1);

    stuttometer::FilteredEvent fe1{};
    STUTTO_ASSERT(engine.pop_filtered_event(fe1));
    STUTTO_ASSERT(fe1.filter_kind == static_cast<uint8_t>(stuttometer::FilterKind::VBLANK_FLOOR));
    STUTTO_ASSERT(fe1.source == static_cast<uint16_t>(stuttometer::TriggerSource::DWM_GLITCH));
    STUTTO_ASSERT(fe1.reason == static_cast<uint16_t>(stuttometer::TriggerReason::DWM_COMPOSITOR_GLITCH));

    // 2. DWM glitch with missed_vblanks = 2 (>= 2 minimum floor)
    // Must be accepted
    bool dwm2 = engine.on_dwm_glitch(888, 999, 2, 33.34, base_qpc + 100000, 0);
    STUTTO_ASSERT(dwm2);

    // Drain engine through cooldown back to ARMED
    stuttometer::TriggerInfo info{};
    uint64_t from_qpc = 0, to_qpc = 0;
    const uint64_t poll_qpc = stuttometer::get_current_qpc() + stuttometer::ms_to_qpc_delta(50.0, qpc_freq);
    STUTTO_ASSERT(engine.poll_state(poll_qpc, info, from_qpc, to_qpc));
    engine.on_report_completed(poll_qpc);
    const uint64_t armed_qpc = poll_qpc + stuttometer::ms_to_qpc_delta(1100.0, qpc_freq);
    engine.poll_state(armed_qpc, info, from_qpc, to_qpc);
    STUTTO_ASSERT(engine.current_state() == stuttometer::TriggerState::ARMED);

    // 3a. Warm up kernel stream with 8 normal 8.33 ms frames (120 FPS on 60 Hz):
    // None may trigger and none may emit FilterKind::VBLANK_FLOOR (C2-1)
    uint64_t k_ts = base_qpc + 10000000ULL;
    for (int i = 0; i < 8; ++i) {
        k_ts += stuttometer::ms_to_qpc_delta(8.33, qpc_freq);
        bool k_norm = engine.on_kernel_frame_stall(5555, 6666, 8.33, k_ts, 0x1234, 0);
        STUTTO_ASSERT(!k_norm);
    }
    STUTTO_ASSERT(engine.filtered_reports() == 1);

    // 3b. Kernel stutter candidate (20.0 ms relative spike over 8.33 ms baseline,
    // missed = round(20.0 / 16.666) = 1 < 2 minimum floor)
    // Must be rejected by floor and recorded with FilterKind::VBLANK_FLOOR
    k_ts += stuttometer::ms_to_qpc_delta(20.0, qpc_freq);
    bool k1 = engine.on_kernel_frame_stall(5555, 6666, 20.0, k_ts, 0x1234, 0);
    STUTTO_ASSERT(!k1);
    STUTTO_ASSERT(engine.filtered_reports() == 2);

    stuttometer::FilteredEvent fe2{};
    STUTTO_ASSERT(engine.pop_filtered_event(fe2));
    STUTTO_ASSERT(fe2.filter_kind == static_cast<uint8_t>(stuttometer::FilterKind::VBLANK_FLOOR));
    STUTTO_ASSERT(fe2.source == static_cast<uint16_t>(stuttometer::TriggerSource::KERNEL_FRAME_STALL));

    std::cout << "  -> DWM and Kernel missed-vblank floors and FilterKind::VBLANK_FLOOR PASSED.\n";
}

static void test_adaptive_probe_window_coupling() {
    std::cout << "[TEST] Validating adaptive probe window coupling (D5 invariants)...\n";
    const uint64_t qpc_freq = stuttometer::get_qpc_frequency();
    const uint32_t target_pid = 7788;
    const uint32_t tid = 9911;

    // Test 1: Eligible catastrophic spike -> probe extension
    // duration_ms = 200.0 >= MIN_DURATION_MS (100.0), target_pid != 0, baseline = 16.67 ms (200 >= 8 * 16.67 = 133.36 ms)
    {
        stuttometer::TriggerConfig config{};
        config.target_pid = target_pid;
        config.frame_trigger_mode = stuttometer::FrameTriggerMode::STATIC_ONLY;
        config.window_pre_ms = 100.0;
        config.window_post_ms = 30.0;
        config.present_threshold_ms = 25.0;
        config.cooldown_ms = 500.0;
        config.min_report_severity = stuttometer::ReportSeverity::ALL;

        stuttometer::TriggerEngine engine(config, qpc_freq);

        const uint64_t trig_ts = 1000000ULL;
        // Catastrophic stall (200 ms >= MIN_DURATION_MS 100.0 ms)
        bool triggered = engine.on_dxgi_present(target_pid, tid, 200.0, trig_ts, 1);
        STUTTO_ASSERT(triggered);

        // Before PROBE_WINDOW_MS elapses (e.g. at +35 ms > config.window_post_ms), poll_state must be false (COLLECTING_POST active)
        stuttometer::TriggerInfo trig{};
        uint64_t from_qpc = 0, to_qpc = 0;
        const uint64_t early_poll = stuttometer::get_current_qpc() + stuttometer::ms_to_qpc_delta(35.0, qpc_freq);
        STUTTO_ASSERT(!engine.poll_state(early_poll, trig, from_qpc, to_qpc));
        STUTTO_ASSERT(engine.current_state() == stuttometer::TriggerState::COLLECTING_POST);

        // After PROBE_WINDOW_MS + margin, poll_state returns true (FROZEN reached)
        const uint64_t ready_poll = stuttometer::get_current_qpc()
                                  + stuttometer::ms_to_qpc_delta(stuttometer::transition_thresholds::PROBE_WINDOW_MS + 50.0, qpc_freq);
        STUTTO_ASSERT(engine.poll_state(ready_poll, trig, from_qpc, to_qpc));

        // Invariant D5: out_to_qpc - trig.trigger_timestamp_qpc equals probe_qpc_
        const uint64_t expected_probe_delta = stuttometer::ms_to_qpc_delta(stuttometer::transition_thresholds::PROBE_WINDOW_MS, qpc_freq);
        STUTTO_ASSERT(to_qpc > trig.trigger_timestamp_qpc);
        STUTTO_ASSERT((to_qpc - trig.trigger_timestamp_qpc) == expected_probe_delta);

        engine.on_report_completed(ready_poll);
    }

    // Test 2: Ineligible spike (duration 14 ms < PROBE_MIN_DURATION_MS 15 ms) -> config window used
    {
        stuttometer::TriggerConfig config{};
        config.target_pid = target_pid;
        config.frame_trigger_mode = stuttometer::FrameTriggerMode::STATIC_ONLY;
        config.window_pre_ms = 100.0;
        config.window_post_ms = 40.0;
        config.present_threshold_ms = 10.0;
        config.cooldown_ms = 500.0;
        config.min_report_severity = stuttometer::ReportSeverity::ALL;

        stuttometer::TriggerEngine engine(config, qpc_freq);

        const uint64_t trig_ts = 2000000ULL;
        // Stall of 14 ms (< 15 ms)
        bool triggered = engine.on_dxgi_present(target_pid, tid, 14.0, trig_ts, 2);
        STUTTO_ASSERT(triggered);

        // After configured window_post_ms (40 ms + 10 ms margin), poll_state returns true immediately
        stuttometer::TriggerInfo trig{};
        uint64_t from_qpc = 0, to_qpc = 0;
        const uint64_t ready_poll = stuttometer::get_current_qpc() + stuttometer::ms_to_qpc_delta(50.0, qpc_freq);
        STUTTO_ASSERT(engine.poll_state(ready_poll, trig, from_qpc, to_qpc));

        // Invariant: out_to_qpc - trig.trigger_timestamp_qpc equals config.window_post_ms delta
        const uint64_t expected_config_delta = stuttometer::ms_to_qpc_delta(40.0, qpc_freq);
        STUTTO_ASSERT(to_qpc > trig.trigger_timestamp_qpc);
        STUTTO_ASSERT((to_qpc - trig.trigger_timestamp_qpc) == expected_config_delta);

        engine.on_report_completed(ready_poll);
    }

    // Test 2b: Sub-100ms probe-tier eligible spike (25 ms >= 15 ms, 5x >= 3x at 200 FPS) -> probe window used
    {
        stuttometer::TriggerConfig config{};
        config.target_pid = target_pid;
        config.frame_trigger_mode = stuttometer::FrameTriggerMode::HYBRID;
        config.window_pre_ms = 100.0;
        config.window_post_ms = 40.0;
        config.present_threshold_ms = 500.0;
        config.spike_multiplier = 2.0;
        config.min_spike_delta_ms = 4.0;
        config.cooldown_ms = 500.0;
        config.min_report_severity = stuttometer::ReportSeverity::ALL;

        stuttometer::TriggerEngine engine(config, qpc_freq);
        uint64_t ts = 2100000ULL;
        for (int i = 0; i < 10; ++i) {
            ts += stuttometer::ms_to_qpc_delta(5.0, qpc_freq);
            STUTTO_ASSERT(!engine.on_dxgi_present(target_pid, tid, 5.0, ts, 1));
        }

        ts += stuttometer::ms_to_qpc_delta(25.0, qpc_freq);
        STUTTO_ASSERT(engine.on_dxgi_present(target_pid, tid, 25.0, ts, 1));

        stuttometer::TriggerInfo trig{};
        uint64_t from_qpc = 0, to_qpc = 0;
        const uint64_t early_poll = stuttometer::get_current_qpc() + stuttometer::ms_to_qpc_delta(50.0, qpc_freq);
        STUTTO_ASSERT(!engine.poll_state(early_poll, trig, from_qpc, to_qpc));

        const uint64_t ready_poll = stuttometer::get_current_qpc()
                                  + stuttometer::ms_to_qpc_delta(stuttometer::transition_thresholds::PROBE_WINDOW_MS + 50.0, qpc_freq);
        STUTTO_ASSERT(engine.poll_state(ready_poll, trig, from_qpc, to_qpc));
        const uint64_t expected_probe_delta = stuttometer::ms_to_qpc_delta(stuttometer::transition_thresholds::PROBE_WINDOW_MS, qpc_freq);
        STUTTO_ASSERT((to_qpc - trig.trigger_timestamp_qpc) == expected_probe_delta);

        engine.on_report_completed(ready_poll);
    }

    // Test 3: Config window_post_ms = 0 + eligible spike -> enters COLLECTING_POST, poll_state false before probe elapses
    {
        stuttometer::TriggerConfig config{};
        config.target_pid = target_pid;
        config.frame_trigger_mode = stuttometer::FrameTriggerMode::STATIC_ONLY;
        config.window_pre_ms = 100.0;
        config.window_post_ms = 0.0; // Configured post window is 0
        config.present_threshold_ms = 25.0;
        config.cooldown_ms = 500.0;
        config.min_report_severity = stuttometer::ReportSeverity::ALL;

        stuttometer::TriggerEngine engine(config, qpc_freq);

        const uint64_t trig_ts = 3000000ULL;
        bool triggered = engine.on_dxgi_present(target_pid, tid, 200.0, trig_ts, 3);
        STUTTO_ASSERT(triggered);

        // Because spike is eligible, effective_post = probe_qpc_ > 0 -> Phase 4 state is COLLECTING_POST, NOT FROZEN!
        STUTTO_ASSERT(engine.current_state() == stuttometer::TriggerState::COLLECTING_POST);

        stuttometer::TriggerInfo trig{};
        uint64_t from_qpc = 0, to_qpc = 0;
        const uint64_t early_poll = stuttometer::get_current_qpc() + stuttometer::ms_to_qpc_delta(10.0, qpc_freq);
        STUTTO_ASSERT(!engine.poll_state(early_poll, trig, from_qpc, to_qpc));

        const uint64_t ready_poll = stuttometer::get_current_qpc()
                                  + stuttometer::ms_to_qpc_delta(stuttometer::transition_thresholds::PROBE_WINDOW_MS + 50.0, qpc_freq);
        STUTTO_ASSERT(engine.poll_state(ready_poll, trig, from_qpc, to_qpc));

        const uint64_t expected_probe_delta = stuttometer::ms_to_qpc_delta(stuttometer::transition_thresholds::PROBE_WINDOW_MS, qpc_freq);
        STUTTO_ASSERT((to_qpc - trig.trigger_timestamp_qpc) == expected_probe_delta);

        engine.on_report_completed(ready_poll);
    }

    std::cout << "  -> Adaptive probe window coupling (D5) PASSED.\n";
}

static void test_dxgi_duplicate_mpo_stop_preserves_canonical_boundary_high_fps() {
    std::cout << "[TEST] Validating duplicate MPO Stop (56) preserves canonical 43-Stop boundary at 333 FPS (C1-3)...\n";

    const uint64_t qpc_freq = 10000000ULL; // 10 MHz synthetic
    stuttometer::FlightRecorder recorder(1024);
    stuttometer::TriggerConfig trig_cfg{};
    trig_cfg.target_pid = 1234;
    trig_cfg.vblank_interval_ms = 5.0; // 200 Hz -> dup_max_us = 2500 us
    trig_cfg.present_threshold_ms = 5.0;
    trig_cfg.frame_trigger_mode = stuttometer::FrameTriggerMode::HYBRID;
    trig_cfg.pacing_profile = stuttometer::PacingProfile::AUTO_ADAPTIVE;
    trig_cfg.cooldown_ms = 100.0;
    stuttometer::TriggerEngine engine(trig_cfg, qpc_freq);

    stuttometer::EtwSessionConfig cfg{};
    cfg.enable_dxgi = true;
    stuttometer::EtwSessionManager mgr(recorder, engine, cfg);
    mgr.set_running_for_test(true);

    const uint32_t pid = 1234;
    const uint32_t tid_std = 100;
    const uint32_t tid_mpo = 200;
    const uint64_t swapchain = 0x00007FF7DEAD0001ULL;

    // 333 FPS = 3.0 ms per frame = 30,000 ticks at 10 MHz.
    // Standard 43-Stop at T + 0.5 ms; duplicate MPO 56-Stop at T + 1.5 ms (+1.0 ms < 2.5 ms dup_max_us).
    // Next frame's 43-Stop arrives at T + 3.5 ms (3.0 ms after prior 43-Stop, but only 2.0 ms after prior 56-Stop!).
    const uint64_t frame_ticks = 30000;
    const uint64_t start_qpc = 10000000ULL;
    uint64_t t = start_qpc;
    constexpr int FRAMES = 20;

    for (int i = 0; i < FRAMES; ++i) {
        push_present_start(mgr, 42, pid, tid_std, t, swapchain);
        push_present_stop (mgr, 43, pid, tid_std, t + 5000);

        push_present_start(mgr, 55, pid, tid_mpo, t + 10000, swapchain);
        push_present_stop (mgr, 56, pid, tid_mpo, t + 15000);

        t += frame_ticks;
    }

    uint64_t drops = 0;
    auto snap = recorder.snapshot(start_qpc, t + frame_ticks, &drops);
    STUTTO_ASSERT(drops == 0);
    STUTTO_ASSERT(snap.size() == FRAMES * 2);

    int std_count = 0;
    int mpo_count = 0;
    for (const auto& rec : snap) {
        const bool is_dup = (rec.flags & stuttometer::EventFlags::DXGI_DUPLICATE_PRESENT_PATH) != 0;
        if (rec.tid == tid_mpo) {
            STUTTO_ASSERT(is_dup);
            ++mpo_count;
        } else {
            STUTTO_ASSERT(rec.tid == tid_std);
            STUTTO_ASSERT(!is_dup);
            if (std_count >= 1) {
                // Frame 0 has has_prev == false (api_dur_us = 500); frames 1..19 must measure ~3000 us (not 2000 us)
                STUTTO_ASSERT(rec.duration_us >= 2998 && rec.duration_us <= 3002);
            }
            ++std_count;
        }
    }
    STUTTO_ASSERT(std_count == FRAMES);
    STUTTO_ASSERT(mpo_count == FRAMES);

    const uint64_t sc_key = stuttometer::make_swapchain_key(pid, swapchain);
    const double baseline_ms = engine.current_stream_baseline_ms_for_test(sc_key, pid, 0);
    STUTTO_ASSERT(baseline_ms >= 2.8 && baseline_ms <= 3.2);

    mgr.set_running_for_test(false);
    std::cout << "  -> High-FPS duplicate MPO boundary preservation (baseline=" << baseline_ms << " ms) PASSED.\n";
}

static void test_kernel_frame_stall_benchmark_suppression_and_non_finite() {
    std::cout << "[TEST] Validating on_kernel_frame_stall benchmark ingest, COOLDOWN suppression & non-finite guard (C2-1)...\n";

    const uint64_t qpc_freq = stuttometer::get_qpc_frequency();
    stuttometer::TriggerConfig cfg{};
    cfg.target_pid = 5555;
    cfg.vblank_interval_ms = 16.666;
    cfg.kernel_frame_stall_min_missed_vblanks = 2;
    cfg.present_threshold_ms = 16.67;
    cfg.frame_trigger_mode = stuttometer::FrameTriggerMode::HYBRID;
    cfg.spike_multiplier = 2.0;
    cfg.min_spike_delta_ms = 4.0;
    cfg.window_post_ms = 30.0;
    cfg.cooldown_ms = 1000.0;
    cfg.min_report_severity = stuttometer::ReportSeverity::ALL;

    stuttometer::TriggerEngine engine(cfg, qpc_freq);
    stuttometer::SessionBenchmark benchmark(qpc_freq);
    benchmark.retarget(5555);
    engine.set_benchmark_sink(&benchmark);

    // Advance past 1s attach grace AFTER TriggerEngine construction
    uint64_t k_ts = stuttometer::get_current_qpc() + stuttometer::ms_to_qpc_delta(1500.0, qpc_freq);
    const uint64_t flip_key = stuttometer::make_flip_key(0, 0, 5555);

    // 10 normal 8.33ms frames: must ingest into benchmark and emit zero VBLANK_FLOOR filters
    for (int i = 0; i < 10; ++i) {
        k_ts += stuttometer::ms_to_qpc_delta(8.33, qpc_freq);
        STUTTO_ASSERT(!engine.on_kernel_frame_stall(5555, 6666, 8.33, k_ts, flip_key, 0));
    }
    STUTTO_ASSERT(engine.filtered_reports() == 0);
    auto s1 = benchmark.get_summary();
    STUTTO_ASSERT(s1.total_frames == 10);
    STUTTO_ASSERT(s1.minor_stutters == 0);

    // Trigger valid 40ms stall -> COLLECTING_POST -> force COOLDOWN via on_report_completed
    k_ts += stuttometer::ms_to_qpc_delta(40.0, qpc_freq);
    STUTTO_ASSERT(engine.on_kernel_frame_stall(5555, 6666, 40.0, k_ts, flip_key, 0));
    engine.on_report_completed(k_ts);
    STUTTO_ASSERT(engine.current_state() == stuttometer::TriggerState::COOLDOWN);

    // While in COOLDOWN, send a below-floor stutter candidate (20ms > 2x 8.33ms, missed=1 < 2):
    // must be suppressed (suppressed_trigger_count == 1) without recording VBLANK_FLOOR
    k_ts += stuttometer::ms_to_qpc_delta(20.0, qpc_freq);
    STUTTO_ASSERT(!engine.on_kernel_frame_stall(5555, 6666, 20.0, k_ts, flip_key, 0));
    STUTTO_ASSERT(engine.filtered_reports() == 0);
    STUTTO_ASSERT(engine.suppressed_trigger_count() == 1);

    // Expire cooldown back to ARMED
    stuttometer::TriggerInfo tmp{};
    uint64_t fq = 0, tq = 0;
    k_ts += stuttometer::ms_to_qpc_delta(1500.0, qpc_freq);
    STUTTO_ASSERT(!engine.poll_state(k_ts, tmp, fq, tq));
    STUTTO_ASSERT(engine.current_state() == stuttometer::TriggerState::ARMED);

    const uint64_t frames_before = benchmark.get_summary().total_frames;
    const double bad_vals[5] = {
        std::numeric_limits<double>::quiet_NaN(),
        std::numeric_limits<double>::infinity(),
        -std::numeric_limits<double>::infinity(),
        0.0,
        -5.0
    };
    for (double v : bad_vals) {
        k_ts += stuttometer::ms_to_qpc_delta(10.0, qpc_freq);
        STUTTO_ASSERT(!engine.on_kernel_frame_stall(5555, 6666, v, k_ts, flip_key, 0));
    }
    STUTTO_ASSERT(engine.filtered_reports() == 0);
    STUTTO_ASSERT(benchmark.get_summary().total_frames == frames_before);

    engine.set_benchmark_sink(nullptr);
    std::cout << "  -> on_kernel_frame_stall benchmark ingest, COOLDOWN suppression & non-finite guard (C2-1) PASSED.\n";
}

static void test_kernel_gpu_upgrade_in_hybrid_and_dynamic_modes_unwarmed_flip_key() {
    std::cout << "[TEST] Validating COLLECTING_POST GPU upgrade in HYBRID & DYNAMIC_ONLY with un-warmed flip_key (C2-3)...\n";

    const uint64_t qpc_freq = stuttometer::get_qpc_frequency();
    const stuttometer::FrameTriggerMode modes[2] = {
        stuttometer::FrameTriggerMode::HYBRID,
        stuttometer::FrameTriggerMode::DYNAMIC_ONLY
    };

    for (auto mode : modes) {
        stuttometer::TriggerConfig cfg{};
        cfg.target_pid = 4242;
        cfg.frame_trigger_mode = mode;
        cfg.present_threshold_ms = 16.67;
        cfg.vblank_interval_ms = 16.666;
        cfg.kernel_frame_stall_min_missed_vblanks = 2;
        cfg.spike_multiplier = 2.0;
        cfg.min_spike_delta_ms = 4.0;
        cfg.window_post_ms = 30.0;
        cfg.cooldown_ms = 500.0;
        cfg.min_report_severity = stuttometer::ReportSeverity::ALL;

        stuttometer::TriggerEngine engine(cfg, qpc_freq);
        uint64_t ts = stuttometer::get_current_qpc();
        const uint64_t dxgi_key = 0xAA01ULL;
        const uint64_t unwarmed_flip_key = 0xBB02ULL;

        // Warm up DXGI stream (10 frames @ 8.0 ms)
        for (int i = 0; i < 10; ++i) {
            ts += stuttometer::ms_to_qpc_delta(8.0, qpc_freq);
            STUTTO_ASSERT(!engine.on_dxgi_present(4242, 100, 8.0, ts, dxgi_key, 1));
        }

        // Fire DXGI relative spike (25.0 ms) -> COLLECTING_POST
        ts += stuttometer::ms_to_qpc_delta(25.0, qpc_freq);
        STUTTO_ASSERT(engine.on_dxgi_present(4242, 100, 25.0, ts, dxgi_key, 1));
        STUTTO_ASSERT(engine.current_state() == stuttometer::TriggerState::COLLECTING_POST);

        // Below-vblank-floor kernel event (20.0 ms, missed=1 < 2) on un-warmed flip_key: must NOT record VBLANK_FLOOR
        STUTTO_ASSERT(!engine.on_kernel_frame_stall(4242, 700, 20.0, ts + 1000, unwarmed_flip_key, 4));
        STUTTO_ASSERT(engine.filtered_reports() == 0);

        // Eligible 45.0 ms kernel stall on un-warmed flip_key -> upgrades staged payload
        STUTTO_ASSERT(engine.on_kernel_frame_stall(4242, 777, 45.0, ts + 2000, unwarmed_flip_key, 5));

        // Smaller eligible 35.0 ms stall -> still returns true, preserves larger 45.0 ms staged payload
        STUTTO_ASSERT(engine.on_kernel_frame_stall(4242, 888, 35.0, ts + 3000, unwarmed_flip_key, 6));

        // Poll anchored after on_dxgi_present (> 350ms probe window, < 5000ms watchdog)
        stuttometer::TriggerInfo trig{};
        uint64_t fq = 0, tq = 0;
        const uint64_t poll_qpc = stuttometer::get_current_qpc() + stuttometer::ms_to_qpc_delta(400.0, qpc_freq);
        STUTTO_ASSERT(engine.poll_state(poll_qpc, trig, fq, tq));
        STUTTO_ASSERT(trig.source == stuttometer::TriggerSource::KERNEL_FRAME_STALL);
        STUTTO_ASSERT(std::abs(trig.duration_ms - 45.0) < 0.01);
        STUTTO_ASSERT(trig.target_tid == 777);
        STUTTO_ASSERT(trig.cpu_index == 5);
        STUTTO_ASSERT(trig.spike_ratio > 5.0);
        engine.on_report_completed(poll_qpc);
    }

    std::cout << "  -> COLLECTING_POST GPU upgrade in HYBRID & DYNAMIC_ONLY (C2-3) PASSED.\n";
}

static void test_staged_gpu_payload_isolation_across_cycles_and_non_dxgi_sources() {
    std::cout << "[TEST] Validating staged_gpu_payload_ isolation across cycles & non-DXGI sources (C2-4)...\n";

    const uint64_t qpc_freq = stuttometer::get_qpc_frequency();

    // Subtest 1: Cross-cycle clear on on_report_completed
    {
        stuttometer::TriggerConfig cfg{};
        cfg.target_pid = 4242;
        cfg.frame_trigger_mode = stuttometer::FrameTriggerMode::STATIC_ONLY;
        cfg.present_threshold_ms = 5.0;
        cfg.vblank_interval_ms = 16.666;
        cfg.kernel_frame_stall_min_missed_vblanks = 1;
        cfg.dwm_min_missed_vblanks = 1;
        cfg.window_post_ms = 30.0;
        cfg.cooldown_ms = 100.0;
        cfg.min_report_severity = stuttometer::ReportSeverity::ALL;

        stuttometer::TriggerEngine engine(cfg, qpc_freq);
        uint64_t t = stuttometer::get_current_qpc();

        auto stage_and_abort = [&]() {
            STUTTO_ASSERT(engine.on_dxgi_present(4242, 100, 20.0, t, 0x1001ULL, 0));
            STUTTO_ASSERT(engine.on_kernel_frame_stall(4242, 777, 45.0, t + 1000, 0x2002ULL, 3));
            engine.on_report_completed(t + 2000);
            t += stuttometer::ms_to_qpc_delta(200.0, qpc_freq);
            stuttometer::TriggerInfo dummy{};
            uint64_t fq = 0, tq = 0;
            STUTTO_ASSERT(!engine.poll_state(t, dummy, fq, tq));
            STUTTO_ASSERT(engine.current_state() == stuttometer::TriggerState::ARMED);
        };

        // 1a: AUDIO_GLITCH must not be corrupted into KERNEL_FRAME_STALL
        stage_and_abort();
        STUTTO_ASSERT(engine.on_audio_glitch(4242, 200, 2, t, 1));
        {
            stuttometer::TriggerInfo trig{};
            uint64_t fq = 0, tq = 0;
            const uint64_t poll_t = stuttometer::get_current_qpc() + stuttometer::ms_to_qpc_delta(400.0, qpc_freq);
            STUTTO_ASSERT(engine.poll_state(poll_t, trig, fq, tq));
            STUTTO_ASSERT(trig.source == stuttometer::TriggerSource::AUDIO_GLITCH);
            STUTTO_ASSERT(trig.duration_ms == 0.0);
            engine.on_report_completed(poll_t);
            t = poll_t + stuttometer::ms_to_qpc_delta(200.0, qpc_freq);
            STUTTO_ASSERT(!engine.poll_state(t, trig, fq, tq));
        }

        // 1b: DWM_GLITCH must not be corrupted into KERNEL_FRAME_STALL
        stage_and_abort();
        STUTTO_ASSERT(engine.on_dwm_glitch(4242, 300, 1, 16.67, t, 2));
        {
            stuttometer::TriggerInfo trig{};
            uint64_t fq = 0, tq = 0;
            const uint64_t poll_t = stuttometer::get_current_qpc() + stuttometer::ms_to_qpc_delta(400.0, qpc_freq);
            STUTTO_ASSERT(engine.poll_state(poll_t, trig, fq, tq));
            STUTTO_ASSERT(trig.source == stuttometer::TriggerSource::DWM_GLITCH);
            STUTTO_ASSERT(std::abs(trig.duration_ms - 16.67) < 0.01);
            engine.on_report_completed(poll_t);
            t = poll_t + stuttometer::ms_to_qpc_delta(200.0, qpc_freq);
            STUTTO_ASSERT(!engine.poll_state(t, trig, fq, tq));
        }

        // 1c: Subsequent smaller DXGI_PRESENT_STUTTER (10.0 ms) must NOT inherit stale 45.0 ms payload
        stage_and_abort();
        STUTTO_ASSERT(engine.on_dxgi_present(4242, 100, 10.0, t, 0x1001ULL, 0));
        {
            stuttometer::TriggerInfo trig{};
            uint64_t fq = 0, tq = 0;
            const uint64_t poll_t = stuttometer::get_current_qpc() + stuttometer::ms_to_qpc_delta(400.0, qpc_freq);
            STUTTO_ASSERT(engine.poll_state(poll_t, trig, fq, tq));
            STUTTO_ASSERT(trig.source == stuttometer::TriggerSource::DXGI_PRESENT_STUTTER);
            STUTTO_ASSERT(std::abs(trig.duration_ms - 10.0) < 0.01);
            engine.on_report_completed(poll_t);
        }
    }

    // Subtest 2: Fresh TriggerEngine (no prior DXGI) rejects kernel stall during AUDIO_GLITCH & DWM_GLITCH COLLECTING_POST
    {
        stuttometer::TriggerConfig cfg{};
        cfg.target_pid = 4242;
        cfg.frame_trigger_mode = stuttometer::FrameTriggerMode::STATIC_ONLY;
        cfg.present_threshold_ms = 16.67;
        cfg.vblank_interval_ms = 16.666;
        cfg.kernel_frame_stall_min_missed_vblanks = 1;
        cfg.dwm_min_missed_vblanks = 1;
        cfg.window_post_ms = 30.0;
        cfg.cooldown_ms = 100.0;
        cfg.min_report_severity = stuttometer::ReportSeverity::ALL;

        stuttometer::TriggerEngine engine(cfg, qpc_freq);
        uint64_t t = stuttometer::get_current_qpc();

        // During AUDIO_GLITCH COLLECTING_POST
        STUTTO_ASSERT(engine.on_audio_glitch(4242, 200, 2, t, 1));
        STUTTO_ASSERT(!engine.on_kernel_frame_stall(4242, 777, 45.0, t + 1000, 0x2002ULL, 3));
        STUTTO_ASSERT(engine.suppressed_trigger_count() == 1);
        {
            stuttometer::TriggerInfo trig{};
            uint64_t fq = 0, tq = 0;
            const uint64_t poll_t = stuttometer::get_current_qpc() + stuttometer::ms_to_qpc_delta(400.0, qpc_freq);
            STUTTO_ASSERT(engine.poll_state(poll_t, trig, fq, tq));
            STUTTO_ASSERT(trig.source == stuttometer::TriggerSource::AUDIO_GLITCH);
            engine.on_report_completed(poll_t);
            t = poll_t + stuttometer::ms_to_qpc_delta(200.0, qpc_freq);
            STUTTO_ASSERT(!engine.poll_state(t, trig, fq, tq));
        }

        // During DWM_GLITCH COLLECTING_POST
        STUTTO_ASSERT(engine.on_dwm_glitch(4242, 300, 1, 16.67, t, 2));
        STUTTO_ASSERT(!engine.on_kernel_frame_stall(4242, 777, 45.0, t + 1000, 0x2002ULL, 3));
        STUTTO_ASSERT(engine.suppressed_trigger_count() == 2);
        {
            stuttometer::TriggerInfo trig{};
            uint64_t fq = 0, tq = 0;
            const uint64_t poll_t = stuttometer::get_current_qpc() + stuttometer::ms_to_qpc_delta(400.0, qpc_freq);
            STUTTO_ASSERT(engine.poll_state(poll_t, trig, fq, tq));
            STUTTO_ASSERT(trig.source == stuttometer::TriggerSource::DWM_GLITCH);
            engine.on_report_completed(poll_t);
        }
    }

    std::cout << "  -> staged_gpu_payload_ isolation across cycles & non-DXGI sources (C2-4) PASSED.\n";
}

static void test_dwm_glitch_symmetric_suppression_before_vblank_floor() {
    std::cout << "[TEST] Validating on_dwm_glitch symmetric suppression before VBLANK_FLOOR (C2-10)...\n";

    const uint64_t qpc_freq = stuttometer::get_qpc_frequency();
    stuttometer::TriggerConfig cfg{};
    cfg.dwm_min_missed_vblanks = 2;
    cfg.vblank_interval_ms = 16.666;
    cfg.window_post_ms = 30.0;
    cfg.cooldown_ms = 1000.0;
    cfg.min_report_severity = stuttometer::ReportSeverity::ALL;

    stuttometer::TriggerEngine engine(cfg, qpc_freq);
    const uint64_t t0 = stuttometer::get_current_qpc();

    // Fire valid DWM glitch -> COLLECTING_POST
    STUTTO_ASSERT(engine.on_dwm_glitch(888, 999, 2, 33.34, t0, 0));
    STUTTO_ASSERT(engine.current_state() == stuttometer::TriggerState::COLLECTING_POST);

    // Below-count and below-duration DWM glitches during COLLECTING_POST: suppressed, NOT VBLANK_FLOOR
    STUTTO_ASSERT(!engine.on_dwm_glitch(888, 999, 1, 16.67, t0 + stuttometer::ms_to_qpc_delta(1.0, qpc_freq), 0));
    STUTTO_ASSERT(!engine.on_dwm_glitch(888, 999, 2, 5.0, t0 + stuttometer::ms_to_qpc_delta(2.0, qpc_freq), 0));
    STUTTO_ASSERT(engine.filtered_reports() == 0);
    STUTTO_ASSERT(engine.suppressed_trigger_count() == 2);

    // Transition to COOLDOWN
    stuttometer::TriggerInfo trig{};
    uint64_t fq = 0, tq = 0;
    const uint64_t poll_t = stuttometer::get_current_qpc() + stuttometer::ms_to_qpc_delta(400.0, qpc_freq);
    STUTTO_ASSERT(engine.poll_state(poll_t, trig, fq, tq));
    engine.on_report_completed(poll_t);
    STUTTO_ASSERT(engine.current_state() == stuttometer::TriggerState::COOLDOWN);

    // Below-count DWM glitch during COOLDOWN: suppressed, NOT VBLANK_FLOOR
    STUTTO_ASSERT(!engine.on_dwm_glitch(888, 999, 1, 16.67, poll_t + stuttometer::ms_to_qpc_delta(5.0, qpc_freq), 0));
    STUTTO_ASSERT(engine.filtered_reports() == 0);
    STUTTO_ASSERT(engine.suppressed_trigger_count() == 3);

    std::cout << "  -> on_dwm_glitch symmetric suppression before VBLANK_FLOOR (C2-10) PASSED.\n";
}

static void test_monitor_all_per_pid_dxgi_isolation_and_eviction() {
    std::cout << "[TEST] Validating Monitor-All per-PID DXGI isolation & stale eviction (C2-11)...\n";

    const uint64_t qpc_freq = stuttometer::get_qpc_frequency();
    stuttometer::TriggerConfig cfg{};
    cfg.target_pid = 0;
    cfg.target_process_name = "";
    cfg.frame_trigger_mode = stuttometer::FrameTriggerMode::STATIC_ONLY;
    cfg.present_threshold_ms = 16.67;
    cfg.vblank_interval_ms = 16.666;
    cfg.kernel_frame_stall_min_missed_vblanks = 1;
    cfg.window_post_ms = 0.0;
    cfg.cooldown_ms = 100.0;
    cfg.min_report_severity = stuttometer::ReportSeverity::ALL;

    stuttometer::TriggerEngine engine(cfg, qpc_freq);
    const uint64_t t0 = stuttometer::get_current_qpc();

    // Background DXGI app PID 1001 presents normally
    STUTTO_ASSERT(!engine.on_dxgi_present(1001, 1, 10.0, t0, 0x1001ULL, 0));

    // PID 1001 kernel stall is suppressed by PID 1001's active DXGI
    STUTTO_ASSERT(!engine.on_kernel_frame_stall(1001, 1, 40.0, t0 + stuttometer::ms_to_qpc_delta(10.0, qpc_freq), 0xA001ULL, 0));

    // Non-DXGI app PID 2002 kernel stall MUST trigger (not suppressed by PID 1001)
    STUTTO_ASSERT(engine.on_kernel_frame_stall(2002, 2, 40.0, t0 + stuttometer::ms_to_qpc_delta(10.0, qpc_freq), 0xA002ULL, 0));

    stuttometer::TriggerInfo trig{};
    uint64_t fq = 0, tq = 0;
    const uint64_t poll_t = stuttometer::get_current_qpc() + stuttometer::ms_to_qpc_delta(400.0, qpc_freq);
    STUTTO_ASSERT(engine.poll_state(poll_t, trig, fq, tq));
    STUTTO_ASSERT(trig.source == stuttometer::TriggerSource::KERNEL_FRAME_STALL);
    STUTTO_ASSERT(trig.target_pid == 2002);
    engine.on_report_completed(poll_t);

    // Expire cooldown -> ARMED
    const uint64_t armed_t = poll_t + stuttometer::ms_to_qpc_delta(200.0, qpc_freq);
    STUTTO_ASSERT(!engine.poll_state(armed_t, trig, fq, tq));
    STUTTO_ASSERT(engine.current_state() == stuttometer::TriggerState::ARMED);

    // Evict stale entries (> 30s) -> PID 1001 removed from dxgi_pid_timestamps_
    engine.evict_stale_pacing_entries(
        t0 + stuttometer::ms_to_qpc_delta(35000.0, qpc_freq),
        stuttometer::ms_to_qpc_delta(30000.0, qpc_freq)
    );

    // Inject PID 1001 kernel stall at t0 + 100ms (strictly inside 2s staleness window):
    // ONLY succeeds if PID 1001 was genuinely evicted from dxgi_pid_timestamps_
    STUTTO_ASSERT(engine.on_kernel_frame_stall(1001, 1, 40.0, t0 + stuttometer::ms_to_qpc_delta(100.0, qpc_freq), 0xA001ULL, 0));

    std::cout << "  -> Monitor-All per-PID DXGI isolation & stale eviction (C2-11) PASSED.\n";
}

static void test_dwm_glitch_non_finite_duration_rejected() {
    std::cout << "[TEST] Validating on_dwm_glitch non-finite & non-positive duration guard (C2-12)...\n";

    const uint64_t qpc_freq = stuttometer::get_qpc_frequency();
    stuttometer::TriggerConfig cfg{};
    cfg.dwm_min_missed_vblanks = 1;
    cfg.vblank_interval_ms = 16.666;
    cfg.min_report_severity = stuttometer::ReportSeverity::ALL;

    stuttometer::TriggerEngine engine(cfg, qpc_freq);
    const uint64_t t0 = stuttometer::get_current_qpc();

    const double bad_vals[5] = {
        std::numeric_limits<double>::quiet_NaN(),
        std::numeric_limits<double>::infinity(),
        -std::numeric_limits<double>::infinity(),
        0.0,
        -10.0
    };
    for (int i = 0; i < 5; ++i) {
        STUTTO_ASSERT(!engine.on_dwm_glitch(888, 999, 2, bad_vals[i], t0 + static_cast<uint64_t>(i) * 1000ULL, 0));
    }
    STUTTO_ASSERT(engine.filtered_reports() == 0);
    STUTTO_ASSERT(engine.suppressed_trigger_count() == 0);
    STUTTO_ASSERT(engine.current_state() == stuttometer::TriggerState::ARMED);

    std::cout << "  -> on_dwm_glitch non-finite duration guard (C2-12) PASSED.\n";
}

static void test_dxgkrnl_task68_profiler_suppressed() {
    std::cout << "[TEST] Validating DxgKrnl Task 68 (Profiler, removed per Q6=B) complete suppression...\n";

    auto run_case = [](bool enable_present_stream, int expected_ndjson_lines) {
        const std::filesystem::path tmp_path =
            std::filesystem::temp_directory_path() / "stutto_test_task68_ndjson_only.ndjson";
        std::error_code ec;
        std::filesystem::remove(tmp_path, ec);

        stuttometer::FlightRecorder recorder(1024);
        stuttometer::TriggerConfig trig_cfg{};
        trig_cfg.target_pid = 4321;
        stuttometer::TriggerEngine engine(trig_cfg, 10000000);

        stuttometer::EtwSessionConfig cfg{};
        cfg.enable_dxgkrnl = true;
        cfg.enable_dxgkrnl_present_stream = enable_present_stream;

        stuttometer::EtwSessionManager mgr(recorder, engine, cfg);
        mgr.set_running_for_test(true);

        auto writer = stuttometer::NdjsonWriter::create_for_file(tmp_path, 10 * 1024 * 1024, 1, 1024);
        STUTTO_ASSERT(writer != nullptr);
        mgr.set_ndjson_writer(writer.get());

        const uint32_t present_ids[2] = { 0x12345678U, 0x12345679U };
        for (int i = 0; i < 2; ++i) {
            uint32_t pid_payload = present_ids[i];
            EVENT_RECORD ev{};
            ev.UserContext = &mgr;
            ev.EventHeader.ProviderId = stuttometer::DXGKRNL_PROVIDER_GUID;
            ev.EventHeader.EventDescriptor.Task = 68;
            ev.EventHeader.EventDescriptor.Id = 106;
            ev.EventHeader.EventDescriptor.Opcode = 2; // Present_Stop
            ev.EventHeader.ProcessId = 4321;
            ev.EventHeader.ThreadId = 8765;
            ev.EventHeader.TimeStamp.QuadPart = 10000000LL + i * 50000LL;
            ev.UserData = &pid_payload;
            ev.UserDataLength = sizeof(pid_payload);
            stuttometer::EtwSessionManager::on_event_record(&ev);
        }

        mgr.set_ndjson_writer(nullptr);
        writer->stop();
        writer.reset();

        // 1. Zero FlightRecorder retention
        uint64_t drops = 0;
        auto snap = recorder.snapshot(0, UINT64_MAX, &drops);
        STUTTO_ASSERT(drops == 0);
        STUTTO_ASSERT(snap.empty());

        // 2. Zero last_flip_table_ eviction/failure pressure
        STUTTO_ASSERT(mgr.unpaired_evictions() == 0);
        STUTTO_ASSERT(mgr.insertion_failures() == 0);

        // 3. NDJSON stream fidelity (0 when default-suppressed, 2 when opt-in enabled)
        std::ifstream ifs(tmp_path);
        STUTTO_ASSERT(ifs.is_open());
        int matched = 0;
        std::string line;
        while (std::getline(ifs, line)) {
            if (line.empty()) continue;
            auto j = nlohmann::json::parse(line);
            if (j.value("cat", "") == "DXGKRNL_PRESENT") {
                STUTTO_ASSERT(j.value("dur_us", 999999) == 0);
                STUTTO_ASSERT(j.value("pid", 0U) == 4321U);
                ++matched;
            }
        }
        STUTTO_ASSERT(matched == expected_ndjson_lines);

        ifs.close();
        std::filesystem::remove(tmp_path, ec);
    };

    run_case(false, 0);
    run_case(true, 0); // Task 68 is Profiler (not Present) — removed per Q6=B.
    std::cout << "  -> DxgKrnl Task 68 complete suppression (removed per Q6=B) PASSED.\n";
}

static void test_long_stall_expands_pre_window() {
    std::cout << "[TEST] Verifying long stall (>250ms) expands pre_window_qpc_ (#2)...\n";
    const uint64_t qpc_freq = stuttometer::get_qpc_frequency();
    stuttometer::TriggerConfig cfg{};
    cfg.target_pid = 4242;
    cfg.frame_trigger_mode = stuttometer::FrameTriggerMode::STATIC_ONLY;
    cfg.present_threshold_ms = 16.67;
    cfg.window_pre_ms = 250.0;
    cfg.window_post_ms = 0.0;
    cfg.min_report_severity = stuttometer::ReportSeverity::ALL;
    stuttometer::TriggerEngine engine(cfg, qpc_freq);

    const uint64_t trig_qpc = stuttometer::get_current_qpc();
    STUTTO_ASSERT(engine.on_dxgi_present(4242, 101, 400.0, trig_qpc, 1, 0));

    stuttometer::TriggerInfo trig{};
    uint64_t from_qpc = 0, to_qpc = 0;
    STUTTO_ASSERT(engine.poll_state(trig_qpc + stuttometer::ms_to_qpc_delta(1000.0, qpc_freq), trig, from_qpc, to_qpc));
    const double pre_ms = stuttometer::qpc_delta_to_ms(trig_qpc - from_qpc, qpc_freq);
    STUTTO_ASSERT(pre_ms >= 449.9);
    engine.on_report_completed(trig_qpc);
    std::cout << "  -> Long stall pre-window expansion PASSED.\n";
}

static void test_collecting_post_gpu_upgrade_bounded() {
    std::cout << "[TEST] Verifying COLLECTING_POST GPU upgrade rejects late stalls (#8)...\n";
    const uint64_t qpc_freq = stuttometer::get_qpc_frequency();
    stuttometer::TriggerConfig cfg{};
    cfg.target_pid = 4242;
    cfg.frame_trigger_mode = stuttometer::FrameTriggerMode::HYBRID;
    cfg.present_threshold_ms = 16.67;
    cfg.vblank_interval_ms = 16.67;
    cfg.window_post_ms = 30.0;
    cfg.enable_kernel_frame_stall = true;
    cfg.kernel_frame_stall_min_missed_vblanks = 1;
    cfg.min_report_severity = stuttometer::ReportSeverity::WARNING;
    stuttometer::TriggerEngine engine(cfg, qpc_freq);

    uint64_t t = stuttometer::get_current_qpc() - stuttometer::ms_to_qpc_delta(500.0, qpc_freq);
    for (int i = 0; i < 16; ++i) {
        t += stuttometer::ms_to_qpc_delta(10.0, qpc_freq);
        (void)engine.on_dxgi_present(4242, 101, 10.0, t, 1, 0);
    }

    // Probe-eligible DXGI trigger (40ms, baseline 10ms -> 350ms COLLECTING_POST)
    const uint64_t t0 = stuttometer::get_current_qpc();
    STUTTO_ASSERT(engine.on_dxgi_present(4242, 101, 40.0, t0, 1, 0));
    STUTTO_ASSERT(engine.current_state() == stuttometer::TriggerState::COLLECTING_POST);

    // Late MMIOFlip at +250 ms (> 30 ms upgrade window) must be rejected
    STUTTO_ASSERT(!engine.on_kernel_frame_stall(4242, 202, 120.0, t0 + stuttometer::ms_to_qpc_delta(250.0, qpc_freq), 1, 2));

    // In-window MMIOFlip at +10 ms (<= 30 ms) must upgrade
    STUTTO_ASSERT(engine.on_kernel_frame_stall(4242, 303, 90.0, t0 + stuttometer::ms_to_qpc_delta(10.0, qpc_freq), 1, 3));

    stuttometer::TriggerInfo trig{};
    uint64_t from_qpc = 0, to_qpc = 0;
    STUTTO_ASSERT(engine.poll_state(t0 + stuttometer::ms_to_qpc_delta(400.0, qpc_freq), trig, from_qpc, to_qpc));
    STUTTO_ASSERT(trig.source == stuttometer::TriggerSource::KERNEL_FRAME_STALL);
    STUTTO_ASSERT(std::abs(trig.duration_ms - 90.0) < 0.1);
    STUTTO_ASSERT(trig.target_tid == 303);
    engine.on_report_completed(t0 + stuttometer::ms_to_qpc_delta(400.0, qpc_freq));
    std::cout << "  -> COLLECTING_POST GPU upgrade bounding PASSED.\n";
}

static void test_judder_gap_closed_skips_redundant_post_wait() {
    std::cout << "[TEST] Verifying gap-closed judder transitions directly to FROZEN (#11a)...\n";
    const uint64_t qpc_freq = stuttometer::get_qpc_frequency();
    stuttometer::TriggerConfig cfg{};
    cfg.target_pid = 4242;
    cfg.frame_trigger_mode = stuttometer::FrameTriggerMode::HYBRID;
    cfg.vblank_interval_ms = 16.67;
    cfg.present_threshold_ms = 100.0;
    cfg.window_post_ms = 30.0;
    cfg.enable_judder_detection = true;
    cfg.judder_min_alternations = 5;
    cfg.judder_swing_ratio = 0.35;
    cfg.min_report_severity = stuttometer::ReportSeverity::WARNING;
    stuttometer::TriggerEngine engine(cfg, qpc_freq);

    const uint64_t now_qpc = stuttometer::get_current_qpc();
    uint64_t qpc = now_qpc - stuttometer::ms_to_qpc_delta(1200.0, qpc_freq);
    for (int i = 0; i < 20; ++i) {
        qpc += stuttometer::ms_to_qpc_delta(16.666, qpc_freq);
        (void)engine.on_dxgi_present(4242, 101, 16.666, qpc, 1, 0);
    }
    const double pat[6] = { 28.0, 5.0, 28.0, 5.0, 28.0, 5.0 };
    for (double d : pat) {
        qpc += stuttometer::ms_to_qpc_delta(d, qpc_freq);
        (void)engine.on_dxgi_present(4242, 101, d, qpc, 1, 0);
    }

    // Gap-close after 510 ms (now_qpc - last_alt_qpc >= 500 ms >= 30 ms) -> immediate FROZEN
    qpc += stuttometer::ms_to_qpc_delta(510.0, qpc_freq);
    STUTTO_ASSERT(engine.on_dxgi_present(4242, 101, 16.666, qpc, 1, 0));
    STUTTO_ASSERT(engine.current_state() == stuttometer::TriggerState::FROZEN);

    stuttometer::TriggerInfo trig{};
    uint64_t from_qpc = 0, to_qpc = 0;
    STUTTO_ASSERT(engine.poll_state(now_qpc, trig, from_qpc, to_qpc));
    engine.on_report_completed(now_qpc);
    std::cout << "  -> Gap-closed judder immediate FROZEN PASSED.\n";
}

static void test_dwm_zero_missed_vblanks_not_filtered() {
    std::cout << "[TEST] Verifying DWM missed_vblanks == 0 does not increment filtered_reports (#12a)...\n";
    const uint64_t qpc_freq = stuttometer::get_qpc_frequency();
    stuttometer::FlightRecorder recorder(1024);
    stuttometer::TriggerConfig cfg{};
    cfg.target_pid = 0;
    cfg.vblank_interval_ms = 16.67;
    cfg.enable_dwm_glitch = true;
    cfg.dwm_min_missed_vblanks = 1;
    stuttometer::TriggerEngine engine(cfg, qpc_freq);
    stuttometer::EtwSessionConfig etw_cfg{};
    etw_cfg.enable_dwm_core = true;
    stuttometer::EtwSessionManager mgr(recorder, engine, etw_cfg);
    mgr.set_running_for_test(true);

    uint8_t payload[96]{};
    const uint64_t ev_qpc_period = static_cast<uint64_t>(std::llround((16.67 / 1000.0) * qpc_freq));
    std::memcpy(payload + stuttometer::dwm_layout::schedule_glitch::OFFSET_QPC_FREQUENCY, &qpc_freq, sizeof(qpc_freq));
    std::memcpy(payload + stuttometer::dwm_layout::schedule_glitch::OFFSET_QPC_PERIOD, &ev_qpc_period, sizeof(ev_qpc_period));
    EVENT_RECORD ev{};
    ev.UserContext = &mgr;
    ev.EventHeader.ProviderId = stuttometer::DWM_CORE_PROVIDER_GUID;
    ev.EventHeader.EventDescriptor.Task = stuttometer::dwm_layout::schedule_glitch::TASK_ID;
    ev.EventHeader.EventDescriptor.Id = stuttometer::dwm_layout::schedule_glitch::EVENT_ID;
    ev.EventHeader.EventDescriptor.Opcode = stuttometer::dwm_layout::schedule_glitch::OPCODE;
    ev.EventHeader.EventDescriptor.Version = stuttometer::dwm_layout::schedule_glitch::VERSION;
    ev.EventHeader.ProcessId = 500;
    ev.EventHeader.ThreadId = 600;
    ev.EventHeader.TimeStamp.QuadPart = static_cast<LONGLONG>(stuttometer::get_current_qpc());
    ev.UserData = payload;
    ev.UserDataLength = sizeof(payload);

    mgr.on_event_record(&ev);
    auto snap = recorder.snapshot(0, UINT64_MAX);
    STUTTO_ASSERT(snap.size() == 0);
    STUTTO_ASSERT(engine.filtered_reports() == 0);
    std::cout << "  -> DWM missed_vblanks == 0 filtering PASSED.\n";
}

static void test_on_report_completed_skip_cooldown() {
    std::cout << "[TEST] Verifying on_report_completed(skip_cooldown=true) returns directly to ARMED (#14a)...\n";
    const uint64_t qpc_freq = stuttometer::get_qpc_frequency();
    stuttometer::TriggerConfig cfg{};
    cfg.target_pid = 4242;
    cfg.frame_trigger_mode = stuttometer::FrameTriggerMode::STATIC_ONLY;
    cfg.present_threshold_ms = 16.67;
    cfg.cooldown_ms = 1000.0;
    cfg.window_post_ms = 0.0;
    cfg.min_report_severity = stuttometer::ReportSeverity::ALL;
    stuttometer::TriggerEngine engine(cfg, qpc_freq);

    const uint64_t t0 = stuttometer::get_current_qpc();
    STUTTO_ASSERT(engine.on_dxgi_present(4242, 101, 30.0, t0, 1, 0));
    engine.on_report_completed(t0, true);
    STUTTO_ASSERT(engine.current_state() == stuttometer::TriggerState::ARMED);
    STUTTO_ASSERT(engine.on_dxgi_present(4242, 101, 30.0, t0 + 100, 1, 0));
    engine.on_report_completed(t0 + 100, false);
    STUTTO_ASSERT(engine.current_state() == stuttometer::TriggerState::COOLDOWN);
    std::cout << "  -> skip_cooldown immediate ARMED PASSED.\n";
}

static void test_audio_glitch_burst_aggregation() {
    std::cout << "[TEST] Validating audio glitch burst aggregation & cross-cycle isolation...\n";
    const uint64_t qpc_freq = stuttometer::get_qpc_frequency();
    stuttometer::TriggerConfig cfg{};
    cfg.target_pid = 4242;
    cfg.window_post_ms = 30.0;
    cfg.cooldown_ms = 100.0;
    cfg.audio_trigger_enabled = true;
    cfg.min_report_severity = stuttometer::ReportSeverity::ALL;

    stuttometer::TriggerEngine engine(cfg, qpc_freq);
    const uint64_t t0 = stuttometer::get_current_qpc();
    const uint64_t step = stuttometer::ms_to_qpc_delta(2.0, qpc_freq);

    // Fire 3 audio glitches within COLLECTING_POST -> aggregated into glitch_count == 3, 0 suppressed
    STUTTO_ASSERT(engine.on_audio_glitch(14716, 8864, 1, t0, 0));
    STUTTO_ASSERT(engine.current_state() == stuttometer::TriggerState::COLLECTING_POST);
    STUTTO_ASSERT(engine.on_audio_glitch(14716, 8864, 1, t0 + step, 0));
    STUTTO_ASSERT(engine.on_audio_glitch(14716, 8864, 1, t0 + 2 * step, 0));
    STUTTO_ASSERT(engine.suppressed_trigger_count() == 0);

    stuttometer::TriggerInfo trig{};
    uint64_t fq = 0, tq = 0;
    const uint64_t poll_t = stuttometer::get_current_qpc() + stuttometer::ms_to_qpc_delta(400.0, qpc_freq);
    STUTTO_ASSERT(engine.poll_state(poll_t, trig, fq, tq));
    STUTTO_ASSERT(trig.source == stuttometer::TriggerSource::AUDIO_GLITCH);
    STUTTO_ASSERT(trig.glitch_count == 3);
    STUTTO_ASSERT(trig.audio_origin_pid == 14716);
    engine.on_report_completed(poll_t, true);
    STUTTO_ASSERT(engine.current_state() == stuttometer::TriggerState::ARMED);

    // Fresh single glitch after reset -> must report glitch_count == 1 (no leakage)
    const uint64_t t1 = poll_t + step;
    STUTTO_ASSERT(engine.on_audio_glitch(14716, 8864, 1, t1, 0));
    const uint64_t poll_t2 = stuttometer::get_current_qpc() + stuttometer::ms_to_qpc_delta(100.0, qpc_freq);
    STUTTO_ASSERT(engine.poll_state(poll_t2, trig, fq, tq));
    STUTTO_ASSERT(trig.source == stuttometer::TriggerSource::AUDIO_GLITCH);
    STUTTO_ASSERT(trig.glitch_count == 1);
    engine.on_report_completed(poll_t2, true);

    std::cout << "  -> Audio glitch burst aggregation & cross-cycle isolation PASSED.\n";
}

static void test_dxgkrnl_mmioflip_pid0_and_sentinel_filtered() {
    std::cout << "[TEST] DxgKrnl MMIOFlip PID 0 & 0xFFFFFFFF trigger filtering (M-6)...\n";
    stuttometer::FlightRecorder recorder(1024);
    stuttometer::TriggerConfig trig_cfg{};
    trig_cfg.present_threshold_ms = 16.67;
    trig_cfg.cooldown_ms = 0.0;
    trig_cfg.window_post_ms = 0.0;
    trig_cfg.target_pid = 0; // Monitor-all
    trig_cfg.frame_trigger_mode = stuttometer::FrameTriggerMode::STATIC_ONLY;

    const uint64_t qpc_freq = 10000000;
    stuttometer::TriggerEngine engine(trig_cfg, qpc_freq);
    stuttometer::EtwSessionConfig etw_cfg{};
    etw_cfg.enable_dxgkrnl = true;
    stuttometer::EtwSessionManager mgr(recorder, engine, etw_cfg);
    mgr.set_running_for_test(true);

    uint8_t payload[48]{};
    const uint32_t vidpn_id = 0;
    const uint64_t alloc_ptr = 0xFFFFAA0012340000ULL;
    std::memcpy(payload + stuttometer::dxgkrnl_layout::task17::OFFSET_VIDPN_SOURCE_ID, &vidpn_id, sizeof(vidpn_id));
    std::memcpy(payload + stuttometer::dxgkrnl_layout::task17::OFFSET_FLIP_TO_DRIVER_ALLOCATION, &alloc_ptr, sizeof(alloc_ptr));

    auto send_flip = [&](uint32_t pid, uint64_t qpc) {
        EVENT_RECORD ev{};
        ev.UserContext = &mgr;
        ev.EventHeader.ProviderId = stuttometer::DXGKRNL_PROVIDER_GUID;
        ev.EventHeader.EventDescriptor.Task = 17;
        ev.EventHeader.EventDescriptor.Id = 116;
        ev.EventHeader.ProcessId = pid;
        ev.EventHeader.ThreadId = 100;
        ev.EventHeader.TimeStamp.QuadPart = static_cast<LONGLONG>(qpc);
        ev.UserData = payload;
        ev.UserDataLength = sizeof(payload);
        stuttometer::EtwSessionManager::on_event_record(&ev);
    };

    const uint64_t t0 = 10000000ULL;
    const uint64_t gap_50ms = 500000ULL; // 50 ms at 10 MHz

    send_flip(0U, t0);
    send_flip(0U, t0 + gap_50ms);
    send_flip(0xFFFFFFFFU, t0 + 2 * gap_50ms);
    send_flip(0xFFFFFFFFU, t0 + 3 * gap_50ms);

    mgr.set_running_for_test(false);

    uint64_t drops = 0;
    auto snap = recorder.snapshot(t0, t0 + 4 * gap_50ms, &drops);
    STUTTO_ASSERT(snap.size() == 4); // Emitted for NDJSON/flight-recorder fidelity
    STUTTO_ASSERT(engine.current_state() == stuttometer::TriggerState::ARMED);
    STUTTO_ASSERT(engine.suppressed_trigger_count() == 0);
    std::cout << "  -> DxgKrnl MMIOFlip PID 0 & 0xFFFFFFFF trigger filtering PASSED.\n";
}

static void test_monitor_all_cross_pid_gpu_upgrade_isolation() {
    std::cout << "[TEST] Monitor-All cross-PID MMIOFlip non-hijacking (H-2)...\n";
    stuttometer::TriggerConfig cfg{};
    cfg.target_pid = 0; // Monitor-All
    cfg.present_threshold_ms = 16.67;
    cfg.vblank_interval_ms = 16.67;
    cfg.window_post_ms = 30.0;
    cfg.cooldown_ms = 0.0;
    cfg.frame_trigger_mode = stuttometer::FrameTriggerMode::STATIC_ONLY;
    cfg.min_report_severity = stuttometer::ReportSeverity::ALL;

    const uint64_t qpc_freq = 10000000ULL;
    stuttometer::TriggerEngine engine(cfg, qpc_freq);
    const uint64_t t0 = stuttometer::get_current_qpc();

    // PID 1111 triggers DXGI_PRESENT_STUTTER (30 ms)
    STUTTO_ASSERT(engine.on_dxgi_present(1111, 10, 30.0, t0, 1001, 0));
    STUTTO_ASSERT(engine.current_state() == stuttometer::TriggerState::COLLECTING_POST);

    // Unrelated PID 2222 reports a massive 120 ms MMIOFlip stall during COLLECTING_POST -> must NOT hijack PID 1111
    STUTTO_ASSERT(!engine.on_kernel_frame_stall(2222, 20, 120.0, t0 + 10000ULL, 2002, 1));

    stuttometer::TriggerInfo trig{};
    uint64_t fq = 0, tq = 0;
    const uint64_t poll_t = stuttometer::get_current_qpc() + stuttometer::ms_to_qpc_delta(400.0, qpc_freq);
    STUTTO_ASSERT(engine.poll_state(poll_t, trig, fq, tq));
    STUTTO_ASSERT(trig.target_pid == 1111);
    STUTTO_ASSERT(trig.source == stuttometer::TriggerSource::DXGI_PRESENT_STUTTER);
    STUTTO_ASSERT(std::abs(trig.duration_ms - 30.0) < 0.1);
    engine.on_report_completed(poll_t, true);
    std::cout << "  -> Monitor-All cross-PID MMIOFlip non-hijacking PASSED.\n";
}

static void test_vulkan_judder_bypasses_vblank_floor() {
    std::cout << "[TEST] Vulkan/OpenGL judder vblank-floor bypass (M-4)...\n";
    stuttometer::TriggerConfig cfg{};
    cfg.target_pid = 5555;
    cfg.present_threshold_ms = 16.67;
    cfg.vblank_interval_ms = 16.67;
    cfg.kernel_frame_stall_min_missed_vblanks = 10; // ~166.7 ms floor (> ~40 ms episode duration)
    cfg.enable_judder_detection = true;
    cfg.judder_min_alternations = 3;
    cfg.judder_swing_ratio = 0.35;
    cfg.frame_trigger_mode = stuttometer::FrameTriggerMode::DYNAMIC_ONLY;
    cfg.min_report_severity = stuttometer::ReportSeverity::ALL;
    cfg.window_post_ms = 0.0;
    cfg.cooldown_ms = 0.0;

    const uint64_t qpc_freq = 10000000ULL;
    stuttometer::TriggerEngine engine(cfg, qpc_freq);
    uint64_t qpc = stuttometer::get_current_qpc();

    // Seed baseline at 8.0 ms
    for (int i = 0; i < 12; ++i) {
        qpc += stuttometer::ms_to_qpc_delta(8.0, qpc_freq);
        (void)engine.on_kernel_frame_stall(5555, 1, 8.0, qpc, 7777, 0);
    }

    // Drive alternating cadence judder (5.0 ms / 11.0 ms -> ~40 ms episode) then close via 500 ms clean gap
    bool triggered = false;
    const double alt_seq[] = { 5.0, 11.0, 5.0, 11.0, 5.0, 11.0 };
    for (double d : alt_seq) {
        qpc += stuttometer::ms_to_qpc_delta(d, qpc_freq);
        if (engine.on_kernel_frame_stall(5555, 1, d, qpc, 7777, 0)) {
            triggered = true;
            break;
        }
    }
    for (int i = 0; i < 70 && !triggered; ++i) {
        qpc += stuttometer::ms_to_qpc_delta(8.0, qpc_freq);
        if (engine.on_kernel_frame_stall(5555, 1, 8.0, qpc, 7777, 0)) {
            triggered = true;
        }
    }
    STUTTO_ASSERT(triggered);
    STUTTO_ASSERT(engine.filtered_reports() == 0); // Must NOT be dropped by VBLANK_FLOOR

    stuttometer::TriggerInfo trig{};
    uint64_t fq = 0, tq = 0;
    STUTTO_ASSERT(engine.poll_state(stuttometer::get_current_qpc() + 100000, trig, fq, tq));
    STUTTO_ASSERT(trig.source == stuttometer::TriggerSource::FRAME_PACING_JUDDER);
    STUTTO_ASSERT(trig.reason == stuttometer::TriggerReason::CADENCE_JUDDER);
    std::cout << "  -> Vulkan/OpenGL judder vblank-floor bypass PASSED.\n";
}

static void test_dxgi_epoch_isolation_and_fg_latch() {
    std::cout << "[TEST] Audit Findings 5 & 6a: DXGI epoch isolation & TriggerEngine fg latch...\n";
    constexpr uint64_t QPC_FREQ = 10000000ULL;
    stuttometer::TriggerConfig cfg{};
    cfg.target_pid = 0; // Start in Monitor-All
    cfg.enable_kernel_frame_stall = true;
    cfg.enable_relative_spike = true;
    cfg.frame_trigger_mode = stuttometer::FrameTriggerMode::STATIC_ONLY;
    cfg.present_threshold_ms = 20.0;
    cfg.vblank_interval_ms = 16.666;
    cfg.kernel_frame_stall_min_missed_vblanks = 1;
    cfg.cooldown_ms = 0.0;

    stuttometer::TriggerEngine engine(cfg, QPC_FREQ);
    stuttometer::SessionBenchmark bench(QPC_FREQ);
    engine.set_benchmark_sink(&bench);

    const uint64_t t0 = stuttometer::get_current_qpc();
    // 1. DXGI present from pid_A while in Monitor-All
    (void)engine.on_dxgi_present(1111, 10, 16.0, t0, 1001, 0);

    // 2. Retarget to Vulkan pid_B (never emits DXGI presents)
    engine.update_target_pid(2222, false);
    bench.retarget(2222);

    // Kernel frame stall > 1s after attach MUST still ingest into SessionBenchmark (not suppressed by pid_A)
    const uint64_t t_after = stuttometer::get_current_qpc() + QPC_FREQ * 2ULL;
    (void)engine.on_kernel_frame_stall(2222, 20, 40.0, t_after, 2002, 0);
    STUTTO_ASSERT(bench.get_summary(false).total_frames == 1);

    // 3. Same-PID detach + reattach invalidates stale DXGI observation via target_change_epoch_
    engine.update_target_pid_and_name(3333, "game.exe", false);
    bench.retarget(3333);
    (void)engine.on_dxgi_present(3333, 30, 16.0, t_after, 3003, 0);
    STUTTO_ASSERT(engine.try_detach_pid(3333));
    STUTTO_ASSERT(engine.try_attach_pid(3333));
    bench.retarget(3333);
    // Use timestamp > 1s after attach; stale DXGI observation from prior epoch must NOT suppress ingestion
    const uint64_t t_reattach = stuttometer::get_current_qpc() + QPC_FREQ * 2ULL;
    (void)engine.on_kernel_frame_stall(3333, 30, 40.0, t_reattach, 3003, 0);
    STUTTO_ASSERT(bench.get_summary(false).total_frames == 1);

    // 4. Stale set_target_foreground(true, true, old_pid) after retarget must not latch ever_focused on new_pid
    {
        stuttometer::TriggerEngine engine_fg(cfg, QPC_FREQ);
        engine_fg.update_target_pid(3333, false);
        engine_fg.set_target_foreground(true, true, 3333);
        engine_fg.update_target_pid(4444, false);
        engine_fg.set_target_foreground(true, true, 3333); // stale PID -> ignored
        engine_fg.set_target_foreground(false, false, 4444); // never focused -> must NOT suppress triggers
        const uint64_t t_fg = stuttometer::get_current_qpc() + QPC_FREQ * 3ULL;
        STUTTO_ASSERT(engine_fg.on_dxgi_present(4444, 40, 50.0, t_fg, 4004, 0));
    }

    std::cout << "  -> DXGI epoch isolation & TriggerEngine fg latch PASSED.\n";
}

int main() {
    std::cout << "=== Stuttometer Kernel Present & GPU Tracking Tests ===\n";
    try {
        test_make_flip_key_distribution();
        test_kernel_frame_stall_trigger_and_upgrade();
        test_last_flip_table_lifecycle();
        test_gpu_pipeline_stall_correlation_and_json();
        test_gpu_pre_window_scaling();
        test_dwm_glitch_trigger_attribution();
        test_trigger_engine_single_emission_guarantee();
        test_static_trigger_on_pacing_table_exhaustion();
        test_dxgkrnl_task17_flip_parsing_and_dwm_filtering();
        test_display_refresh_query();
        test_dwm_pipeline_high_refresh();
        test_dxgi_mpo_standard_interleaving_dedup();
        test_dxgi_interleaved_start_stop_pairing();
        test_dxgi_mpo_only_path();
        test_dxgi_standard_only_path_unchanged();
        test_dxgi_duplicate_not_in_frame_timeline();
        test_session_benchmark_isolated_from_duplicates();
        test_hybrid_static_floor_adaptive_high_refresh();
        test_missed_vblank_floors();
        test_adaptive_probe_window_coupling();
        test_dxgi_duplicate_mpo_stop_preserves_canonical_boundary_high_fps();
        test_kernel_frame_stall_benchmark_suppression_and_non_finite();
        test_kernel_gpu_upgrade_in_hybrid_and_dynamic_modes_unwarmed_flip_key();
        test_staged_gpu_payload_isolation_across_cycles_and_non_dxgi_sources();
        test_dwm_glitch_symmetric_suppression_before_vblank_floor();
        test_monitor_all_per_pid_dxgi_isolation_and_eviction();
        test_dwm_glitch_non_finite_duration_rejected();
        test_dxgkrnl_task68_profiler_suppressed();
        test_long_stall_expands_pre_window();
        test_collecting_post_gpu_upgrade_bounded();
        test_judder_gap_closed_skips_redundant_post_wait();
        test_dwm_zero_missed_vblanks_not_filtered();
        test_on_report_completed_skip_cooldown();
        test_audio_glitch_burst_aggregation();
        test_dxgkrnl_mmioflip_pid0_and_sentinel_filtered();
        test_monitor_all_cross_pid_gpu_upgrade_isolation();
        test_vulkan_judder_bypasses_vblank_floor();
        test_dxgi_epoch_isolation_and_fg_latch();
        std::cout << ">>> All Kernel Present & GPU Tracking tests PASSED! <<<\n\n";
        return 0;
    } catch (const std::exception& e) {
        std::cerr << "\n[TEST FAILED] Exception: " << e.what() << "\n";
        return 1;
    }
}
