#include "test_common.hpp"
#include "stuttometer/session_benchmark.hpp"
#include "stuttometer/trigger_engine.hpp"
#include "stuttometer/privilege_utils.hpp"
#include <iostream>
#include <chrono>
#include <thread>
#include <vector>
#include <cmath>
#include <algorithm>
#include <random>
#include <nlohmann/json.hpp>

static void test_glass_smooth() {
    std::cout << "[TEST 1] Glass Smooth Test...\n";
    const uint64_t qpc_freq = stuttometer::get_qpc_frequency();
    const uint64_t base_qpc = stuttometer::get_current_qpc();
    stuttometer::SessionBenchmark benchmark(qpc_freq);
    benchmark.retarget(1234);

    const double frame_ms = 1000.0 / 60.0;
    const uint64_t frame_delta_qpc = stuttometer::ms_to_qpc_delta(frame_ms, qpc_freq);

    for (uint64_t i = 0; i < 60000; ++i) {
        benchmark.ingest_frame(1234, frame_ms, base_qpc + i * frame_delta_qpc);
    }

    auto summary = benchmark.get_summary();
    STUTTO_ASSERT(summary.total_frames == 60000);
    STUTTO_ASSERT(std::abs(summary.frametimes.avg_fps - 60.0) < 0.01);
    STUTTO_ASSERT(std::abs(summary.frametimes.low_1pct_fps - 60.0) < 0.01);
    STUTTO_ASSERT(std::abs(summary.frametimes.low_01pct_fps - 60.0) < 0.01);
    STUTTO_ASSERT(summary.stutters_detected == 0);
    std::cout << "[TEST 1] PASSED\n";
}

static void test_micro_stutter_percentiles() {
    std::cout << "[TEST 2] Micro-Stutter Percentile Validation...\n";
    const uint64_t qpc_freq = stuttometer::get_qpc_frequency();
    uint64_t cur_qpc = stuttometer::get_current_qpc();
    stuttometer::SessionBenchmark benchmark(qpc_freq);
    benchmark.retarget(1234);

    // 10,000 frames @ 16.6667ms
    for (int i = 0; i < 10000; ++i) {
        benchmark.ingest_frame(1234, 16.6667, cur_qpc);
        cur_qpc += stuttometer::ms_to_qpc_delta(16.6667, qpc_freq);
    }
    // 100 frames @ 50.0ms
    for (int i = 0; i < 100; ++i) {
        benchmark.ingest_frame(1234, 50.0, cur_qpc);
        cur_qpc += stuttometer::ms_to_qpc_delta(50.0, qpc_freq);
    }
    // 10 frames @ 100.0ms
    for (int i = 0; i < 10; ++i) {
        benchmark.ingest_frame(1234, 100.0, cur_qpc);
        cur_qpc += stuttometer::ms_to_qpc_delta(100.0, qpc_freq);
    }

    auto summary = benchmark.get_summary();
    STUTTO_ASSERT(summary.total_frames == 10110);
    // index_01pct = 9 -> low_01pct_fps = 1000 / 100.0 = 10.0
    STUTTO_ASSERT(std::abs(summary.frametimes.low_01pct_fps - 10.0) < 0.01);
    // index_1pct = 100 -> low_1pct_fps = 1000 / 50.0 = 20.0
    STUTTO_ASSERT(std::abs(summary.frametimes.low_1pct_fps - 20.0) < 0.01);
    std::cout << "[TEST 2] PASSED\n";
}

static void test_small_sample_guard() {
    std::cout << "[TEST 3] Small Sample Guard Test...\n";
    const uint64_t qpc_freq = stuttometer::get_qpc_frequency();
    uint64_t cur_qpc = stuttometer::get_current_qpc();
    stuttometer::SessionBenchmark benchmark(qpc_freq);
    benchmark.retarget(1234);

    for (int i = 0; i < 90; ++i) {
        benchmark.ingest_frame(1234, 16.67, cur_qpc);
        cur_qpc += stuttometer::ms_to_qpc_delta(16.67, qpc_freq);
    }
    auto summary90 = benchmark.get_summary();
    STUTTO_ASSERT(summary90.total_frames == 90);
    STUTTO_ASSERT(summary90.frametimes.low_1pct_fps == 0.0);
    STUTTO_ASSERT(summary90.frametimes.low_01pct_fps == 0.0);

    for (int i = 0; i < 410; ++i) { // 90 + 410 = 500
        benchmark.ingest_frame(1234, 16.67, cur_qpc);
        cur_qpc += stuttometer::ms_to_qpc_delta(16.67, qpc_freq);
    }
    auto summary500 = benchmark.get_summary();
    STUTTO_ASSERT(summary500.total_frames == 500);
    STUTTO_ASSERT(summary500.frametimes.low_1pct_fps > 0.0);
    STUTTO_ASSERT(summary500.frametimes.low_01pct_fps == 0.0);
    std::cout << "[TEST 3] PASSED\n";
}

static void test_pause_alt_tab_ceiling() {
    std::cout << "[TEST 4] Pause / Alt-Tab Ceiling Test...\n";
    const uint64_t qpc_freq = stuttometer::get_qpc_frequency();
    uint64_t cur_qpc = stuttometer::get_current_qpc();
    stuttometer::SessionBenchmark benchmark(qpc_freq);
    benchmark.retarget(1234);

    for (int i = 0; i < 100; ++i) {
        benchmark.ingest_frame(1234, 16.67, cur_qpc);
        cur_qpc += stuttometer::ms_to_qpc_delta(16.67, qpc_freq);
    }

    // 15-second gap frame
    cur_qpc += stuttometer::ms_to_qpc_delta(15000.0, qpc_freq);
    benchmark.ingest_frame(1234, 15000.0, cur_qpc);

    for (int i = 0; i < 100; ++i) {
        benchmark.ingest_frame(1234, 16.67, cur_qpc);
        cur_qpc += stuttometer::ms_to_qpc_delta(16.67, qpc_freq);
    }

    auto summary = benchmark.get_summary();
    STUTTO_ASSERT(summary.dropped_pause_frames == 1);
    STUTTO_ASSERT(summary.total_frames == 200);
    STUTTO_ASSERT(summary.frametimes.max_frametime_ms < 100.0);
    std::cout << "[TEST 4] PASSED\n";
}

static void test_non_positive_duration_guard() {
    std::cout << "[TEST 5] Non-Positive Duration Guard Test...\n";
    const uint64_t qpc_freq = stuttometer::get_qpc_frequency();
    uint64_t cur_qpc = stuttometer::get_current_qpc();
    stuttometer::SessionBenchmark benchmark(qpc_freq);
    benchmark.retarget(1234);

    benchmark.ingest_frame(1234, 0.0, cur_qpc);
    benchmark.ingest_frame(1234, -5.0, cur_qpc + 1000);

    auto summary = benchmark.get_summary();
    STUTTO_ASSERT(summary.total_frames == 0);
    std::cout << "[TEST 5] PASSED\n";
}

static void test_attribution_aggregation() {
    std::cout << "[TEST 6] Attribution Aggregation & Top Driver Test...\n";
    const uint64_t qpc_freq = stuttometer::get_qpc_frequency();
    stuttometer::SessionBenchmark benchmark(qpc_freq);
    benchmark.retarget(1234);

    auto make_rep = [](const std::string& hyp, const std::string& drv, double dur, double base) {
        stuttometer::DiagnosticReport r;
        r.trigger.target_pid = 1234;
        r.trigger.duration_ms = dur;
        r.trigger.baseline_avg_ms = base;
        stuttometer::Diagnosis d;
        d.hypothesis = hyp;
        d.confidence = 0.9;
        if (!drv.empty()) {
            stuttometer::EvidenceItem ev;
            ev.driver_module = drv;
            d.evidence.push_back(ev);
        }
        r.diagnoses.push_back(d);
        return r;
    };

    // 2x dpc_isr_spike, nvlddmkm.sys (50.0ms each)
    benchmark.ingest_report(make_rep("dpc_isr_spike", "nvlddmkm.sys", 50.0, 16.67));
    benchmark.ingest_report(make_rep("dpc_isr_spike", "nvlddmkm.sys", 50.0, 16.67));
    // 1x dpc_isr_spike, ndis.sys (25.0ms)
    benchmark.ingest_report(make_rep("dpc_isr_spike", "ndis.sys", 25.0, 16.67));
    // 1x d3d12_shader_pso_compilation_stall, d3d12.dll (100.0ms)
    benchmark.ingest_report(make_rep("d3d12_shader_pso_compilation_stall", "d3d12.dll", 100.0, 16.67));
    // 1x vram_exhaustion_paging_stall, dxgkrnl.sys (25.0ms)
    benchmark.ingest_report(make_rep("vram_exhaustion_paging_stall", "dxgkrnl.sys", 25.0, 16.67));

    auto summary = benchmark.get_summary();
    STUTTO_ASSERT(std::abs(summary.net_stall_ms - 250.0) < 0.01);
    STUTTO_ASSERT(summary.culprits.size() >= 3);

    // Culprits are sorted descending:
    // 1. dpc_isr_spike (125ms = 50.0%)
    // 2. d3d12_shader_pso_compilation_stall (100ms = 40.0%)
    // 3. vram_exhaustion_paging_stall (25ms = 10.0%)
    STUTTO_ASSERT(summary.culprits[0].hypothesis == "dpc_isr_spike");
    STUTTO_ASSERT(std::abs(summary.culprits[0].total_stall_ms - 125.0) < 0.01);
    STUTTO_ASSERT(std::abs(summary.culprits[0].stall_pct - 50.0) < 0.01);
    STUTTO_ASSERT(summary.culprits[0].top_driver == "nvlddmkm.sys");

    STUTTO_ASSERT(summary.culprits[1].hypothesis == "d3d12_shader_pso_compilation_stall");
    STUTTO_ASSERT(std::abs(summary.culprits[1].total_stall_ms - 100.0) < 0.01);
    STUTTO_ASSERT(std::abs(summary.culprits[1].stall_pct - 40.0) < 0.01);

    STUTTO_ASSERT(summary.culprits[2].hypothesis == "vram_exhaustion_paging_stall");
    STUTTO_ASSERT(std::abs(summary.culprits[2].total_stall_ms - 25.0) < 0.01);
    STUTTO_ASSERT(std::abs(summary.culprits[2].stall_pct - 10.0) < 0.01);
    std::cout << "[TEST 6] PASSED\n";
}

static void test_top_5_truncation() {
    std::cout << "[TEST 7] Top-5 Truncation & 'Other' Remainder Test...\n";
    const uint64_t qpc_freq = stuttometer::get_qpc_frequency();
    stuttometer::SessionBenchmark benchmark(qpc_freq);
    benchmark.retarget(1234);

    for (int i = 1; i <= 8; ++i) {
        stuttometer::DiagnosticReport r;
        r.trigger.target_pid = 1234;
        r.trigger.duration_ms = i * 10.0;
        stuttometer::Diagnosis d;
        d.hypothesis = "hyp_" + std::to_string(i);
        d.confidence = 0.8;
        r.diagnoses.push_back(d);
        benchmark.ingest_report(r);
    }

    auto summary = benchmark.get_summary();
    // 8 distinct hypotheses -> top 5 + "Other" = 6 entries
    STUTTO_ASSERT(summary.culprits.size() == 6);
    STUTTO_ASSERT(summary.culprits[0].hypothesis == "hyp_8");
    STUTTO_ASSERT(summary.culprits[1].hypothesis == "hyp_7");
    STUTTO_ASSERT(summary.culprits[2].hypothesis == "hyp_6");
    STUTTO_ASSERT(summary.culprits[3].hypothesis == "hyp_5");
    STUTTO_ASSERT(summary.culprits[4].hypothesis == "hyp_4");
    STUTTO_ASSERT(summary.culprits[5].hypothesis == "Other");
    // Other covers hyp_1 (10ms) + hyp_2 (20ms) + hyp_3 (30ms) = 60ms
    STUTTO_ASSERT(std::abs(summary.culprits[5].total_stall_ms - 60.0) < 0.01);
    std::cout << "[TEST 7] PASSED\n";
}

static void test_target_pid_filtering_and_epoch() {
    std::cout << "[TEST 8] Target PID Filtering & Epoch Exclusion Test...\n";
    const uint64_t qpc_freq = stuttometer::get_qpc_frequency();
    uint64_t cur_qpc = stuttometer::get_current_qpc();
    stuttometer::SessionBenchmark benchmark(qpc_freq);

    benchmark.retarget(100);
    for (int i = 0; i < 50; ++i) {
        benchmark.ingest_frame(100, 16.67, cur_qpc);
        cur_qpc += 1000;
    }

    benchmark.retarget(200);
    // Ingest 10 frames for PID 100 (assert dropped)
    for (int i = 0; i < 10; ++i) {
        benchmark.ingest_frame(100, 16.67, cur_qpc);
        cur_qpc += 1000;
    }
    // Ingest 25 frames for PID 200 (assert recorded)
    for (int i = 0; i < 25; ++i) {
        benchmark.ingest_frame(200, 16.67, cur_qpc);
        cur_qpc += 1000;
    }

    auto summary = benchmark.get_summary();
    STUTTO_ASSERT(summary.total_frames == 25);
    std::cout << "[TEST 8] PASSED\n";
}

static void test_reset_and_clean_restart() {
    std::cout << "[TEST 9] Reset & Clean Restart Test...\n";
    const uint64_t qpc_freq = stuttometer::get_qpc_frequency();
    uint64_t cur_qpc = stuttometer::get_current_qpc();
    stuttometer::SessionBenchmark benchmark(qpc_freq);

    benchmark.retarget(1234);
    for (int i = 0; i < 100; ++i) {
        benchmark.ingest_frame(1234, 16.67, cur_qpc);
        cur_qpc += 1000;
    }

    benchmark.reset();

    for (int i = 0; i < 50; ++i) {
        benchmark.ingest_frame(1234, 16.67, cur_qpc);
        cur_qpc += 1000;
    }

    auto summary = benchmark.get_summary();
    STUTTO_ASSERT(summary.total_frames == 50);
    std::cout << "[TEST 9] PASSED\n";
}

static void test_pii_redaction() {
    std::cout << "[TEST 10] PII Redaction Unit Test...\n";
    const uint64_t qpc_freq = stuttometer::get_qpc_frequency();
    stuttometer::SessionBenchmark benchmark(qpc_freq);
    benchmark.retarget(1234);

    benchmark.ingest_frame(1234, 16.67, stuttometer::get_current_qpc());

    stuttometer::DiagnosticReport r;
    r.target_process = "Game.exe";
    r.trigger.target_pid = 1234;
    r.trigger.duration_ms = 50.0;
    stuttometer::Diagnosis d;
    d.hypothesis = "dpc_isr_spike";
    d.confidence = 0.9;
    stuttometer::EvidenceItem ev;
    ev.driver_module = "nvlddmkm.sys";
    d.evidence.push_back(ev);
    r.diagnoses.push_back(d);
    benchmark.ingest_report(r);

    auto summary = benchmark.get_summary(true);
    STUTTO_ASSERT(summary.target_process == "Process_REDACTED");
    STUTTO_ASSERT(summary.target_pid == 0);
    STUTTO_ASSERT(!summary.culprits.empty());
    STUTTO_ASSERT(summary.culprits[0].top_driver == "driver_REDACTED.sys");
    STUTTO_ASSERT(summary.redacted == true);
    std::cout << "[TEST 10] PASSED\n";
}

static void test_concurrency_stress() {
    std::cout << "[TEST 11] Concurrency Stress & Invariant Test...\n";
    const uint64_t qpc_freq = stuttometer::get_qpc_frequency();
    stuttometer::SessionBenchmark benchmark(qpc_freq);
    benchmark.retarget(1234);

    std::atomic<bool> producers_running{true};
    const int NUM_PRODUCERS = 4;
    const int FRAMES_PER_PRODUCER = 25000;

    std::vector<std::thread> producers;
    producers.reserve(NUM_PRODUCERS);
    for (int p = 0; p < NUM_PRODUCERS; ++p) {
        producers.emplace_back([&benchmark, p, qpc_freq]() {
            uint64_t qpc = stuttometer::get_current_qpc() + p * 1000;
            for (int i = 0; i < FRAMES_PER_PRODUCER; ++i) {
                benchmark.ingest_frame(1234, 16.67, qpc);
                qpc += 100;
            }
        });
    }

    const int NUM_CONSUMERS = 2;
    std::vector<std::thread> consumers;
    consumers.reserve(NUM_CONSUMERS);
    std::atomic<bool> test_failed{false};

    for (int c = 0; c < NUM_CONSUMERS; ++c) {
        consumers.emplace_back([&benchmark, &producers_running, &test_failed]() {
            uint64_t last_valid = 0;
            while (producers_running.load(std::memory_order_relaxed)) {
                auto summary = benchmark.get_summary();
                if (!std::isfinite(summary.frametimes.avg_fps) ||
                    !std::isfinite(summary.frametimes.low_1pct_fps) ||
                    !std::isfinite(summary.frametimes.low_01pct_fps)) {
                    test_failed.store(true);
                }
                // Tolerant monotonicity
                if (summary.total_frames + 4 < last_valid) {
                    test_failed.store(true);
                }
                last_valid = summary.total_frames;

                // Guarded Positivity (Resolves B-10-1)
                if (summary.total_frames >= 1000) {
                    if (summary.frametimes.avg_fps <= 0.0 ||
                        summary.frametimes.low_1pct_fps <= 0.0 ||
                        summary.frametimes.low_01pct_fps <= 0.0) {
                        test_failed.store(true);
                    }
                }
            }
        });
    }

    for (auto& t : producers) {
        t.join();
    }
    producers_running.store(false, std::memory_order_release);
    for (auto& t : consumers) {
        t.join();
    }

    STUTTO_ASSERT(!test_failed.load());

    auto final_summary = benchmark.get_summary();
    STUTTO_ASSERT(final_summary.total_frames == 100000);
    STUTTO_ASSERT(final_summary.frametimes.avg_fps > 0.0);
    STUTTO_ASSERT(final_summary.frametimes.low_1pct_fps > 0.0);
    STUTTO_ASSERT(final_summary.frametimes.low_01pct_fps > 0.0);
    std::cout << "[TEST 11] PASSED\n";
}

static void test_trigger_engine_canonical_routing() {
    std::cout << "[TEST 12] TriggerEngine Canonical Routing Test...\n";
    const uint64_t qpc_freq = stuttometer::get_qpc_frequency();

    stuttometer::TriggerConfig config;
    config.present_threshold_ms = 16.67;
    config.target_pid = 100;
    stuttometer::TriggerEngine trigger_engine(config, qpc_freq);
    stuttometer::SessionBenchmark benchmark(qpc_freq);

    benchmark.retarget(100);
    trigger_engine.set_benchmark_sink(&benchmark);
    trigger_engine.update_target_pid(100, false);

    // Step 1: Call trigger_engine.on_dxgi_present(100, 1, 16.67, get_current_qpc(), 0, 0)
    trigger_engine.on_dxgi_present(100, 1, 16.67, stuttometer::get_current_qpc(), 0, 0);
    STUTTO_ASSERT(benchmark.get_summary().total_frames == 1);

    // Step 2: Call trigger_engine.on_kernel_frame_stall(100, 1, 16.67, get_current_qpc() + 1000, 0, 0)
    // Suppressed because DXGI flag is set for this target
    trigger_engine.on_kernel_frame_stall(100, 1, 16.67, stuttometer::get_current_qpc() + 1000, 0, 0);
    STUTTO_ASSERT(benchmark.get_summary().total_frames == 1);

    // Step 3: Retarget to PID 200
    benchmark.retarget(200);
    trigger_engine.update_target_pid(200, false);
    STUTTO_ASSERT(benchmark.get_summary().total_frames == 0); // clean reset for new target

    // Step 4: Advance timestamp beyond 1.0s guard strictly after Step 3's update_target_pid
    const uint64_t stall_qpc = stuttometer::get_current_qpc() + stuttometer::ms_to_qpc_delta(1100.0, qpc_freq);
    trigger_engine.on_kernel_frame_stall(200, 1, 16.67, stall_qpc, 0, 0);
    // Vulkan fallback path active, ingested!
    STUTTO_ASSERT(benchmark.get_summary().total_frames == 1);
    std::cout << "[TEST 12] PASSED\n";
}

static void test_serialization_and_tag_stats() {
    std::cout << "[TEST 13] Serialization Formatting & Deterministic Tag Stats Test...\n";
    const uint64_t qpc_freq = stuttometer::get_qpc_frequency();
    stuttometer::SessionBenchmark benchmark(qpc_freq);
    benchmark.retarget(1234);

    // Empty summary markdown validation
    auto empty_summary = benchmark.get_summary();
    std::string md_empty = empty_summary.to_markdown();
    STUTTO_ASSERT(md_empty.find("| Max Frametime | N/A |") != std::string::npos);
    STUTTO_ASSERT(md_empty.find("| (None) | - | 0 | 0.0 ms | 0.0% |") != std::string::npos);

    // Redacted markdown validation (PID must be N/A)
    auto redacted_summary = benchmark.get_summary(true);
    std::string md_redacted = redacted_summary.to_markdown();
    STUTTO_ASSERT(md_redacted.find("- **Target Process:** Process_REDACTED (PID: N/A)") != std::string::npos);

    // Deterministic tag_stats descending sort
    stuttometer::DiagnosticReport r1;
    r1.trigger.target_pid = 1234;
    r1.trigger.duration_ms = 10.0;
    r1.attribution = stuttometer::AttributionTag::DWM_COMPOSITION;
    benchmark.ingest_report(r1);

    stuttometer::DiagnosticReport r2;
    r2.trigger.target_pid = 1234;
    r2.trigger.duration_ms = 50.0;
    r2.attribution = stuttometer::AttributionTag::EXTERNAL_CONTENTION;
    benchmark.ingest_report(r2);

    auto summary = benchmark.get_summary();
    STUTTO_ASSERT(summary.tag_stats.size() == 2);
    // Sorted descending by total_stall_ms: EXTERNAL_CONTENTION (50ms) > DWM_COMPOSITION (10ms)
    STUTTO_ASSERT(summary.tag_stats[0].tag == stuttometer::AttributionTag::EXTERNAL_CONTENTION);
    STUTTO_ASSERT(std::abs(summary.tag_stats[0].total_stall_ms - 50.0) < 0.01);
    STUTTO_ASSERT(summary.tag_stats[1].tag == stuttometer::AttributionTag::DWM_COMPOSITION);
    STUTTO_ASSERT(std::abs(summary.tag_stats[1].total_stall_ms - 10.0) < 0.01);

    std::cout << "[TEST 13] PASSED\n";
}

static void test_cadence_state3_warmup_and_redaction() {
    std::cout << "[TEST 14] Cadence State 3 Warmup & Redacted Monitor-All Check (NI-A)...\n";
    const uint64_t qpc_freq = stuttometer::get_qpc_frequency();
    stuttometer::SessionBenchmark benchmark(qpc_freq);

    // Warmup check on un-targeted / empty session
    auto empty_summary = benchmark.get_summary();
    STUTTO_ASSERT(empty_summary.estimated_dynamic_floor_ms == 0.0);
    STUTTO_ASSERT(empty_summary.estimated_binding_floor_ms == 0.0);
    STUTTO_ASSERT(empty_summary.binding_floor_source == stuttometer::BindingFloorSource::NONE);
    STUTTO_ASSERT(empty_summary.rolling_baseline_ms == 0.0);
    STUTTO_ASSERT(empty_summary.rolling_fps == 0.0);
    STUTTO_ASSERT(empty_summary.static_floor_ms > 0.0);

    // Monitor-all session (target_pid == 0)
    benchmark.retarget(0);
    auto mon_summary = benchmark.get_summary(false);
    STUTTO_ASSERT(mon_summary.is_monitor_all);
    STUTTO_ASSERT(mon_summary.target_pid == 0);
    std::string mon_md = mon_summary.to_markdown();
    STUTTO_ASSERT(mon_md.find("Cadence telemetry unavailable in Monitor-All mode") != std::string::npos);

    // Redacted targeted session (target_pid != 0, redacted -> target_pid becomes 0, but is_monitor_all must be false!)
    benchmark.retarget(5678);
    auto red_summary = benchmark.get_summary(true);
    STUTTO_ASSERT(!red_summary.is_monitor_all);
    STUTTO_ASSERT(red_summary.target_pid == 0); // redacted
    std::string red_md = red_summary.to_markdown();
    STUTTO_ASSERT(red_md.find("Cadence telemetry unavailable in Monitor-All mode") == std::string::npos);
    STUTTO_ASSERT(red_md.find("Pending warmup") != std::string::npos);

    std::cout << "[TEST 14] PASSED\n";
}

static void test_cadence_integrated_pipeline() {
    std::cout << "[TEST 15] Integrated Pipeline Pacing Telemetry Test (NB1, NM1)...\n";
    const uint64_t qpc_freq = stuttometer::get_qpc_frequency();
    uint64_t qpc = stuttometer::get_current_qpc();

    stuttometer::SessionBenchmark benchmark(qpc_freq);
    benchmark.retarget(100);

    stuttometer::TriggerConfig trig_config;
    trig_config.target_pid = 100;
    trig_config.pacing_profile = stuttometer::PacingProfile::AUTO_ADAPTIVE;
    trig_config.present_threshold_ms = 16.67;
    trig_config.frame_trigger_mode = stuttometer::FrameTriggerMode::HYBRID;

    stuttometer::TriggerEngine engine(trig_config, qpc_freq);
    engine.set_benchmark_sink(&benchmark);
    benchmark.set_pacing_context(
        trig_config.pacing_profile,
        trig_config.present_threshold_ms,
        trig_config.spike_multiplier,
        trig_config.min_spike_delta_ms
    );

    // 1. Uniform sequence: Feed 16 frames at 7.14 ms (140 FPS)
    const uint64_t stream_key = 0x1000ULL;
    for (int i = 0; i < 16; ++i) {
        qpc += stuttometer::ms_to_qpc_delta(7.14, qpc_freq);
        engine.on_dxgi_present(100, 200, 7.14, qpc, stream_key, 0);
        benchmark.ingest_frame(100, 7.14, qpc);
    }

    auto summary1 = benchmark.get_summary();
    double test_stream_baseline = engine.current_stream_baseline_ms_for_test(stream_key, 100, 200);
    STUTTO_ASSERT(std::abs(summary1.rolling_baseline_ms - test_stream_baseline) < 1e-9);
    STUTTO_ASSERT(summary1.binding_floor_source == stuttometer::BindingFloorSource::DYNAMIC);
    // At 140 FPS (7.14ms): mult ~ 1.54, delta ~ 2.14 -> floor = max(7.14 * 1.54, 7.14 + 2.14) ~ 11.0 ms
    STUTTO_ASSERT(std::abs(summary1.estimated_binding_floor_ms - 11.0) < 0.15);

    // 2. Stutter rejection sequence: Feed 1 frame at 15.0 ms (triggers RELATIVE_SPIKE)
    qpc += stuttometer::ms_to_qpc_delta(15.0, qpc_freq);
    engine.on_dxgi_present(100, 200, 15.0, qpc, stream_key, 0);
    benchmark.ingest_frame(100, 15.0, qpc);

    auto summary2 = benchmark.get_summary();
    // Baseline must remain clean 7.14 ms (not polluted by 15.0 ms stutter frame)
    STUTTO_ASSERT(std::abs(summary2.rolling_baseline_ms - 7.14) < 0.05);

    std::cout << "[TEST 15] PASSED\n";
}

static void test_cadence_standalone_fallback_state2() {
    std::cout << "[TEST 16] Cadence Standalone Fallback State 2 Test...\n";
    const uint64_t qpc_freq = stuttometer::get_qpc_frequency();
    uint64_t qpc = stuttometer::get_current_qpc();

    // Pass 1 empty fixture: 10 frames all at 150.0 ms (>= 100.0 ms) -> falls back to session mean
    {
        stuttometer::SessionBenchmark benchmark(qpc_freq);
        benchmark.retarget(100);
        for (int i = 0; i < 10; ++i) {
            qpc += stuttometer::ms_to_qpc_delta(150.0, qpc_freq);
            benchmark.ingest_frame(100, 150.0, qpc);
        }
        auto summary = benchmark.get_summary();
        STUTTO_ASSERT(std::abs(summary.rolling_baseline_ms - 150.0) < 1e-3);
    }

    // Pass 2 fallback fixture: 8 frames with 6 frames at 10.0 ms and 2 frames at 25.0 ms
    // Pass 1 clean frames: all 8 frames (< 100ms). Median = 10.0 ms.
    // Pass 2 clean filter: <= 1.4 * 10.0 = 14.0 ms. Only 6 frames remain (< 8).
    // Must fall back to Pass 1 median = 10.0 ms.
    {
        stuttometer::SessionBenchmark benchmark(qpc_freq);
        benchmark.retarget(100);
        for (int i = 0; i < 6; ++i) {
            qpc += stuttometer::ms_to_qpc_delta(10.0, qpc_freq);
            benchmark.ingest_frame(100, 10.0, qpc);
        }
        for (int i = 0; i < 2; ++i) {
            qpc += stuttometer::ms_to_qpc_delta(25.0, qpc_freq);
            benchmark.ingest_frame(100, 25.0, qpc);
        }
        auto summary = benchmark.get_summary();
        STUTTO_ASSERT(std::abs(summary.rolling_baseline_ms - 10.0) < 1e-3);
    }

    std::cout << "[TEST 16] PASSED\n";
}

static void test_cadence_custom_context_and_session_stop() {
    std::cout << "[TEST 17] Custom Context & Session-Stop Persistence Test...\n";
    const uint64_t qpc_freq = stuttometer::get_qpc_frequency();
    stuttometer::SessionBenchmark benchmark(qpc_freq);
    benchmark.retarget(100);

    benchmark.set_pacing_context(
        stuttometer::PacingProfile::CUSTOM,
        50.0,
        3.0,
        5.0
    );

    // Push live telemetry
    benchmark.update_pacing_telemetry(10.0, 3.0, 5.0);

    auto summary = benchmark.get_summary();
    STUTTO_ASSERT(summary.pacing_profile == stuttometer::PacingProfile::CUSTOM);
    STUTTO_ASSERT(std::abs(summary.rolling_baseline_ms - 10.0) < 1e-3);
    STUTTO_ASSERT(std::abs(summary.estimated_dynamic_floor_ms - 30.0) < 1e-3); // max(10 * 3, 10 + 5) = 30.0

    // Emulate session stop: benchmark is NOT reset or retargeted, telemetry persists
    auto summary_after_stop = benchmark.get_summary();
    STUTTO_ASSERT(std::abs(summary_after_stop.rolling_baseline_ms - 10.0) < 1e-3);
    STUTTO_ASSERT(summary_after_stop.binding_floor_source == stuttometer::BindingFloorSource::DYNAMIC);

    std::cout << "[TEST 17] PASSED\n";
}

static void test_audio_glitch_separation() {
    std::cout << "[TEST 18] Audio Glitch Isolation & Separate Counting Test...\n";
    const uint64_t qpc_freq = stuttometer::get_qpc_frequency();
    uint64_t cur_qpc = stuttometer::get_current_qpc();
    stuttometer::SessionBenchmark benchmark(qpc_freq);
    benchmark.retarget(1234);

    // Ingest 100 normal frames
    for (int i = 0; i < 100; ++i) {
        benchmark.ingest_frame(1234, 16.67, cur_qpc);
        cur_qpc += stuttometer::ms_to_qpc_delta(16.67, qpc_freq);
    }

    // Ingest 1 frame stutter
    stuttometer::DiagnosticReport frame_stutter_rep;
    frame_stutter_rep.target_process = "GameTest.exe";
    frame_stutter_rep.trigger.target_pid = 1234;
    frame_stutter_rep.trigger.source = stuttometer::TriggerSource::DXGI_PRESENT_STUTTER;
    frame_stutter_rep.trigger.duration_ms = 45.0;
    frame_stutter_rep.attribution = stuttometer::AttributionTag::GAME_ENGINE;
    stuttometer::Diagnosis d1;
    d1.hypothesis = "gpu_pipeline_stall";
    d1.confidence = 0.95;
    frame_stutter_rep.diagnoses.push_back(d1);
    benchmark.ingest_report(frame_stutter_rep);

    // Ingest 1 audio glitch
    stuttometer::DiagnosticReport audio_glitch_rep;
    audio_glitch_rep.target_process = "GameTest.exe";
    audio_glitch_rep.trigger.target_pid = 1234;
    audio_glitch_rep.trigger.source = stuttometer::TriggerSource::AUDIO_GLITCH;
    audio_glitch_rep.trigger.duration_ms = 0.0;
    audio_glitch_rep.attribution = stuttometer::AttributionTag::EXTERNAL_CONTENTION;
    stuttometer::Diagnosis d2;
    d2.hypothesis = "audio_buffer_underrun";
    d2.confidence = 0.90;
    audio_glitch_rep.diagnoses.push_back(d2);
    benchmark.ingest_report(audio_glitch_rep);

    auto summary = benchmark.get_summary();
    STUTTO_ASSERT(summary.total_frames == 100);
    STUTTO_ASSERT(summary.stutters_detected == 1);
    STUTTO_ASSERT(summary.audio_glitches_detected == 1);
    STUTTO_ASSERT(std::abs(summary.net_stall_ms - 45.0) < 0.01);
    STUTTO_ASSERT(summary.culprits.size() == 1);
    STUTTO_ASSERT(summary.culprits[0].hypothesis == "gpu_pipeline_stall");

    // Tag stats must only contain GAME_ENGINE, not EXTERNAL_CONTENTION from audio glitch
    STUTTO_ASSERT(summary.tag_stats.size() == 1);
    STUTTO_ASSERT(summary.tag_stats[0].tag == stuttometer::AttributionTag::GAME_ENGINE);

    // Verify JSON serialization
    std::string json_str = summary.to_json();
    auto root = nlohmann::json::parse(json_str);
    STUTTO_ASSERT(root["schema_version"] == "1.5");
    STUTTO_ASSERT(root.contains("audio_glitches_detected"));
    STUTTO_ASSERT(root["audio_glitches_detected"] == 1);
    STUTTO_ASSERT(root["stutters_detected"] == 1);
    STUTTO_ASSERT(root.contains("minor_stutters"));
    STUTTO_ASSERT(root["minor_stutters"] == 0);
    STUTTO_ASSERT(root.contains("minor_stall_ms"));
    STUTTO_ASSERT(root.contains("total_triggers"));
    STUTTO_ASSERT(root["total_triggers"] == 1);

    // Verify Markdown serialization
    std::string md_str = summary.to_markdown();
    STUTTO_ASSERT(md_str.find("- **Audio Glitches:** 1") != std::string::npos);
    STUTTO_ASSERT(md_str.find("- **Stutters Detected (single-frame + judder):** 1") != std::string::npos);

    std::cout << "[TEST 18] PASSED\n";
}

static void test_pause_ceiling_2s_boundary() {
    std::cout << "[TEST 19] Pause Ceiling 2.0s Boundary Test (2500ms dropped vs 1900ms accepted)...\n";
    const uint64_t qpc_freq = stuttometer::get_qpc_frequency();
    uint64_t cur_qpc = stuttometer::get_current_qpc();
    stuttometer::SessionBenchmark benchmark(qpc_freq);
    benchmark.retarget(1234);

    // Baseline frames
    for (int i = 0; i < 10; ++i) {
        benchmark.ingest_frame(1234, 16.67, cur_qpc);
        cur_qpc += stuttometer::ms_to_qpc_delta(16.67, qpc_freq);
    }

    // 2500.0 ms frame -> dropped by pause ceiling
    cur_qpc += stuttometer::ms_to_qpc_delta(2500.0, qpc_freq);
    benchmark.ingest_frame(1234, 2500.0, cur_qpc);

    auto summary_mid = benchmark.get_summary();
    STUTTO_ASSERT(summary_mid.dropped_pause_frames == 1);
    STUTTO_ASSERT(summary_mid.total_frames == 10);

    // 1900.0 ms frame -> accepted into ring buffer (below 2000.0ms ceiling, pins gray zone)
    cur_qpc += stuttometer::ms_to_qpc_delta(1900.0, qpc_freq);
    benchmark.ingest_frame(1234, 1900.0, cur_qpc);

    auto summary_final = benchmark.get_summary();
    STUTTO_ASSERT(summary_final.dropped_pause_frames == 1);
    STUTTO_ASSERT(summary_final.total_frames == 11);
    STUTTO_ASSERT(std::abs(summary_final.frametimes.max_frametime_ms - 1900.0) < 0.1);

    std::cout << "[TEST 19] PASSED\n";
}

static void test_standalone_fallback_denominator_invariant() {
    std::cout << "[TEST 20] Standalone Fallback Denominator Invariant Test...\n";
    const uint64_t qpc_freq = stuttometer::get_qpc_frequency();
    uint64_t qpc = stuttometer::get_current_qpc();
    stuttometer::SessionBenchmark benchmark(qpc_freq);
    benchmark.retarget(100);

    // 13 frames at 150.0 ms (>= 100.0 ms, excluded by Pass 1 filter)
    for (int i = 0; i < 13; ++i) {
        qpc += stuttometer::ms_to_qpc_delta(150.0, qpc_freq);
        benchmark.ingest_frame(100, 150.0, qpc);
    }
    // 7 frames at 10.0 ms (< 100.0 ms, accepted by Pass 1 filter, n1 = 7 < 8)
    for (int i = 0; i < 7; ++i) {
        qpc += stuttometer::ms_to_qpc_delta(10.0, qpc_freq);
        benchmark.ingest_frame(100, 10.0, qpc);
    }

    auto summary = benchmark.get_summary();
    STUTTO_ASSERT(summary.total_frames == 20);
    // sum_dur_ms = 13 * 150.0 + 7 * 10.0 = 2020.0 ms
    // Expected: 2020.0 / 20 = 101.0 ms (NOT 2020.0 / 7 = 288.57 ms)
    STUTTO_ASSERT(std::abs(summary.rolling_baseline_ms - 101.0) < 1e-3);
    std::cout << "[TEST 20] PASSED\n";
}

static void test_top_5_boundary_six_hypotheses() {
    std::cout << "[TEST 21] Top-5 Boundary (6 Hypotheses) Test...\n";
    const uint64_t qpc_freq = stuttometer::get_qpc_frequency();
    stuttometer::SessionBenchmark benchmark(qpc_freq);
    benchmark.retarget(1234);

    const double stalls[6] = { 100.0, 80.0, 60.0, 40.0, 20.0, 10.0 };
    for (int i = 0; i < 6; ++i) {
        stuttometer::DiagnosticReport r;
        r.trigger.target_pid = 1234;
        r.trigger.duration_ms = stalls[i];
        stuttometer::Diagnosis d;
        d.hypothesis = "hyp_" + std::to_string(i + 1);
        d.confidence = 0.80;
        r.diagnoses.push_back(d);
        benchmark.ingest_report(r);
    }

    auto summary = benchmark.get_summary();
    STUTTO_ASSERT(summary.culprits.size() == 6);
    for (size_t i = 0; i < 5; ++i) {
        STUTTO_ASSERT(summary.culprits[i].hypothesis == "hyp_" + std::to_string(i + 1));
        STUTTO_ASSERT(std::abs(summary.culprits[i].total_stall_ms - stalls[i]) < 1e-3);
    }
    STUTTO_ASSERT(summary.culprits[5].hypothesis == "Other");
    STUTTO_ASSERT(summary.culprits[5].count == 1);
    STUTTO_ASSERT(std::abs(summary.culprits[5].total_stall_ms - 10.0) < 1e-3);
    STUTTO_ASSERT(std::abs(summary.culprits[5].avg_confidence_pct - 80.0) < 1e-3);
    STUTTO_ASSERT(summary.culprits[5].top_driver_module.empty());
    std::cout << "[TEST 21] PASSED\n";
}

static void test_schema_1_4_dual_counters_and_filtering() {
    std::cout << "[TEST 22] Schema 1.4 Dual Counters & Filtering Test...\n";
    const uint64_t qpc_freq = stuttometer::get_qpc_frequency();
    stuttometer::SessionBenchmark benchmark(qpc_freq);
    benchmark.retarget(1234);

    // Initial state: 0 stutters, 0 minor, 0 total triggers
    auto init_summary = benchmark.get_summary();
    STUTTO_ASSERT(init_summary.stutters_detected == 0);
    STUTTO_ASSERT(init_summary.minor_stutters == 0);
    STUTTO_ASSERT(init_summary.minor_stall_ms == 0.0);
    STUTTO_ASSERT(init_summary.total_triggers == 0);

    // 1. Ingest a WARNING report (duration 35.0ms, present threshold 16.67ms -> 35.0 >= 1.5 * 16.67 = 25.0ms)
    stuttometer::DiagnosticReport rep_warn;
    rep_warn.target_process = "Game.exe";
    rep_warn.present_threshold_ms = 16.67;
    rep_warn.trigger.target_pid = 1234;
    rep_warn.trigger.source = stuttometer::TriggerSource::DXGI_PRESENT_STUTTER;
    rep_warn.trigger.reason = stuttometer::TriggerReason::STATIC_THRESHOLD;
    rep_warn.trigger.duration_ms = 35.0;
    rep_warn.attribution = stuttometer::AttributionTag::GAME_ENGINE;
    stuttometer::Diagnosis d_warn;
    d_warn.hypothesis = "render_thread_block";
    d_warn.confidence = 0.95;
    rep_warn.diagnoses.push_back(d_warn);
    benchmark.ingest_report(rep_warn);

    auto s1 = benchmark.get_summary();
    STUTTO_ASSERT(s1.stutters_detected == 1);
    STUTTO_ASSERT(s1.minor_stutters == 0);
    STUTTO_ASSERT(s1.total_triggers == 1);
    STUTTO_ASSERT(std::abs(s1.net_stall_ms - 35.0) < 0.01);
    STUTTO_ASSERT(s1.minor_stall_ms == 0.0);

    // 2. Ingest a NORMAL report (duration 18.0ms < 25.0ms -> MetricSeverity::NORMAL)
    stuttometer::DiagnosticReport rep_norm;
    rep_norm.target_process = "Game.exe";
    rep_norm.present_threshold_ms = 16.67;
    rep_norm.trigger.target_pid = 1234;
    rep_norm.trigger.source = stuttometer::TriggerSource::DXGI_PRESENT_STUTTER;
    rep_norm.trigger.reason = stuttometer::TriggerReason::RELATIVE_SPIKE;
    rep_norm.trigger.duration_ms = 18.0;
    rep_norm.attribution = stuttometer::AttributionTag::GAME_ENGINE;
    benchmark.ingest_report(rep_norm);

    auto s2 = benchmark.get_summary();
    STUTTO_ASSERT(s2.stutters_detected == 1);
    STUTTO_ASSERT(s2.minor_stutters == 1);
    STUTTO_ASSERT(s2.total_triggers == 2);
    STUTTO_ASSERT(std::abs(s2.net_stall_ms - 35.0) < 0.01);
    STUTTO_ASSERT(std::abs(s2.minor_stall_ms - 18.0) < 0.01);

    // 3. Ingest raw filtered event via ingest_filtered_event (12.5ms)
    benchmark.ingest_filtered_event(12.5);

    auto s3 = benchmark.get_summary();
    STUTTO_ASSERT(s3.stutters_detected == 1);
    STUTTO_ASSERT(s3.minor_stutters == 2);
    STUTTO_ASSERT(s3.total_triggers == 3);
    STUTTO_ASSERT(std::abs(s3.minor_stall_ms - 30.5) < 0.01);

    // 4. Test PID-filtered overload: different PID (9999) is dropped, matching PID (1234) is accepted
    benchmark.ingest_filtered_event(9999, 10.0);
    auto s4_drop = benchmark.get_summary();
    STUTTO_ASSERT(s4_drop.minor_stutters == 2);
    STUTTO_ASSERT(std::abs(s4_drop.minor_stall_ms - 30.5) < 0.01);

    benchmark.ingest_filtered_event(1234, 10.0);
    auto s4 = benchmark.get_summary();
    STUTTO_ASSERT(s4.stutters_detected == 1);
    STUTTO_ASSERT(s4.minor_stutters == 3);
    STUTTO_ASSERT(s4.total_triggers == 4);
    STUTTO_ASSERT(std::abs(s4.minor_stall_ms - 40.5) < 0.01);

    // 5. JSON serialization validation
    std::string json_str = s4.to_json();
    auto root = nlohmann::json::parse(json_str);
    STUTTO_ASSERT(root["schema_version"] == "1.5");
    STUTTO_ASSERT(root["stutters_detected"] == 1);
    STUTTO_ASSERT(root["minor_stutters"] == 3);
    STUTTO_ASSERT(std::abs(root["minor_stall_ms"].get<double>() - 40.5) < 0.01);
    STUTTO_ASSERT(root["total_triggers"] == 4);

    // 6. Markdown serialization validation
    std::string md_str = s4.to_markdown();
    STUTTO_ASSERT(md_str.find("- **Stutters Detected (single-frame + judder):** 1") != std::string::npos);
    STUTTO_ASSERT(md_str.find("- **Minor Stutters (Filtered):** 3 (40.5 ms)") != std::string::npos);
    STUTTO_ASSERT(md_str.find("- **Total Triggers:** 4") != std::string::npos);

    // 7. Reset validation
    benchmark.reset();
    auto s_reset = benchmark.get_summary();
    STUTTO_ASSERT(s_reset.stutters_detected == 0);
    STUTTO_ASSERT(s_reset.minor_stutters == 0);
    STUTTO_ASSERT(s_reset.minor_stall_ms == 0.0);
    STUTTO_ASSERT(s_reset.total_triggers == 0);

    std::cout << "[TEST 22] PASSED\n";
}

static void test_judder_filtered_event_stall_exclusion() {
    std::cout << "[TEST 23] Judder Filtered Event Stall Exclusion...\n";
    const uint64_t qpc_freq = stuttometer::get_qpc_frequency();
    stuttometer::SessionBenchmark benchmark(qpc_freq);
    benchmark.retarget(1234);

    // 1. Ingest normal non-judder filtered event (15.0ms) -> both count and stall time increment
    benchmark.ingest_filtered_event(1234, 15.0, stuttometer::TriggerReason::RELATIVE_SPIKE);
    auto s1 = benchmark.get_summary();
    STUTTO_ASSERT(s1.minor_stutters == 1);
    STUTTO_ASSERT(std::abs(s1.minor_stall_ms - 15.0) < 0.01);

    // 2. Ingest judder filtered event (2500.0ms span) -> count increments, stall time DOES NOT increment
    benchmark.ingest_filtered_event(1234, 2500.0, stuttometer::TriggerReason::CADENCE_JUDDER);
    auto s2 = benchmark.get_summary();
    STUTTO_ASSERT(s2.minor_stutters == 2);
    STUTTO_ASSERT(std::abs(s2.minor_stall_ms - 15.0) < 0.01); // stall ms remains 15.0ms

    std::cout << "[TEST 23] PASSED\n";
}

static void test_suppressed_transitions_accounting() {
    std::cout << "[TEST 24] Suppressed Transitions Accounting & Schema 1.5...\n";

    const uint64_t qpc_freq = 10000000ULL;
    stuttometer::SessionBenchmark benchmark(qpc_freq);
    benchmark.retarget(1234);

    // 1. Suppressed LOADING_SCREEN report -> increments suppressed_transitions only
    stuttometer::DiagnosticReport rep_sup;
    rep_sup.trigger.target_pid = 1234;
    rep_sup.trigger.source = stuttometer::TriggerSource::DXGI_PRESENT_STUTTER;
    rep_sup.trigger.reason = stuttometer::TriggerReason::RELATIVE_SPIKE;
    rep_sup.trigger.duration_ms = 250.0;
    rep_sup.trigger.baseline_avg_ms = 16.67;
    rep_sup.event_context.classification = stuttometer::EventContextClass::LOADING_SCREEN;
    rep_sup.event_context.confidence = 0.85;
    rep_sup.event_context.policy_applied = true;
    benchmark.ingest_report(rep_sup);

    // 2. GAMEPLAY is never suppressible even if policy_applied were set
    stuttometer::DiagnosticReport rep_gp;
    rep_gp.trigger.target_pid = 1234;
    rep_gp.trigger.source = stuttometer::TriggerSource::DXGI_PRESENT_STUTTER;
    rep_gp.trigger.reason = stuttometer::TriggerReason::RELATIVE_SPIKE;
    rep_gp.trigger.duration_ms = 50.0;
    rep_gp.trigger.baseline_avg_ms = 16.67;
    rep_gp.event_context.classification = stuttometer::EventContextClass::GAMEPLAY;
    rep_gp.event_context.confidence = 0.85;
    rep_gp.event_context.policy_applied = true;
    benchmark.ingest_report(rep_gp);

    auto s = benchmark.get_summary();
    STUTTO_ASSERT(s.suppressed_transitions == 1);
    STUTTO_ASSERT(s.stutters_detected == 1);
    STUTTO_ASSERT(s.total_triggers == 1);

    auto j = nlohmann::json::parse(s.to_json());
    STUTTO_ASSERT(j["schema_version"] == "1.5");
    STUTTO_ASSERT(j["suppressed_transitions"] == 1);
    STUTTO_ASSERT(s.to_markdown().find("- **Suppressed Transitions:** 1") != std::string::npos);

    benchmark.reset();
    STUTTO_ASSERT(benchmark.get_summary().suppressed_transitions == 0);

    std::cout << "[TEST 24] PASSED\n";
}

static void test_freeze_duration_and_reset() {
    std::cout << "[TEST 25] Freeze Duration Latch, Idempotency & Reset/Retarget Clear...\n";

    const uint64_t qpc_freq = stuttometer::get_qpc_frequency();
    const uint64_t base_qpc = stuttometer::get_current_qpc();
    stuttometer::SessionBenchmark benchmark(qpc_freq);
    benchmark.retarget(1234);

    // 1. Calling freeze_duration() before any frames arrive must be a no-op
    benchmark.freeze_duration();
    STUTTO_ASSERT(benchmark.get_summary().duration_ms == 0.0);

    // 2. First frame starts session clock; sleeping >16ms advances duration_ms
    benchmark.ingest_frame(1234, 16.67, base_qpc);
    std::this_thread::sleep_for(std::chrono::milliseconds(40));
    const double active_ms = benchmark.get_summary().duration_ms;
    STUTTO_ASSERT(active_ms > 0.0);

    // 3. freeze_duration() latches duration_ms and is idempotent on subsequent calls
    benchmark.freeze_duration();
    const double frozen_ms = benchmark.get_summary().duration_ms;
    STUTTO_ASSERT(frozen_ms >= active_ms);

    std::this_thread::sleep_for(std::chrono::milliseconds(40));
    benchmark.freeze_duration(); // second call must not overwrite the latched end tick
    STUTTO_ASSERT(benchmark.get_summary().duration_ms == frozen_ms);

    // 4. reset() clears the frozen end tick so a fresh session ticks again
    benchmark.reset();
    benchmark.ingest_frame(1234, 16.67, base_qpc + 1000);
    const double after_reset_t0 = benchmark.get_summary().duration_ms;
    std::this_thread::sleep_for(std::chrono::milliseconds(40));
    const double after_reset_t1 = benchmark.get_summary().duration_ms;
    STUTTO_ASSERT(after_reset_t1 > after_reset_t0);

    // 5. retarget() also clears the frozen end tick
    benchmark.freeze_duration();
    benchmark.retarget(5678);
    benchmark.ingest_frame(5678, 16.67, base_qpc + 2000);
    const double after_retarget_t0 = benchmark.get_summary().duration_ms;
    std::this_thread::sleep_for(std::chrono::milliseconds(40));
    const double after_retarget_t1 = benchmark.get_summary().duration_ms;
    STUTTO_ASSERT(after_retarget_t1 > after_retarget_t0);

    std::cout << "[TEST 25] PASSED\n";
}

static void test_stall_pct_denominator_includes_normal_reports() {
    std::cout << "[TEST 26] stall_pct denominator includes NORMAL reports (C3-3)...\n";

    const uint64_t qpc_freq = 10000000ULL;
    stuttometer::SessionBenchmark benchmark(qpc_freq);
    benchmark.retarget(1234);

    auto make_rep = [](double dur_ms, const std::string& hyp, stuttometer::AttributionTag tag) {
        stuttometer::DiagnosticReport r{};
        r.trigger.target_pid = 1234;
        r.trigger.source = stuttometer::TriggerSource::DXGI_PRESENT_STUTTER;
        r.trigger.reason = stuttometer::TriggerReason::RELATIVE_SPIKE;
        r.trigger.duration_ms = dur_ms;
        r.trigger.baseline_avg_ms = 16.67;
        r.trigger.spike_ratio = dur_ms / 16.67;
        r.hardware_vblank_ms = 16.67;
        r.attribution = tag;
        stuttometer::Diagnosis d{};
        d.hypothesis = hyp;
        d.confidence = 0.80;
        r.diagnoses.push_back(d);
        return r;
    };

    // 1. NORMAL-only session (18ms and 12ms < 1.5x vblank = 25ms -> both NORMAL)
    benchmark.ingest_report(make_rep(18.0, "dpc_isr_spike", stuttometer::AttributionTag::EXTERNAL_CONTENTION));
    benchmark.ingest_report(make_rep(12.0, "disk_io_stall", stuttometer::AttributionTag::DWM_COMPOSITION));
    auto s1 = benchmark.get_summary();
    STUTTO_ASSERT(s1.net_stall_ms == 0.0);
    STUTTO_ASSERT(s1.stutters_detected == 0);
    STUTTO_ASSERT(s1.minor_stutters == 2);
    STUTTO_ASSERT(s1.culprits.size() == 2);
    STUTTO_ASSERT(std::abs(s1.culprits[0].stall_pct - 60.0) < 0.2);
    STUTTO_ASSERT(std::abs(s1.culprits[1].stall_pct - 40.0) < 0.2);
    double tag_sum1 = 0.0;
    for (const auto& ts : s1.tag_stats) tag_sum1 += ts.stall_pct;
    STUTTO_ASSERT(std::abs(tag_sum1 - 100.0) < 0.2);

    // 2. Mixed WARNING (60ms) + 6 distinct NORMAL (10ms each) -> triggers Other bucket, sums to 100%
    benchmark.reset();
    benchmark.ingest_report(make_rep(60.0, "hyp_warn", stuttometer::AttributionTag::EXTERNAL_CONTENTION));
    for (int i = 0; i < 6; ++i) {
        benchmark.ingest_report(make_rep(10.0, "hyp_norm_" + std::to_string(i), stuttometer::AttributionTag::GAME_ENGINE));
    }
    auto s2 = benchmark.get_summary();
    STUTTO_ASSERT(std::abs(s2.net_stall_ms - 60.0) < 0.01);
    double culprit_sum = 0.0;
    bool saw_other = false;
    for (const auto& c : s2.culprits) {
        STUTTO_ASSERT(c.stall_pct <= 100.0);
        culprit_sum += c.stall_pct;
        if (c.hypothesis == "Other") saw_other = true;
    }
    STUTTO_ASSERT(saw_other);
    STUTTO_ASSERT(std::abs(culprit_sum - 100.0) < 0.5);
    double tag_sum2 = 0.0;
    for (const auto& ts : s2.tag_stats) {
        STUTTO_ASSERT(ts.stall_pct <= 100.0);
        tag_sum2 += ts.stall_pct;
    }
    STUTTO_ASSERT(std::abs(tag_sum2 - 100.0) < 0.5);

    // 3. Reset clears attributed_stall_ms_
    benchmark.reset();
    benchmark.ingest_report(make_rep(15.0, "dpc_isr_spike", stuttometer::AttributionTag::EXTERNAL_CONTENTION));
    auto s3 = benchmark.get_summary();
    STUTTO_ASSERT(s3.culprits.size() == 1);
    STUTTO_ASSERT(std::abs(s3.culprits[0].stall_pct - 100.0) < 0.2);

    std::cout << "[TEST 26] PASSED\n";
}

static void test_benchmark_summary_invalid_utf8_to_json() {
    std::cout << "[TEST 27] BenchmarkSummary::to_json invalid UTF-8 replacement (C3-6)...\n";
    stuttometer::BenchmarkSummary summary{};
    summary.target_process = "Bad\xFF\xFE.exe";
    const std::string dumped = summary.to_json();
    const auto parsed = nlohmann::json::parse(dumped);
    STUTTO_ASSERT(parsed["target_process"].get<std::string>().find(".exe") != std::string::npos);
    std::cout << "[TEST 27] PASSED\n";
}

static void test_non_finite_and_overflow_guards() {
    std::cout << "[TEST 28] SessionBenchmark non-finite & saturation guards (C3-10)...\n";
    const uint64_t qpc_freq = 10000000ULL;
    stuttometer::SessionBenchmark benchmark(qpc_freq);
    benchmark.retarget(1234);

    const double qnan = std::numeric_limits<double>::quiet_NaN();
    const double pinf = std::numeric_limits<double>::infinity();
    const double ninf = -std::numeric_limits<double>::infinity();

    uint64_t qpc = 10000000ULL;
    for (int i = 0; i < 5; ++i) {
        qpc += 166700ULL;
        benchmark.ingest_frame(1234, 16.67, qpc);
    }
    benchmark.ingest_frame(1234, qnan, qpc + 1000);
    benchmark.ingest_frame(1234, pinf, qpc + 2000);
    benchmark.ingest_frame(1234, ninf, qpc + 3000);

    benchmark.ingest_filtered_event(1234, qnan, stuttometer::TriggerReason::RELATIVE_SPIKE);
    benchmark.ingest_filtered_event(1234, pinf, stuttometer::TriggerReason::RELATIVE_SPIKE);
    benchmark.ingest_filtered_event(1234, ninf, stuttometer::TriggerReason::RELATIVE_SPIKE);
    benchmark.ingest_filtered_event(1234, -5.0, stuttometer::TriggerReason::RELATIVE_SPIKE);

    auto s_mid = benchmark.get_summary();
    STUTTO_ASSERT(s_mid.total_frames == 5);
    STUTTO_ASSERT(s_mid.minor_stutters == 0);
    STUTTO_ASSERT(s_mid.minor_stall_ms == 0.0);
    STUTTO_ASSERT(std::isfinite(s_mid.frametimes.avg_fps));
    STUTTO_ASSERT(std::isfinite(s_mid.frametimes.p99_frametime_ms));

    // Non-finite durations & confidence in ingest_report
    for (double bad_dur : {qnan, pinf, -10.0}) {
        stuttometer::DiagnosticReport rep{};
        rep.trigger.target_pid = 1234;
        rep.trigger.source = stuttometer::TriggerSource::DXGI_PRESENT_STUTTER;
        rep.trigger.duration_ms = bad_dur;
        stuttometer::Diagnosis d{};
        d.hypothesis = "dpc_isr_spike";
        d.confidence = qnan;
        rep.diagnoses.push_back(d);
        benchmark.ingest_report(rep);
    }
    auto s_rep = benchmark.get_summary();
    STUTTO_ASSERT(std::isfinite(s_rep.net_stall_ms) && s_rep.net_stall_ms >= 0.0);
    STUTTO_ASSERT(std::isfinite(s_rep.minor_stall_ms) && s_rep.minor_stall_ms >= 0.0);
    STUTTO_ASSERT(std::isfinite(s_rep.worst_stutter_ms) && s_rep.worst_stutter_ms >= 0.0);
    for (const auto& c : s_rep.culprits) {
        STUTTO_ASSERT(std::isfinite(c.avg_confidence_pct) && c.avg_confidence_pct >= 0.0);
    }

    // Huge finite duration saturates cleanly in minor_stall_us_
    benchmark.reset();
    benchmark.ingest_filtered_event(1234, 1e18, stuttometer::TriggerReason::RELATIVE_SPIKE);
    auto s_sat = benchmark.get_summary();
    STUTTO_ASSERT(s_sat.minor_stutters == 1);
    STUTTO_ASSERT(std::isfinite(s_sat.minor_stall_ms) && s_sat.minor_stall_ms > 0.0);

    std::cout << "[TEST 28] PASSED\n";
}

static stuttometer::DiagnosticReport make_spike_report(
    uint32_t pid,
    uint64_t timestamp_qpc,
    double duration_ms = 55.0,
    stuttometer::TriggerSource source = stuttometer::TriggerSource::DXGI_PRESENT_STUTTER,
    stuttometer::TriggerReason reason = stuttometer::TriggerReason::STATIC_THRESHOLD) {
    stuttometer::DiagnosticReport rep{};
    rep.target_process = "game.exe";
    rep.trigger.target_pid = pid;
    rep.trigger.source = source;
    rep.trigger.reason = reason;
    rep.trigger.duration_ms = duration_ms;
    rep.trigger.trigger_timestamp_qpc = timestamp_qpc;
    rep.present_threshold_ms = 16.6667;
    stuttometer::Diagnosis d{};
    d.hypothesis = "dpc_isr_spike";
    d.confidence = 0.85;
    rep.diagnoses.push_back(d);
    return rep;
}

static void test_periodic_clean_with_jitter_and_serialization() {
    std::cout << "[TEST 29] Periodic Trend - Clean 60s with Jitter & Serialization...\n";
    const uint64_t qpc_freq = 10000000ULL;
    const uint64_t base_qpc = 1000000000ULL;
    stuttometer::SessionBenchmark benchmark(qpc_freq);
    benchmark.retarget(1234);

    // 10 periodic spikes around 60s with deterministic jitter <= 1.2s
    const std::vector<double> periodic_offsets = {
        0.0, 60.8, 119.2, 180.5, 239.4, 301.1, 359.3, 420.6, 479.0, 540.9
    };
    // 6 irregular non-periodic noise spikes
    const std::vector<double> noise_offsets = {
        17.3, 83.7, 151.2, 268.9, 392.4, 511.6
    };

    for (double sec : periodic_offsets) {
        benchmark.ingest_report(make_spike_report(
            1234, base_qpc + stuttometer::ms_to_qpc_delta(sec * 1000.0, qpc_freq)));
    }
    for (double sec : noise_offsets) {
        benchmark.ingest_report(make_spike_report(
            1234, base_qpc + stuttometer::ms_to_qpc_delta(sec * 1000.0, qpc_freq)));
    }

    auto summary = benchmark.get_summary();
    STUTTO_ASSERT(summary.periodic_trend.detected);
    STUTTO_ASSERT(summary.periodic_trend.interval_sec >= 59.0 && summary.periodic_trend.interval_sec <= 61.0);
    STUTTO_ASSERT(summary.periodic_trend.matched_count >= 10);
    STUTTO_ASSERT(summary.periodic_trend.total_count == 16);
    STUTTO_ASSERT(summary.periodic_trend.jitter_sec <= 1.5);
    STUTTO_ASSERT(summary.periodic_trend.confidence >= 0.70);

    const auto j = nlohmann::json::parse(summary.to_json());
    STUTTO_ASSERT(j["schema_version"] == "1.5");
    STUTTO_ASSERT(j.contains("periodic_trend"));
    STUTTO_ASSERT(j["periodic_trend"]["detected"] == true);
    STUTTO_ASSERT(j["periodic_trend"]["matched_count"] == summary.periodic_trend.matched_count);
    STUTTO_ASSERT(j["periodic_trend"]["total_count"] == 16);
    STUTTO_ASSERT(j["periodic_trend"].contains("interval_sec"));
    STUTTO_ASSERT(j["periodic_trend"].contains("jitter_sec"));
    STUTTO_ASSERT(j["periodic_trend"].contains("confidence"));

    const std::string md = summary.to_markdown();
    STUTTO_ASSERT(md.find("- **Periodic Pattern:**") != std::string::npos);
    STUTTO_ASSERT(md.find("~60.") != std::string::npos);
    STUTTO_ASSERT(md.find("jitter \xC2\xB1") != std::string::npos);
    std::cout << "[TEST 29] PASSED\n";
}

static void test_periodic_missing_cycles() {
    std::cout << "[TEST 30] Periodic Trend - Missing Cycles Resilience...\n";
    const uint64_t qpc_freq = 10000000ULL;
    const uint64_t base_qpc = 1000000000ULL;
    stuttometer::SessionBenchmark benchmark(qpc_freq);
    benchmark.retarget(1234);

    // k = {0, 1, 2, 4, 5, 7} * 60s with +-1.0s jitter
    const std::vector<double> offsets = {
        0.0, 60.4, 119.3, 240.6, 299.2, 420.5
    };
    for (double sec : offsets) {
        benchmark.ingest_report(make_spike_report(
            1234, base_qpc + stuttometer::ms_to_qpc_delta(sec * 1000.0, qpc_freq)));
    }

    auto summary = benchmark.get_summary();
    STUTTO_ASSERT(summary.periodic_trend.detected);
    STUTTO_ASSERT(summary.periodic_trend.interval_sec >= 59.0 && summary.periodic_trend.interval_sec <= 61.0);
    STUTTO_ASSERT(summary.periodic_trend.matched_count == 6);
    STUTTO_ASSERT(summary.periodic_trend.total_count == 6);
    std::cout << "[TEST 30] PASSED\n";
}

static void test_periodic_harmonic_disambiguation() {
    std::cout << "[TEST 31] Periodic Trend - Harmonic & Sub-Harmonic Disambiguation...\n";
    const uint64_t qpc_freq = 10000000ULL;
    const uint64_t base_qpc = 1000000000ULL;

    // 60s spikes + 1 stray spike at 90s -> must detect ~60s, NOT 30s
    {
        stuttometer::SessionBenchmark benchmark(qpc_freq);
        benchmark.retarget(1234);
        const std::vector<double> offsets = { 0.0, 60.2, 90.0, 119.8, 180.1, 240.3 };
        for (double sec : offsets) {
            benchmark.ingest_report(make_spike_report(
                1234, base_qpc + stuttometer::ms_to_qpc_delta(sec * 1000.0, qpc_freq)));
        }
        auto summary = benchmark.get_summary();
        STUTTO_ASSERT(summary.periodic_trend.detected);
        STUTTO_ASSERT(summary.periodic_trend.interval_sec >= 58.0 && summary.periodic_trend.interval_sec <= 62.0);
    }

    // Pure 30s spikes (8x) -> must detect ~30s, NOT 60s
    {
        stuttometer::SessionBenchmark benchmark(qpc_freq);
        benchmark.retarget(1234);
        for (int i = 0; i < 8; ++i) {
            const double sec = static_cast<double>(i) * 30.0 + ((i % 2 == 0) ? 0.2 : -0.2);
            benchmark.ingest_report(make_spike_report(
                1234, base_qpc + stuttometer::ms_to_qpc_delta(sec * 1000.0, qpc_freq)));
        }
        auto summary = benchmark.get_summary();
        STUTTO_ASSERT(summary.periodic_trend.detected);
        STUTTO_ASSERT(summary.periodic_trend.interval_sec >= 29.0 && summary.periodic_trend.interval_sec <= 31.0);
        STUTTO_ASSERT(summary.periodic_trend.matched_count == 8);
    }
    std::cout << "[TEST 31] PASSED\n";
}

static void test_periodic_cooldown_storm_rejected() {
    std::cout << "[TEST 32] Periodic Trend - Cooldown-Throttled Stutter Storm Rejected...\n";
    const uint64_t qpc_freq = 10000000ULL;
    const uint64_t base_qpc = 1000000000ULL;
    stuttometer::SessionBenchmark benchmark(qpc_freq);
    benchmark.retarget(1234);

    // 30 spikes spaced at 1.05s -> must NOT alias to 3.15s
    for (int i = 0; i < 30; ++i) {
        const double sec = static_cast<double>(i) * 1.05;
        benchmark.ingest_report(make_spike_report(
            1234, base_qpc + stuttometer::ms_to_qpc_delta(sec * 1000.0, qpc_freq)));
    }

    auto summary = benchmark.get_summary();
    STUTTO_ASSERT(!summary.periodic_trend.detected);
    STUTTO_ASSERT(summary.periodic_trend.total_count == 30);
    std::cout << "[TEST 32] PASSED\n";
}

static void test_periodic_random_noise_no_false_positive() {
    std::cout << "[TEST 33] Periodic Trend - Random Non-Periodic Noise...\n";
    const uint64_t qpc_freq = 10000000ULL;
    const uint64_t base_qpc = 1000000000ULL;
    stuttometer::SessionBenchmark benchmark(qpc_freq);
    benchmark.retarget(1234);

    const std::vector<double> irregular = {
        0.0, 4.3, 19.8, 31.2, 74.6, 82.1, 129.5, 166.7,
        211.0, 219.4, 287.9, 344.2, 412.6, 489.1, 533.8, 610.5
    };
    for (double sec : irregular) {
        benchmark.ingest_report(make_spike_report(
            1234, base_qpc + stuttometer::ms_to_qpc_delta(sec * 1000.0, qpc_freq)));
    }

    auto summary = benchmark.get_summary();
    STUTTO_ASSERT(!summary.periodic_trend.detected);
    STUTTO_ASSERT(summary.periodic_trend.total_count == 16);

    const auto j = nlohmann::json::parse(summary.to_json());
    STUTTO_ASSERT(j["periodic_trend"]["detected"] == false);
    STUTTO_ASSERT(j["periodic_trend"]["total_count"] == 16);

    const std::string md = summary.to_markdown();
    STUTTO_ASSERT(md.find("Periodic Pattern:") == std::string::npos);
    std::cout << "[TEST 33] PASSED\n";
}

static void test_periodic_edge_cases_and_filtering() {
    std::cout << "[TEST 34] Periodic Trend - Edge Cases & Filtering Invariants...\n";
    const uint64_t qpc_freq = 10000000ULL;
    const uint64_t base_qpc = 1000000000ULL;

    // Fewer than 4 events (0, 1, 2, 3)
    {
        stuttometer::SessionBenchmark benchmark(qpc_freq);
        benchmark.retarget(1234);
        STUTTO_ASSERT(!benchmark.get_summary().periodic_trend.detected);
        for (int i = 0; i < 3; ++i) {
            benchmark.ingest_report(make_spike_report(
                1234, base_qpc + stuttometer::ms_to_qpc_delta(i * 60000.0, qpc_freq)));
            auto s = benchmark.get_summary();
            STUTTO_ASSERT(!s.periodic_trend.detected);
            STUTTO_ASSERT(s.periodic_trend.total_count == static_cast<uint32_t>(i + 1));
        }
    }

    // Duplicate / burst timestamps
    {
        stuttometer::SessionBenchmark benchmark(qpc_freq);
        benchmark.retarget(1234);
        for (double sec : { 0.0, 0.0, 0.0, 60.0, 60.0, 60.0 }) {
            benchmark.ingest_report(make_spike_report(
                1234, base_qpc + stuttometer::ms_to_qpc_delta(sec * 1000.0, qpc_freq)));
        }
        STUTTO_ASSERT(!benchmark.get_summary().periodic_trend.detected);

        benchmark.reset();
        for (int i = 0; i < 5; ++i) {
            benchmark.ingest_report(make_spike_report(1234, base_qpc));
        }
        STUTTO_ASSERT(!benchmark.get_summary().periodic_trend.detected);
    }

    // Out-of-order ingest_report() delivery
    {
        stuttometer::SessionBenchmark benchmark(qpc_freq);
        benchmark.retarget(1234);
        for (double sec : { 240.0, 60.2, 180.1, 0.0, 119.9, 300.0 }) {
            benchmark.ingest_report(make_spike_report(
                1234, base_qpc + stuttometer::ms_to_qpc_delta(sec * 1000.0, qpc_freq)));
        }
        auto s = benchmark.get_summary();
        STUTTO_ASSERT(s.periodic_trend.detected);
        STUTTO_ASSERT(s.periodic_trend.interval_sec >= 59.0 && s.periodic_trend.interval_sec <= 61.0);
    }

    // qpc_freq == 0 and trigger_timestamp_qpc == 0
    {
        stuttometer::SessionBenchmark zero_freq_bench(0);
        zero_freq_bench.retarget(1234);
        for (int i = 0; i < 6; ++i) {
            zero_freq_bench.ingest_report(make_spike_report(1234, base_qpc + i * 600000000ULL));
        }
        auto s0 = zero_freq_bench.get_summary();
        STUTTO_ASSERT(!s0.periodic_trend.detected);
        STUTTO_ASSERT(std::isfinite(s0.periodic_trend.interval_sec));

        stuttometer::SessionBenchmark normal_bench(qpc_freq);
        normal_bench.retarget(1234);
        for (int i = 0; i < 6; ++i) {
            normal_bench.ingest_report(make_spike_report(1234, 0));
        }
        auto sz = normal_bench.get_summary();
        STUTTO_ASSERT(!sz.periodic_trend.detected);
        STUTTO_ASSERT(sz.periodic_trend.total_count == 0);
    }

    // Excluded categories: AUDIO_GLITCH, CADENCE_JUDDER (every 5s!), NORMAL minor, suppressed transition
    {
        stuttometer::SessionBenchmark benchmark(qpc_freq);
        benchmark.retarget(1234);
        for (int i = 0; i < 10; ++i) {
            const uint64_t ts = base_qpc + stuttometer::ms_to_qpc_delta(i * 5000.0, qpc_freq);
            benchmark.ingest_report(make_spike_report(1234, ts, 50.0, stuttometer::TriggerSource::AUDIO_GLITCH));
            benchmark.ingest_report(make_spike_report(1234, ts, 5000.0, stuttometer::TriggerSource::FRAME_PACING_JUDDER, stuttometer::TriggerReason::CADENCE_JUDDER));
            benchmark.ingest_report(make_spike_report(1234, ts, 20.0)); // NORMAL (< 1.5 * 16.6667ms)
            auto sup = make_spike_report(1234, ts, 200.0);
            sup.event_context.classification = stuttometer::EventContextClass::LOADING_SCREEN;
            sup.event_context.policy_applied = true;
            benchmark.ingest_report(sup);
        }
        auto s = benchmark.get_summary();
        STUTTO_ASSERT(!s.periodic_trend.detected);
        STUTTO_ASSERT(s.periodic_trend.total_count == 0);
    }
    std::cout << "[TEST 34] PASSED\n";
}

static void test_periodic_competing_patterns() {
    std::cout << "[TEST 35] Periodic Trend - Competing Patterns (10s vs 60s)...\n";
    const uint64_t qpc_freq = 10000000ULL;
    const uint64_t base_qpc = 1000000000ULL;
    stuttometer::SessionBenchmark benchmark(qpc_freq);
    benchmark.retarget(1234);

    // 10s timer (10x)
    for (int i = 0; i < 10; ++i) {
        benchmark.ingest_report(make_spike_report(
            1234, base_qpc + stuttometer::ms_to_qpc_delta(i * 10000.0, qpc_freq)));
    }
    // 60s timer (4x, offset to avoid exact overlap)
    for (int i = 0; i < 4; ++i) {
        benchmark.ingest_report(make_spike_report(
            1234, base_qpc + stuttometer::ms_to_qpc_delta((13.7 + i * 60.0) * 1000.0, qpc_freq)));
    }

    auto s = benchmark.get_summary();
    STUTTO_ASSERT(s.periodic_trend.detected);
    STUTTO_ASSERT(s.periodic_trend.interval_sec >= 9.5 && s.periodic_trend.interval_sec <= 10.5);
    std::cout << "[TEST 35] PASSED\n";
}

static void test_periodic_lifecycle_fifo_and_redaction() {
    std::cout << "[TEST 36] Periodic Trend - FIFO Cap, Redaction & Reset/Retarget...\n";
    const uint64_t qpc_freq = 10000000ULL;
    const uint64_t base_qpc = 1000000000ULL;
    stuttometer::SessionBenchmark benchmark(qpc_freq);
    benchmark.retarget(1234);

    // First 200 irregular timestamps
    std::mt19937 rng(42);
    std::uniform_real_distribution<double> step(3.5, 41.0);
    double t = 0.0;
    for (int i = 0; i < 200; ++i) {
        t += step(rng);
        benchmark.ingest_report(make_spike_report(
            1234, base_qpc + stuttometer::ms_to_qpc_delta(t * 1000.0, qpc_freq)));
    }
    // Next 400 spikes strictly at 15.0s -> FIFO drops the first 88 irregular spikes
    for (int i = 0; i < 400; ++i) {
        t += 15.0;
        benchmark.ingest_report(make_spike_report(
            1234, base_qpc + stuttometer::ms_to_qpc_delta(t * 1000.0, qpc_freq)));
    }

    auto s = benchmark.get_summary();
    STUTTO_ASSERT(s.periodic_trend.detected);
    STUTTO_ASSERT(s.periodic_trend.total_count == stuttometer::bench_tuning::PERIODIC_MAX_TIMESTAMPS);
    STUTTO_ASSERT(s.periodic_trend.interval_sec >= 14.5 && s.periodic_trend.interval_sec <= 15.5);

    // Redaction preserves periodic_trend intact (no PII)
    auto sr = benchmark.get_summary(true);
    STUTTO_ASSERT(sr.periodic_trend.detected);
    STUTTO_ASSERT(sr.periodic_trend.total_count == s.periodic_trend.total_count);
    STUTTO_ASSERT(std::abs(sr.periodic_trend.interval_sec - s.periodic_trend.interval_sec) < 1e-9);

    // reset() clears periodic_trend
    benchmark.reset();
    auto s_reset = benchmark.get_summary();
    STUTTO_ASSERT(!s_reset.periodic_trend.detected);
    STUTTO_ASSERT(s_reset.periodic_trend.total_count == 0);

    // Populate again, then retarget() clears periodic_trend
    for (int i = 0; i < 6; ++i) {
        benchmark.ingest_report(make_spike_report(
            1234, base_qpc + stuttometer::ms_to_qpc_delta(i * 60000.0, qpc_freq)));
    }
    STUTTO_ASSERT(benchmark.get_summary().periodic_trend.detected);
    benchmark.retarget(5678);
    auto s_ret = benchmark.get_summary();
    STUTTO_ASSERT(!s_ret.periodic_trend.detected);
    STUTTO_ASSERT(s_ret.periodic_trend.total_count == 0);
    std::cout << "[TEST 36] PASSED\n";
}

static void test_periodic_small_even_count_jitter() {
    std::cout << "[TEST 37] Periodic Trend - Small Even-Count Median with Jitter (N=5)...\n";
    const uint64_t qpc_freq = 10000000ULL;
    const uint64_t base_qpc = 1000000000ULL;

    auto run_case = [&](double period, double jit) {
        stuttometer::SessionBenchmark benchmark(qpc_freq);
        benchmark.retarget(1234);
        // Alternating +/-jit produces [period - 2*jit, period - 2*jit, period + 2*jit, period + 2*jit]
        // whose middle two elements MUST be averaged (not upper-median).
        for (int i = 0; i < 5; ++i) {
            const double sign = (i % 2 == 0) ? -1.0 : 1.0;
            const double sec = 10.0 + static_cast<double>(i) * period + sign * jit;
            benchmark.ingest_report(make_spike_report(
                1234, base_qpc + stuttometer::ms_to_qpc_delta(sec * 1000.0, qpc_freq)));
        }
        auto s = benchmark.get_summary();
        STUTTO_ASSERT(s.periodic_trend.detected);
        STUTTO_ASSERT(s.periodic_trend.matched_count == 5);
        STUTTO_ASSERT(std::abs(s.periodic_trend.interval_sec - period) <= std::max(1.0, period * 0.03));
    };

    run_case(60.0, 1.0);
    run_case(30.0, 0.5);
    run_case(10.0, 0.2);
    std::cout << "[TEST 37] PASSED\n";
}

static void test_periodic_long_period_amid_short_noise() {
    std::cout << "[TEST 38] Periodic Trend - Long Period Amid Short Noise Clusters...\n";
    const uint64_t qpc_freq = 10000000ULL;
    const uint64_t base_qpc = 1000000000ULL;

    // 15x 60.0s (+-0.2s) + 35 random noise spikes over 900s (incl. short 3.5s-8s noise)
    {
        stuttometer::SessionBenchmark benchmark(qpc_freq);
        benchmark.retarget(1234);
        std::mt19937 rng(123);
        std::uniform_real_distribution<double> jit(-0.2, 0.2);
        std::uniform_real_distribution<double> noise(0.0, 900.0);
        for (int i = 0; i < 15; ++i) {
            const double sec = 5.0 + i * 60.0 + jit(rng);
            benchmark.ingest_report(make_spike_report(
                1234, base_qpc + stuttometer::ms_to_qpc_delta(sec * 1000.0, qpc_freq)));
        }
        for (double s_short : { 12.0, 16.0, 20.0, 24.0, 28.0 }) {
            benchmark.ingest_report(make_spike_report(
                1234, base_qpc + stuttometer::ms_to_qpc_delta(s_short * 1000.0, qpc_freq)));
        }
        for (int i = 0; i < 30; ++i) {
            benchmark.ingest_report(make_spike_report(
                1234, base_qpc + stuttometer::ms_to_qpc_delta(noise(rng) * 1000.0, qpc_freq)));
        }
        auto s = benchmark.get_summary();
        STUTTO_ASSERT(s.periodic_trend.detected);
        STUTTO_ASSERT(s.periodic_trend.interval_sec >= 59.0 && s.periodic_trend.interval_sec <= 61.0);
        STUTTO_ASSERT(s.periodic_trend.matched_count >= 14);
    }

    // 10x 300.0s (+-0.5s) + 25 random noise spikes over 3000s
    {
        stuttometer::SessionBenchmark benchmark(qpc_freq);
        benchmark.retarget(1234);
        std::mt19937 rng(456);
        std::uniform_real_distribution<double> jit(-0.5, 0.5);
        std::uniform_real_distribution<double> noise(0.0, 3000.0);
        for (int i = 0; i < 10; ++i) {
            const double sec = 20.0 + i * 300.0 + jit(rng);
            benchmark.ingest_report(make_spike_report(
                1234, base_qpc + stuttometer::ms_to_qpc_delta(sec * 1000.0, qpc_freq)));
        }
        for (int i = 0; i < 25; ++i) {
            benchmark.ingest_report(make_spike_report(
                1234, base_qpc + stuttometer::ms_to_qpc_delta(noise(rng) * 1000.0, qpc_freq)));
        }
        auto s = benchmark.get_summary();
        STUTTO_ASSERT(s.periodic_trend.detected);
        STUTTO_ASSERT(s.periodic_trend.interval_sec >= 298.0 && s.periodic_trend.interval_sec <= 302.0);
    }

    // Large n=200: 60x 60.0s (+-0.2s) + 140 random noise spikes over 3600s
    {
        stuttometer::SessionBenchmark benchmark(qpc_freq);
        benchmark.retarget(1234);
        std::mt19937 rng(789);
        std::uniform_real_distribution<double> jit(-0.2, 0.2);
        std::uniform_real_distribution<double> noise(0.0, 3600.0);
        for (int i = 0; i < 60; ++i) {
            const double sec = 5.0 + i * 60.0 + jit(rng);
            benchmark.ingest_report(make_spike_report(
                1234, base_qpc + stuttometer::ms_to_qpc_delta(sec * 1000.0, qpc_freq)));
        }
        for (int i = 0; i < 140; ++i) {
            benchmark.ingest_report(make_spike_report(
                1234, base_qpc + stuttometer::ms_to_qpc_delta(noise(rng) * 1000.0, qpc_freq)));
        }
        auto s = benchmark.get_summary();
        STUTTO_ASSERT(s.periodic_trend.detected);
        STUTTO_ASSERT(s.periodic_trend.interval_sec >= 59.0 && s.periodic_trend.interval_sec <= 61.0);
    }
    std::cout << "[TEST 38] PASSED\n";
}

static void test_periodic_harmonic_descent_high_multiple() {
    std::cout << "[TEST 39] Periodic Trend - High-Multiple Harmonic Descent (n=512, 15s +-0.2s)...\n";
    const uint64_t qpc_freq = 10000000ULL;
    const uint64_t base_qpc = 1000000000ULL;
    stuttometer::SessionBenchmark benchmark(qpc_freq);
    benchmark.retarget(1234);

    std::mt19937 rng(42);
    std::uniform_real_distribution<double> step(3.5, 41.0);
    std::uniform_real_distribution<double> jit(-0.2, 0.2);
    double t = 0.0;
    for (int i = 0; i < 112; ++i) {
        t += step(rng);
        benchmark.ingest_report(make_spike_report(
            1234, base_qpc + stuttometer::ms_to_qpc_delta(t * 1000.0, qpc_freq)));
    }
    const double base_p = t + 20.0;
    for (int i = 0; i < 400; ++i) {
        const double sec = base_p + i * 15.0 + jit(rng);
        benchmark.ingest_report(make_spike_report(
            1234, base_qpc + stuttometer::ms_to_qpc_delta(sec * 1000.0, qpc_freq)));
    }

    auto s = benchmark.get_summary();
    STUTTO_ASSERT(s.periodic_trend.detected);
    STUTTO_ASSERT(s.periodic_trend.total_count == 512);
    STUTTO_ASSERT(s.periodic_trend.interval_sec >= 14.5 && s.periodic_trend.interval_sec <= 15.5);
    std::cout << "[TEST 39] PASSED\n";
}

static void test_periodic_multi_seed_random_and_cooldown_fpr() {
    std::cout << "[TEST 40] Periodic Trend - Multi-Seed Poisson & Cooldown-Censored FPR Sweep...\n";
    const uint64_t qpc_freq = 10000000ULL;
    const uint64_t base_qpc = 1000000000ULL;

    int false_positives = 0;
    const int total_trials = 100;

    // 50 Poisson random streams (n=16 and n=48 alternating)
    for (int seed = 0; seed < 50; ++seed) {
        std::mt19937 rng(1000 + seed);
        std::exponential_distribution<double> gap(seed % 2 == 0 ? 1.0 / 10.0 : 1.0 / 30.0);
        const int count = (seed % 2 == 0) ? 16 : 48;
        stuttometer::SessionBenchmark benchmark(qpc_freq);
        benchmark.retarget(1234);
        double t = 0.0;
        for (int i = 0; i < count; ++i) {
            t += gap(rng);
            benchmark.ingest_report(make_spike_report(
                1234, base_qpc + stuttometer::ms_to_qpc_delta(t * 1000.0, qpc_freq)));
        }
        if (benchmark.get_summary().periodic_trend.detected) {
            ++false_positives;
        }
    }

    // 50 cooldown-censored random bursts (1.0s + Exp(0.5s), n=40)
    for (int seed = 0; seed < 50; ++seed) {
        std::mt19937 rng(2000 + seed);
        std::exponential_distribution<double> extra(2.0); // mean 0.5s
        stuttometer::SessionBenchmark benchmark(qpc_freq);
        benchmark.retarget(1234);
        double t = 0.0;
        for (int i = 0; i < 40; ++i) {
            t += 1.0 + extra(rng);
            benchmark.ingest_report(make_spike_report(
                1234, base_qpc + stuttometer::ms_to_qpc_delta(t * 1000.0, qpc_freq)));
        }
        if (benchmark.get_summary().periodic_trend.detected) {
            ++false_positives;
        }
    }

    STUTTO_ASSERT(false_positives <= 2); // strict <= 2% FPR across 100 random trials
    (void)total_trials;
    std::cout << "[TEST 40] PASSED (FP=" << false_positives << "/100)\n";
}

static void test_periodic_period_boundaries_and_extreme_qpc() {
    std::cout << "[TEST 41] Periodic Trend - Period Boundaries & Extreme QPC Guard...\n";
    const uint64_t qpc_freq = 10000000ULL;
    const uint64_t base_qpc = 1000000000ULL;

    auto run_period = [&](double p, int count) {
        stuttometer::SessionBenchmark benchmark(qpc_freq);
        benchmark.retarget(1234);
        for (int i = 0; i < count; ++i) {
            benchmark.ingest_report(make_spike_report(
                1234, base_qpc + stuttometer::ms_to_qpc_delta(i * p * 1000.0, qpc_freq)));
        }
        return benchmark.get_summary().periodic_trend;
    };

    STUTTO_ASSERT(run_period(3.0, 6).detected);
    STUTTO_ASSERT(!run_period(2.9, 10).detected);
    STUTTO_ASSERT(run_period(3600.0, 6).detected);
    STUTTO_ASSERT(!run_period(3601.0, 6).detected);

    // Extreme QPC span with tiny qpc_freq = 1 -> no crash, finite, not detected
    {
        stuttometer::SessionBenchmark extreme_bench(1ULL);
        extreme_bench.retarget(1234);
        for (uint64_t i = 0; i < 6; ++i) {
            extreme_bench.ingest_report(make_spike_report(1234, 1ULL + i * 1000000000000000ULL));
        }
        auto s = extreme_bench.get_summary();
        STUTTO_ASSERT(!s.periodic_trend.detected);
        STUTTO_ASSERT(std::isfinite(s.periodic_trend.interval_sec));
        STUTTO_ASSERT(std::isfinite(s.periodic_trend.jitter_sec));
    }
    std::cout << "[TEST 41] PASSED\n";
}

static void test_periodic_cache_invalidation_and_concurrency() {
    std::cout << "[TEST 42] Periodic Trend - Epoch Cache Invalidation & Concurrency...\n";
    const uint64_t qpc_freq = 10000000ULL;
    const uint64_t base_qpc = 1000000000ULL;
    stuttometer::SessionBenchmark benchmark(qpc_freq);
    benchmark.retarget(1234);

    for (int i = 0; i < 6; ++i) {
        benchmark.ingest_report(make_spike_report(
            1234, base_qpc + stuttometer::ms_to_qpc_delta(i * 60000.0, qpc_freq)));
    }
    auto s1 = benchmark.get_summary(false);
    auto s2 = benchmark.get_summary(true); // cache hit across redact=true
    STUTTO_ASSERT(s1.periodic_trend.detected);
    STUTTO_ASSERT(s2.periodic_trend.detected);
    STUTTO_ASSERT(s1.periodic_trend.matched_count == s2.periodic_trend.matched_count);
    STUTTO_ASSERT(std::abs(s1.periodic_trend.interval_sec - s2.periodic_trend.interval_sec) < 1e-9);

    // New spike invalidates cache immediately
    benchmark.ingest_report(make_spike_report(
        1234, base_qpc + stuttometer::ms_to_qpc_delta(360000.0, qpc_freq)));
    auto s3 = benchmark.get_summary(false);
    STUTTO_ASSERT(s3.periodic_trend.total_count == 7);
    STUTTO_ASSERT(s3.periodic_trend.matched_count == 7);

    // reset() invalidates cache
    benchmark.reset();
    auto s_reset = benchmark.get_summary(false);
    STUTTO_ASSERT(!s_reset.periodic_trend.detected);
    STUTTO_ASSERT(s_reset.periodic_trend.total_count == 0);

    // Short bounded concurrent stress (ingest + get_summary + reset)
    std::atomic<bool> stop{false};
    std::thread producer([&]() {
        uint64_t seq = 0;
        while (!stop.load(std::memory_order_relaxed)) {
            benchmark.ingest_report(make_spike_report(
                1234, base_qpc + stuttometer::ms_to_qpc_delta((seq % 12) * 15000.0, qpc_freq)));
            if ((seq % 25) == 0) {
                benchmark.reset();
            }
            ++seq;
        }
    });
    for (int i = 0; i < 60; ++i) {
        auto sc = benchmark.get_summary((i % 2) == 0);
        STUTTO_ASSERT(std::isfinite(sc.periodic_trend.interval_sec));
        STUTTO_ASSERT(std::isfinite(sc.periodic_trend.jitter_sec));
        STUTTO_ASSERT(std::isfinite(sc.periodic_trend.confidence));
    }
    stop.store(true, std::memory_order_relaxed);
    producer.join();
    std::cout << "[TEST 42] PASSED\n";
}

static void test_phase4_benchmark_epoch_and_mode_floors() {
    std::cout << "[TEST] Phase 4 SessionBenchmark: >262144 retention, post-reset freeze, PID pause filter, mode floors...\n";
    using stuttometer::SessionBenchmark;
    using stuttometer::PacingProfile;
    using stuttometer::FrameTriggerMode;
    using stuttometer::BindingFloorSource;
    using stuttometer::PAUSE_CEILING_MS;
    const uint64_t qpc_freq = 10'000'000ULL;

    // 1. M-8: >262,144 frames retains exact total_frames and early max_frametime_ms
    {
        SessionBenchmark bm(qpc_freq);
        bm.retarget(1000);
        // First frame is a huge spike that will be overwritten in the ring
        bm.ingest_frame(1000, 123.456, 1000);
        constexpr uint64_t kExtra = SessionBenchmark::RING_CAPACITY + 50;
        for (uint64_t i = 0; i < kExtra; ++i) {
            bm.ingest_frame(1000, 8.0, 2000 + i * 80000ULL);
        }
        auto s = bm.get_summary(false);
        STUTTO_ASSERT(s.total_frames == kExtra + 1);
        STUTTO_ASSERT(std::abs(s.frametimes.max_frametime_ms - 123.456) < 0.01);
    }

    // 2. M-10: freeze_duration() on post-reset empty epoch does not latch stale end tick
    {
        SessionBenchmark bm(qpc_freq);
        bm.retarget(1000);
        bm.ingest_frame(1000, 10.0, 1000);
        bm.reset();
        bm.freeze_duration(); // empty epoch: must be a no-op
        auto s_empty = bm.get_summary(false);
        STUTTO_ASSERT(s_empty.duration_ms == 0.0);
        STUTTO_ASSERT(s_empty.total_frames == 0);
    }

    // 3. L-7: dropped_pause_frames_ ignores unrelated PIDs
    {
        SessionBenchmark bm(qpc_freq);
        bm.retarget(1000);
        bm.ingest_frame(9999, PAUSE_CEILING_MS + 500.0, 1000); // wrong PID
        STUTTO_ASSERT(bm.get_summary(false).dropped_pause_frames == 0);
        bm.ingest_frame(1000, PAUSE_CEILING_MS + 500.0, 2000); // target PID
        STUTTO_ASSERT(bm.get_summary(false).dropped_pause_frames == 1);
    }

    // 4. M-9: STATIC_ONLY / DYNAMIC_ONLY / HYBRID (lifted) cadence floor parity
    {
        SessionBenchmark bm(qpc_freq);
        bm.retarget(1000);
        for (int i = 0; i < 16; ++i) {
            bm.ingest_frame(1000, 7.246, 1000 + static_cast<uint64_t>(i) * 72460ULL); // ~138 FPS
        }
        // 144 Hz vblank (~6.944ms) -> effective static threshold ~7.444ms < calculate_effective_static_threshold(7.246) (~7.746ms)
        bm.set_pacing_context(PacingProfile::AUTO_ADAPTIVE, 6.944, 2.0, 4.0, FrameTriggerMode::HYBRID);
        auto s_hyb = bm.get_summary(false);
        STUTTO_ASSERT(s_hyb.binding_floor_source == BindingFloorSource::DYNAMIC);

        bm.set_pacing_context(PacingProfile::AUTO_ADAPTIVE, 6.944, 2.0, 4.0, FrameTriggerMode::DYNAMIC_ONLY);
        auto s_dyn = bm.get_summary(false);
        STUTTO_ASSERT(s_dyn.binding_floor_source == BindingFloorSource::DYNAMIC);

        bm.set_pacing_context(PacingProfile::AUTO_ADAPTIVE, 6.944, 2.0, 4.0, FrameTriggerMode::STATIC_ONLY);
        auto s_stat = bm.get_summary(false);
        STUTTO_ASSERT(s_stat.binding_floor_source == BindingFloorSource::STATIC);

        // Borderline 59.9 FPS (16.695ms) @ 60 Hz (16.67ms) in HYBRID mode must stay STATIC (parity with evaluate_frame_pacing epsilon)
        SessionBenchmark bm60(qpc_freq);
        bm60.retarget(1000);
        for (int i = 0; i < 16; ++i) {
            bm60.ingest_frame(1000, 16.695, 1000 + static_cast<uint64_t>(i) * 166950ULL);
        }
        bm60.set_pacing_context(PacingProfile::AUTO_ADAPTIVE, 16.67, 2.0, 4.0, FrameTriggerMode::HYBRID);
        auto s_60_hyb = bm60.get_summary(false);
        STUTTO_ASSERT(s_60_hyb.binding_floor_source == BindingFloorSource::STATIC);
    }

    std::cout << "  -> Phase 4 SessionBenchmark regression tests PASSED.\n";
}

static void test_unfocused_frame_isolation_and_fallbacks() {
    using namespace stuttometer;
    std::cout << "[TEST 44] Unfocused / Alt-Tab Frame Isolation & Fallbacks (Issue #5)...\n";
    const uint64_t qpc_freq = 10'000'000ULL;

    // 1. Focused gameplay (1200 x 6.8 ms, clears 1000-frame 0.1% guard) + trailing unfocused 20 FPS burst (60 x 50.0 ms)
    {
        SessionBenchmark bm(qpc_freq);
        bm.retarget(2000);
        bm.set_target_foreground(true, true);
        bm.update_pacing_telemetry(6.8, 2.0, 4.0);

        uint64_t ts = 10'000ULL;
        for (int i = 0; i < 1200; ++i) {
            bm.ingest_frame(2000, 6.8, ts);
            ts += 68'000ULL;
        }

        // User alt-tabs out to click Stop: game throttles to 20 FPS (50.0 ms)
        bm.set_target_foreground(false, true);
        bm.update_pacing_telemetry(50.0, 2.0, 4.0); // Must be ignored while unfocused after ever-focused
        for (int i = 0; i < 60; ++i) {
            bm.ingest_frame(2000, 50.0, ts);
            ts += 500'000ULL;
        }

        auto s = bm.get_summary(false);
        STUTTO_ASSERT(s.total_frames == 1200);
        STUTTO_ASSERT(s.unfocused_frames_excluded == 60);
        STUTTO_ASSERT(std::abs(s.frametimes.avg_fps - (1000.0 / 6.8)) < 0.2);
        STUTTO_ASSERT(std::abs(s.frametimes.low_1pct_fps - (1000.0 / 6.8)) < 0.2);
        STUTTO_ASSERT(std::abs(s.frametimes.low_01pct_fps - (1000.0 / 6.8)) < 0.2);
        STUTTO_ASSERT(std::abs(s.frametimes.max_frametime_ms - 6.8) < 0.05);
        STUTTO_ASSERT(std::abs(s.rolling_baseline_ms - 6.8) < 0.05);

        auto j = nlohmann::json::parse(s.to_json());
        STUTTO_ASSERT(j["schema_version"] == "1.5");
        STUTTO_ASSERT(j["unfocused_frames_excluded"] == 60);

        const std::string md = s.to_markdown();
        STUTTO_ASSERT(md.find("Unfocused Excluded") != std::string::npos);
        STUTTO_ASSERT(md.find("60 frames") != std::string::npos);
    }

    // 2. Never-focused fallback (>64 frames across two regimes proves chronological std::reverse)
    {
        SessionBenchmark bm(qpc_freq);
        bm.retarget(3000);
        bm.set_target_foreground(false, true);

        uint64_t ts = 10'000ULL;
        bm.ingest_frame(3000, 85.0, ts);
        ts += 850'000ULL;
        for (int i = 0; i < 63; ++i) {
            bm.ingest_frame(3000, 50.0, ts);
            ts += 500'000ULL;
        }
        for (int i = 0; i < 64; ++i) {
            bm.ingest_frame(3000, 10.0, ts);
            ts += 100'000ULL;
        }

        auto s = bm.get_summary(false);
        STUTTO_ASSERT(s.total_frames == 128);
        STUTTO_ASSERT(s.unfocused_frames_excluded == 0);
        STUTTO_ASSERT(std::abs(s.rolling_baseline_ms - 10.0) < 0.1);
        STUTTO_ASSERT(std::abs(s.frametimes.max_frametime_ms - 85.0) < 0.05);

        // Live telemetry must still be accepted while never focused
        bm.update_pacing_telemetry(11.5, 2.0, 4.0);
        auto s_live = bm.get_summary(false);
        STUTTO_ASSERT(std::abs(s_live.rolling_baseline_ms - 11.5) < 0.05);
    }

    // 3. Monitor-All immunity (target_pid == 0) + reset() clears foreground latch (non-vacuous)
    {
        SessionBenchmark bm(qpc_freq);
        bm.retarget(0);
        bm.set_target_foreground(false, false); // Simulates notify_gui_activated() in Monitor-All
        for (int i = 0; i < 30; ++i) {
            bm.ingest_frame(4000, 10.0, 10'000ULL + static_cast<uint64_t>(i) * 100'000ULL);
        }
        auto s = bm.get_summary(false);
        STUTTO_ASSERT(s.total_frames == 30);
        STUTTO_ASSERT(s.unfocused_frames_excluded == 0);
        STUTTO_ASSERT(std::abs(s.frametimes.avg_fps - 100.0) < 0.2);

        // Reset clears foreground latch for a new targeted epoch
        bm.retarget(5000);
        bm.set_target_foreground(true, true);
        bm.update_pacing_telemetry(8.0, 2.0, 4.0);
        bm.set_target_foreground(false, true);
        bm.reset();

        bm.set_target_foreground(false, false);
        bm.update_pacing_telemetry(12.0, 2.0, 4.0); // Accepted only if target_ever_focused_ was cleared
        STUTTO_ASSERT(std::abs(bm.get_summary(false).rolling_baseline_ms - 12.0) < 0.05);

        bm.set_target_foreground(true, true);
        bm.ingest_frame(5000, 12.0, 50'000ULL);
        bm.set_target_foreground(false, false);
        bm.ingest_frame(5000, 50.0, 550'000ULL);
        auto s_after = bm.get_summary(false);
        STUTTO_ASSERT(s_after.total_frames == 1);
        STUTTO_ASSERT(s_after.unfocused_frames_excluded == 1);
        STUTTO_ASSERT(std::abs(s_after.frametimes.max_frametime_ms - 12.0) < 0.05);
        STUTTO_ASSERT(std::abs(s_after.rolling_baseline_ms - 12.0) < 0.05);
    }

    std::cout << "  -> Unfocused / Alt-Tab frame isolation & fallbacks PASSED.\n";
}

static void test_unfocused_ring_wraparound_isolation() {
    using namespace stuttometer;
    std::cout << "[TEST 45] Ring-Wraparound Focused Peak & Unfocused Flood Isolation (Critical #1)...\n";
    const uint64_t qpc_freq = 10'000'000ULL;

    // (a) Focused peak evicted by > RING_CAPACITY focused frames while larger unfocused frames occur
    {
        SessionBenchmark bm(qpc_freq);
        bm.retarget(6000);
        bm.set_target_foreground(true, true);
        bm.ingest_frame(6000, 95.0, 10'000ULL);

        bm.set_target_foreground(false, true);
        for (int i = 0; i < 10; ++i) {
            bm.ingest_frame(6000, 150.0, 1'000'000ULL + static_cast<uint64_t>(i) * 1'500'000ULL);
        }

        bm.set_target_foreground(true, true);
        const uint64_t flood = SessionBenchmark::RING_CAPACITY + 64;
        for (uint64_t i = 0; i < flood; ++i) {
            bm.ingest_frame(6000, 8.0, 20'000'000ULL + i * 80'000ULL);
        }

        auto s = bm.get_summary(false);
        STUTTO_ASSERT(s.total_frames == flood + 1);
        STUTTO_ASSERT(s.unfocused_frames_excluded == 10);
        STUTTO_ASSERT(std::abs(s.frametimes.max_frametime_ms - 95.0) < 0.05);
    }

    // (b) Focused frames followed by > RING_CAPACITY unfocused frames must NEVER evict focused ring slots
    {
        SessionBenchmark bm(qpc_freq);
        bm.retarget(6001);
        bm.set_target_foreground(true, true);
        for (uint64_t i = 0; i < 1200; ++i) {
            bm.ingest_frame(6001, 6.8, 10'000ULL + i * 68'000ULL);
        }

        bm.set_target_foreground(false, true);
        constexpr uint64_t UNFOCUSED_FLOOD = 262'200ULL;
        for (uint64_t i = 0; i < UNFOCUSED_FLOOD; ++i) {
            bm.ingest_frame(6001, 50.0, 100'000'000ULL + i * 500'000ULL);
        }

        auto s = bm.get_summary(false);
        STUTTO_ASSERT(s.total_frames == 1200);
        STUTTO_ASSERT(s.unfocused_frames_excluded == UNFOCUSED_FLOOD);
        STUTTO_ASSERT(std::abs(s.frametimes.avg_fps - (1000.0 / 6.8)) < 0.2);
        STUTTO_ASSERT(std::abs(s.frametimes.low_1pct_fps - (1000.0 / 6.8)) < 0.2);
        STUTTO_ASSERT(std::abs(s.frametimes.low_01pct_fps - (1000.0 / 6.8)) < 0.2);
        STUTTO_ASSERT(std::abs(s.frametimes.max_frametime_ms - 6.8) < 0.05);
    }

    std::cout << "  -> Ring-wraparound isolation PASSED.\n";
}

static void test_foreground_refocus_latch_and_expected_pid() {
    using namespace stuttometer;
    std::cout << "[TEST 46] Focus->Unfocus->Refocus, Latch Preservation & expected_pid Guard...\n";
    const uint64_t qpc_freq = 10'000'000ULL;

    // 1. Focus -> Unfocus -> Refocus + to_markdown() omission when unfocused_frames_excluded == 0
    {
        SessionBenchmark bm(qpc_freq);
        bm.retarget(7000);
        bm.set_target_foreground(true, true);
        bm.update_pacing_telemetry(8.0, 2.0, 4.0);
        for (uint64_t i = 0; i < 600; ++i) {
            bm.ingest_frame(7000, 8.0, 10'000ULL + i * 80'000ULL);
        }
        auto s_clean = bm.get_summary(false);
        STUTTO_ASSERT(s_clean.unfocused_frames_excluded == 0);
        const std::string md_clean = s_clean.to_markdown();
        STUTTO_ASSERT(md_clean.find("Unfocused Excluded") == std::string::npos);
        STUTTO_ASSERT(md_clean.find("\xE2\x80\x94") == std::string::npos);

        bm.set_target_foreground(false, true);
        bm.update_pacing_telemetry(50.0, 2.0, 4.0);
        for (uint64_t i = 0; i < 100; ++i) {
            bm.ingest_frame(7000, 50.0, 60'000'000ULL + i * 500'000ULL);
        }

        bm.set_target_foreground(true, true);
        bm.update_pacing_telemetry(8.0, 2.0, 4.0);
        for (uint64_t i = 0; i < 600; ++i) {
            bm.ingest_frame(7000, 8.0, 120'000'000ULL + i * 80'000ULL);
        }

        auto s = bm.get_summary(false);
        STUTTO_ASSERT(s.total_frames == 1200);
        STUTTO_ASSERT(s.unfocused_frames_excluded == 100);
        STUTTO_ASSERT(std::abs(s.frametimes.avg_fps - 125.0) < 0.2);
        STUTTO_ASSERT(std::abs(s.frametimes.low_1pct_fps - 125.0) < 0.2);
        STUTTO_ASSERT(std::abs(s.frametimes.low_01pct_fps - 125.0) < 0.2);
        STUTTO_ASSERT(std::abs(s.frametimes.max_frametime_ms - 8.0) < 0.05);
        STUTTO_ASSERT(std::abs(s.rolling_baseline_ms - 8.0) < 0.05);
    }

    // 2. set_target_foreground(true, false) does not latch target_ever_focused_
    {
        SessionBenchmark bm(qpc_freq);
        bm.retarget(7001);
        bm.set_target_foreground(true, false);
        bm.set_target_foreground(false, true);
        bm.update_pacing_telemetry(14.0, 2.0, 4.0);
        for (uint64_t i = 0; i < 50; ++i) {
            bm.ingest_frame(7001, 14.0, 10'000ULL + i * 140'000ULL);
        }
        auto s = bm.get_summary(false);
        STUTTO_ASSERT(s.total_frames == 50);
        STUTTO_ASSERT(s.unfocused_frames_excluded == 0);
        STUTTO_ASSERT(std::abs(s.rolling_baseline_ms - 14.0) < 0.05);

        bm.set_target_foreground(true, true);
        bm.set_target_foreground(false, false);
        bm.update_pacing_telemetry(40.0, 2.0, 4.0); // Rejected after latch
        STUTTO_ASSERT(std::abs(bm.get_summary(false).rolling_baseline_ms - 14.0) < 0.05);
    }

    // 3. expected_pid mismatch rejection
    {
        SessionBenchmark bm(qpc_freq);
        bm.retarget(7002);
        bm.set_target_foreground(true, true, 7002);
        bm.set_target_foreground(false, true, 9999); // Mismatched -> ignored
        for (uint64_t i = 0; i < 20; ++i) {
            bm.ingest_frame(7002, 10.0, 10'000ULL + i * 100'000ULL);
        }
        STUTTO_ASSERT(bm.get_summary(false).total_frames == 20);
        STUTTO_ASSERT(bm.get_summary(false).unfocused_frames_excluded == 0);

        bm.set_target_foreground(false, true, 7002);
        bm.set_target_foreground(true, true, 9999); // Mismatched -> ignored
        for (uint64_t i = 0; i < 5; ++i) {
            bm.ingest_frame(7002, 50.0, 3'000'000ULL + i * 500'000ULL);
        }
        STUTTO_ASSERT(bm.get_summary(false).total_frames == 20);
        STUTTO_ASSERT(bm.get_summary(false).unfocused_frames_excluded == 5);

        bm.set_target_foreground(true, true, 0); // Wildcard -> accepted
        for (uint64_t i = 0; i < 5; ++i) {
            bm.ingest_frame(7002, 10.0, 6'000'000ULL + i * 100'000ULL);
        }
        STUTTO_ASSERT(bm.get_summary(false).total_frames == 25);
        STUTTO_ASSERT(bm.get_summary(false).unfocused_frames_excluded == 5);
    }

    std::cout << "  -> Focus->unfocus->refocus, latch & expected_pid guard PASSED.\n";
}

static void test_foreground_concurrency_stress() {
    using namespace stuttometer;
    std::cout << "[TEST 47] Multi-Threaded Foreground/Reset Concurrency Stress...\n";
    const uint64_t qpc_freq = 10'000'000ULL;
    SessionBenchmark bm(qpc_freq);
    bm.retarget(8000);

    std::atomic<bool> done{false};
    std::atomic<bool> failed{false};

    std::thread producer([&]() {
        for (uint64_t i = 0; i < 20000; ++i) {
            bm.ingest_frame(8000, (i & 1) ? 25.0 : 8.0, 10'000ULL + i * 80'000ULL);
            if ((i % 64) == 0) {
                bm.update_pacing_telemetry(8.0, 2.0, 4.0);
            }
        }
        done.store(true, std::memory_order_release);
    });

    std::thread toggler([&]() {
        uint64_t step = 0;
        while (!done.load(std::memory_order_acquire)) {
            switch (step++ % 3) {
                case 0: bm.set_target_foreground(true, true, 8000); break;
                case 1: bm.set_target_foreground(false, false, 8000); break;
                case 2: bm.set_target_foreground(false, true, 9999); break;
            }
            std::this_thread::yield();
        }
    });

    std::thread reader([&]() {
        while (!done.load(std::memory_order_acquire)) {
            auto s = bm.get_summary(false);
            if (!std::isfinite(s.frametimes.avg_fps) ||
                !std::isfinite(s.frametimes.low_1pct_fps) ||
                !std::isfinite(s.frametimes.low_01pct_fps) ||
                !std::isfinite(s.frametimes.max_frametime_ms) ||
                !std::isfinite(s.rolling_baseline_ms) ||
                s.frametimes.avg_fps < 0.0 ||
                s.frametimes.max_frametime_ms < 0.0 ||
                s.total_frames > 20000 ||
                s.unfocused_frames_excluded > 20000) {
                failed.store(true, std::memory_order_release);
                break;
            }
            std::this_thread::yield();
        }
    });

    std::thread resetter([&]() {
        for (int i = 0; i < 15 && !done.load(std::memory_order_acquire); ++i) {
            bm.reset();
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    });

    producer.join();
    toggler.join();
    reader.join();
    resetter.join();
    STUTTO_ASSERT(!failed.load());

    bm.reset();
    bm.set_target_foreground(true, true, 8000);
    for (uint64_t i = 0; i < 10; ++i) {
        bm.ingest_frame(8000, 10.0, 10'000ULL + i * 100'000ULL);
    }
    bm.set_target_foreground(false, false, 8000);
    for (uint64_t i = 0; i < 5; ++i) {
        bm.ingest_frame(8000, 50.0, 2'000'000ULL + i * 500'000ULL);
    }
    auto s_final = bm.get_summary(false);
    STUTTO_ASSERT(s_final.total_frames == 10);
    STUTTO_ASSERT(s_final.unfocused_frames_excluded == 5);
    STUTTO_ASSERT(std::abs(s_final.frametimes.max_frametime_ms - 10.0) < 0.05);

    std::cout << "  -> Multi-threaded foreground/reset stress PASSED.\n";
}

static void test_phase7_monitor_all_cadence_and_validation() {
    std::cout << "[TEST] Phase 7 SessionBenchmark: Monitor-All cadence gating, NaN/0 telemetry & subnormal guard (A-48)...\n";
    const uint64_t qpc_freq = 10'000'000ULL;

    // 1. Monitor-All mode (target_pid == 0) must keep cadence State 3 (NONE) even with >= 16 frames
    {
        stuttometer::SessionBenchmark bench(qpc_freq);
        bench.retarget(0);
        uint64_t ts = 10'000'000ULL;
        for (int i = 0; i < 32; ++i) {
            bench.ingest_frame(1234, 16.67, ts);
            ts += 166700ULL;
        }
        bench.update_pacing_telemetry(16.67, 2.0, 4.0);
        const auto s = bench.get_summary();
        STUTTO_ASSERT(s.is_monitor_all);
        STUTTO_ASSERT(s.binding_floor_source == stuttometer::BindingFloorSource::NONE);
        STUTTO_ASSERT(s.rolling_baseline_ms == 0.0);
    }

    // 2. NaN / 0 telemetry rejected; subnormal 1e-307 frame rejected
    {
        stuttometer::SessionBenchmark bench(qpc_freq);
        bench.retarget(2000);
        bench.update_pacing_telemetry(10.0, 2.0, 4.0);
        bench.update_pacing_telemetry(std::numeric_limits<double>::quiet_NaN(), 2.0, 4.0);
        bench.update_pacing_telemetry(0.0, 2.0, 4.0);
        bench.ingest_frame(2000, 1e-307, 10'000'000ULL);
        const auto s = bench.get_summary();
        STUTTO_ASSERT(s.total_frames == 0);
        STUTTO_ASSERT(std::abs(s.rolling_baseline_ms - 10.0) < 1e-9);
    }

    // 3. Epoch-tagged minor_stutters_ and dropped_pause_frames_ isolate across retarget() (A-48)
    {
        stuttometer::SessionBenchmark bench(qpc_freq);
        bench.retarget(3000);
        bench.ingest_frame(3000, 5000.0, 10'000'000ULL); // >= PAUSE_CEILING_MS
        bench.ingest_filtered_event(3000, 12.0, stuttometer::TriggerReason::STATIC_THRESHOLD);
        const auto s1 = bench.get_summary();
        STUTTO_ASSERT(s1.dropped_pause_frames == 1);
        STUTTO_ASSERT(s1.minor_stutters == 1);

        bench.retarget(4000);
        const auto s2 = bench.get_summary();
        STUTTO_ASSERT(s2.dropped_pause_frames == 0);
        STUTTO_ASSERT(s2.minor_stutters == 0);
    }

    std::cout << "  -> Phase 7 SessionBenchmark tests PASSED.\n";
}

int main() {
    try {
        test_glass_smooth();
        test_phase7_monitor_all_cadence_and_validation();
        test_micro_stutter_percentiles();
        test_small_sample_guard();
        test_pause_alt_tab_ceiling();
        test_non_positive_duration_guard();
        test_attribution_aggregation();
        test_top_5_truncation();
        test_target_pid_filtering_and_epoch();
        test_reset_and_clean_restart();
        test_pii_redaction();
        test_concurrency_stress();
        test_trigger_engine_canonical_routing();
        test_serialization_and_tag_stats();
        test_cadence_state3_warmup_and_redaction();
        test_cadence_integrated_pipeline();
        test_cadence_standalone_fallback_state2();
        test_cadence_custom_context_and_session_stop();
        test_audio_glitch_separation();
        test_pause_ceiling_2s_boundary();
        test_standalone_fallback_denominator_invariant();
        test_top_5_boundary_six_hypotheses();
        test_schema_1_4_dual_counters_and_filtering();
        test_judder_filtered_event_stall_exclusion();
        test_suppressed_transitions_accounting();
        test_freeze_duration_and_reset();
        test_stall_pct_denominator_includes_normal_reports();
        test_benchmark_summary_invalid_utf8_to_json();
        test_non_finite_and_overflow_guards();
        test_periodic_clean_with_jitter_and_serialization();
        test_periodic_missing_cycles();
        test_periodic_harmonic_disambiguation();
        test_periodic_cooldown_storm_rejected();
        test_periodic_random_noise_no_false_positive();
        test_periodic_edge_cases_and_filtering();
        test_periodic_competing_patterns();
        test_periodic_lifecycle_fifo_and_redaction();
        test_periodic_small_even_count_jitter();
        test_periodic_long_period_amid_short_noise();
        test_periodic_harmonic_descent_high_multiple();
        test_periodic_multi_seed_random_and_cooldown_fpr();
        test_periodic_period_boundaries_and_extreme_qpc();
        test_periodic_cache_invalidation_and_concurrency();
        test_phase4_benchmark_epoch_and_mode_floors();
        test_unfocused_frame_isolation_and_fallbacks();
        test_unfocused_ring_wraparound_isolation();
        test_foreground_refocus_latch_and_expected_pid();
        test_foreground_concurrency_stress();

        // Phase 9 (B-02 / FG-13): detected_fg_multiplier JSON & Markdown observability
        {
            std::cout << "[TEST] Verifying Phase 9 detected_fg_multiplier serialization...\n";
            stuttometer::SessionBenchmark bench(10000000ULL);
            bench.retarget(7777);
            for (int i = 0; i < 10; ++i) {
                bench.ingest_frame(7777, 12.7, 1000000ULL + i * 127000ULL);
            }
            bench.update_pacing_telemetry(12.7, 2.0, 4.0, 2);
            auto summary = bench.get_summary(false);
            STUTTO_ASSERT(summary.detected_fg_multiplier == 2);
            const auto j = nlohmann::json::parse(summary.to_json());
            STUTTO_ASSERT(j["presentation_cadence"]["detected_fg_multiplier"] == 2);
            const std::string md = summary.to_markdown();
            STUTTO_ASSERT(md.find("Detected 2x burst cadence") != std::string::npos);
            std::cout << "  -> Phase 9 detected_fg_multiplier serialization PASSED.\n";
        }

        // Phase R2 (#7a): FG lock-in (7 -> 8) judder flush must NOT feed judder span as a single frame duration
        {
            std::cout << "[TEST] Phase R2 (#7a): FG lock-in judder flush does not corrupt SessionBenchmark max_frametime_ms...\n";
            const uint64_t qpc_freq = 10000000ULL;
            stuttometer::TriggerConfig tcfg{};
            tcfg.target_pid = 8888;
            tcfg.frame_trigger_mode = stuttometer::FrameTriggerMode::HYBRID;
            tcfg.enable_judder_detection = true;
            tcfg.judder_min_alternations = 3;
            tcfg.min_report_severity = stuttometer::ReportSeverity::ALL;
            tcfg.present_threshold_ms = 50.0;
            stuttometer::TriggerEngine engine(tcfg, qpc_freq);
            stuttometer::SessionBenchmark bench(qpc_freq);
            bench.retarget(8888);
            engine.set_benchmark_sink(&bench);
            engine.set_target_foreground(true, true, 8888);
            bench.set_target_foreground(true, true, 8888);

            // Seed 16 clean frames + 7 FG tuples (conf == 7) + qualified open judder episode (span = 600 ms)
            stuttometer::RollingFrameStats stats{};
            stuttometer::reset_frame_stats(stats, 0);
            uint64_t qpc = 10000000ULL;
            for (int i = 0; i < 16; ++i) {
                qpc += stuttometer::ms_to_qpc_delta(12.5, qpc_freq);
                stuttometer::push_clean_frame(stats, 12500, qpc, 0.35);
            }
            stuttometer::fg_set_state(stats, 2, 7);
            stats.fg_tuple_ema_10us = stuttometer::fg_ms_to_10us_sat(25.0);
            stats.judder_episode_active = 1;
            stats.judder_episode_alternations = 5;
            stats.judder_episode_max_swing_q100 = 55;
            stats.judder_episode_start_qpc = qpc - stuttometer::ms_to_qpc_delta(600.0, qpc_freq);
            stats.judder_episode_last_alt_qpc = qpc;
            engine.inject_pacing_stats_for_test(1ULL, stats);

            // 8th FG tuple (0.5 + 24.5 ms -> 12.5 ms effective) transitions conf 7 -> 8 and flushes the 600 ms judder episode
            qpc += stuttometer::ms_to_qpc_delta(0.5, qpc_freq);
            (void)engine.on_dxgi_present(8888, 1, 0.5, qpc, 1ULL, 0);
            qpc += stuttometer::ms_to_qpc_delta(24.5, qpc_freq);
            (void)engine.on_dxgi_present(8888, 1, 24.5, qpc, 1ULL, 0);

            const auto s = bench.get_summary(false);
            STUTTO_ASSERT(s.total_frames == 2);
            STUTTO_ASSERT(s.frametimes.max_frametime_ms > 0.0 && s.frametimes.max_frametime_ms < 20.0);
            std::cout << "  -> FG lock-in judder flush SessionBenchmark protection PASSED.\n";
        }

        // Phase R2 (#11): HIGH_REFRESH (1.42x) native-refresh trigger must NOT be demoted to minor_stutters
        {
            std::cout << "[TEST] Phase R2 (#11): HIGH_REFRESH configured_warn_ratio parity in SessionBenchmark...\n";
            stuttometer::SessionBenchmark bench(10000000ULL);
            bench.retarget(9999);
            bench.set_pacing_context(
                stuttometer::PacingProfile::HIGH_REFRESH,
                5.0,
                stuttometer::HIGH_REFRESH_SPIKE_MULTIPLIER,
                stuttometer::HIGH_REFRESH_MIN_DELTA_MS,
                stuttometer::FrameTriggerMode::HYBRID);

            stuttometer::DiagnosticReport rep{};
            rep.hardware_vblank_ms = 5.0; // 200 Hz
            rep.present_threshold_ms = 5.0;
            rep.configured_warn_ratio = stuttometer::HIGH_REFRESH_SPIKE_MULTIPLIER; // 1.4x
            rep.trigger.source = stuttometer::TriggerSource::DXGI_PRESENT_STUTTER;
            rep.trigger.reason = stuttometer::TriggerReason::RELATIVE_SPIKE;
            rep.trigger.target_pid = 9999;
            rep.trigger.baseline_avg_ms = 5.0;
            rep.trigger.duration_ms = 7.1; // 1.42x (>= 1.4x, < 1.5x default floor)
            rep.trigger.spike_ratio = 1.42;
            rep.attribution = stuttometer::AttributionTag::GAME_ENGINE;

            bench.ingest_report(rep);
            const auto s = bench.get_summary(false);
            STUTTO_ASSERT(s.stutters_detected == 1);
            STUTTO_ASSERT(s.minor_stutters == 0);
            std::cout << "  -> HIGH_REFRESH configured_warn_ratio parity PASSED.\n";
        }

        {
            std::cout << "[TEST] Audit Finding 3 & 6b: minor_stall_us_ epoch isolation, saturation & fg_state_...\n";
            // 1. Saturation / underflow guard on huge finite durations (1e20 ms)
            {
                stuttometer::SessionBenchmark bench(10000000ULL);
                bench.retarget(7001);
                bench.ingest_filtered_event(7001, 1e20, stuttometer::TriggerReason::RELATIVE_SPIKE);
                const auto s1 = bench.get_summary(false);
                constexpr double kMaxMinorStallMs = static_cast<double>((1ULL << 44) - 1ULL) / 1000.0;
                STUTTO_ASSERT(s1.minor_stutters == 1);
                STUTTO_ASSERT(std::abs(s1.minor_stall_ms - kMaxMinorStallMs) < 1.0);

                bench.reset();
                const auto s2 = bench.get_summary(false);
                STUTTO_ASSERT(s2.minor_stutters == 0);
                STUTTO_ASSERT(s2.minor_stall_ms == 0.0);
            }

            // 2. Concurrent ingest_filtered_event() vs reset()/retarget(): no cross-epoch leak
            {
                stuttometer::SessionBenchmark bench(10000000ULL);
                bench.retarget(7002);
                std::atomic<bool> stop{false};
                std::thread writer([&]() {
                    while (!stop.load(std::memory_order_relaxed)) {
                        bench.ingest_filtered_event(7002, 25.0, stuttometer::TriggerReason::RELATIVE_SPIKE);
                    }
                });
                for (int i = 0; i < 40; ++i) {
                    bench.retarget((i % 2 == 0) ? 7003 : 7002);
                    const auto s = bench.get_summary(false);
                    if (s.minor_stutters == 0) {
                        STUTTO_ASSERT(s.minor_stall_ms == 0.0);
                    }
                }
                stop.store(true, std::memory_order_relaxed);
                writer.join();

                // After quiescence + retarget to a fresh PID with zero events, both MUST be 0
                bench.retarget(7004);
                const auto s_clean = bench.get_summary(false);
                STUTTO_ASSERT(s_clean.minor_stutters == 0);
                STUTTO_ASSERT(s_clean.minor_stall_ms == 0.0);
            }

            // 3. set_target_foreground(true, true, old_pid) racing against retarget(new_pid)
            {
                stuttometer::SessionBenchmark bench(10000000ULL);
                bench.retarget(8001);
                bench.set_target_foreground(true, true, 8001);
                // Retarget resets fg_state_ to (next_epoch, is_fg=true, ever_focused=false)
                bench.retarget(8002);
                // Stale call for old PID must be ignored
                bench.set_target_foreground(true, true, 8001);
                // Dropping foreground before 8002 was ever focused must NOT suppress filtered events
                bench.set_target_foreground(false, false, 8002);
                bench.ingest_filtered_event(8002, 12.0, stuttometer::TriggerReason::RELATIVE_SPIKE);
                const auto s = bench.get_summary(false);
                STUTTO_ASSERT(s.minor_stutters == 1);
                STUTTO_ASSERT(std::abs(s.minor_stall_ms - 12.0) < 0.01);
            }
            std::cout << "  -> minor_stall_us_ epoch isolation, saturation & fg_state_ PASSED.\n";
        }

        // Regression (Fix 9): Alt-tab refocus transition frame discarded by TriggerEngine must NOT
        // be ingested into SessionBenchmark as a focused frame.
        {
            std::cout << "[TEST] Regression (Fix 9): Refocus-discarded frame excluded from SessionBenchmark...\n";
            const uint64_t qpc_freq = 10000000ULL;
            constexpr uint32_t PID = 9050;
            constexpr uint32_t TID = 9051;
            stuttometer::TriggerConfig cfg{};
            cfg.target_pid = PID;
            cfg.frame_trigger_mode = stuttometer::FrameTriggerMode::HYBRID;
            stuttometer::TriggerEngine engine(cfg, qpc_freq);
            stuttometer::SessionBenchmark bench(qpc_freq);
            bench.retarget(PID);
            engine.set_benchmark_sink(&bench);

            uint64_t qpc = 10ULL * qpc_freq;
            for (int i = 0; i < 20; ++i) {
                qpc += stuttometer::ms_to_qpc_delta(16.67, qpc_freq);
                engine.on_dxgi_present(PID, TID, 16.67, qpc, 0xABC123ULL, 0);
            }
            bench.set_target_foreground(false, true, PID);
            engine.set_target_foreground(false);
            bench.set_target_foreground(true, true, PID);
            engine.set_target_foreground(true);

            // First post-refocus frame incurs a 300ms hitch -> discarded by TriggerEngine AND SessionBenchmark
            qpc += stuttometer::ms_to_qpc_delta(300.0, qpc_freq);
            STUTTO_ASSERT(!engine.on_dxgi_present(PID, TID, 300.0, qpc, 0xABC123ULL, 0));

            const auto s = bench.get_summary(false);
            STUTTO_ASSERT(s.total_frames == 20);
            STUTTO_ASSERT(s.frametimes.max_frametime_ms < 25.0);
            std::cout << "  -> Refocus-discarded frame excluded from SessionBenchmark PASSED.\n";
        }

        {
            std::cout << "[TEST] CaptureMode transitions, redaction, reset/freeze preservation & manual struct compat...\n";
            using stuttometer::CaptureMode;
            constexpr uint64_t qpc_freq = 10000000ULL;
            stuttometer::SessionBenchmark bench(qpc_freq);

            // 1. Default constructed SessionBenchmark -> monitor_all
            {
                const auto s = bench.get_summary(false);
                STUTTO_ASSERT(s.capture_mode == CaptureMode::MONITOR_ALL);
                STUTTO_ASSERT(s.is_monitor_all);
                const auto j = nlohmann::json::parse(s.to_json());
                STUTTO_ASSERT(j["schema_version"] == "1.5");
                STUTTO_ASSERT(j["capture_mode"] == "monitor_all");
                const std::string md = s.to_markdown();
                STUTTO_ASSERT(md.find("**Capture Mode:** Monitor-All") != std::string::npos);
            }

            // 2. retarget(0, WAITING_FOR_PROCESS) -> waiting_for_process; reset() preserves it
            bench.retarget(0, CaptureMode::WAITING_FOR_PROCESS);
            {
                const auto s = bench.get_summary(false);
                STUTTO_ASSERT(s.capture_mode == CaptureMode::WAITING_FOR_PROCESS);
                const auto j = nlohmann::json::parse(s.to_json());
                STUTTO_ASSERT(j["capture_mode"] == "waiting_for_process");
                const std::string md = s.to_markdown();
                STUTTO_ASSERT(md.find("**Capture Mode:** Waiting for Process") != std::string::npos);
                STUTTO_ASSERT(md.find("Waiting for target process to launch") != std::string::npos);
            }
            bench.reset();
            {
                const auto s = bench.get_summary(false);
                STUTTO_ASSERT(s.capture_mode == CaptureMode::WAITING_FOR_PROCESS);
            }

            // 3. retarget(1234) -> targeted; freeze_duration() preserves it; redaction with 0 frames keeps targeted
            bench.retarget(1234);
            bench.freeze_duration();
            {
                const auto s_raw = bench.get_summary(false);
                STUTTO_ASSERT(s_raw.capture_mode == CaptureMode::TARGETED);
                STUTTO_ASSERT(s_raw.target_pid == 1234);
                const auto s_red = bench.get_summary(true);
                STUTTO_ASSERT(s_red.target_pid == 0);
                STUTTO_ASSERT(s_red.capture_mode == CaptureMode::TARGETED);
                const auto j_red = nlohmann::json::parse(s_red.to_json());
                STUTTO_ASSERT(j_red["capture_mode"] == "targeted");
                STUTTO_ASSERT(j_red["target_pid"] == 0);
            }

            // 4. Normalization invariants on retarget()
            bench.retarget(5678, CaptureMode::MONITOR_ALL);
            STUTTO_ASSERT(bench.get_summary(false).capture_mode == CaptureMode::TARGETED);
            bench.retarget(0, CaptureMode::TARGETED);
            STUTTO_ASSERT(bench.get_summary(false).capture_mode == CaptureMode::MONITOR_ALL);

            // 5. Hand-constructed BenchmarkSummary backward compatibility
            {
                stuttometer::BenchmarkSummary mon{};
                mon.is_monitor_all = true;
                STUTTO_ASSERT(nlohmann::json::parse(mon.to_json())["capture_mode"] == "monitor_all");
                STUTTO_ASSERT(mon.to_markdown().find("**Capture Mode:** Monitor-All") != std::string::npos);

                stuttometer::BenchmarkSummary tgt{};
                tgt.is_monitor_all = false;
                tgt.target_pid = 42;
                STUTTO_ASSERT(nlohmann::json::parse(tgt.to_json())["capture_mode"] == "targeted");
                STUTTO_ASSERT(tgt.to_markdown().find("**Capture Mode:** Targeted") != std::string::npos);
            }

            std::cout << "  -> CaptureMode SessionBenchmark tests PASSED.\n";
        }

        {
            std::cout << "[TEST] TriggerEngine::is_targeted_mode() & capture_mode() transitions...\n";
            using stuttometer::CaptureMode;
            constexpr uint64_t qpc_freq = 10000000ULL;

            // 1. Monitor-All mode
            stuttometer::TriggerConfig mon_cfg{};
            stuttometer::TriggerEngine mon_eng(mon_cfg, qpc_freq);
            STUTTO_ASSERT(mon_eng.capture_mode() == CaptureMode::MONITOR_ALL);
            STUTTO_ASSERT(!mon_eng.is_targeted_mode());

            // 2. Armed / waiting by process name
            stuttometer::TriggerConfig wait_cfg{};
            wait_cfg.target_process_name = "Game.exe";
            stuttometer::TriggerEngine wait_eng(wait_cfg, qpc_freq);
            wait_eng.update_target_pid_and_name(0, "Game.exe", /*waiting_for_process=*/true);
            STUTTO_ASSERT(wait_eng.capture_mode() == CaptureMode::WAITING_FOR_PROCESS);
            STUTTO_ASSERT(wait_eng.is_targeted_mode());

            // 3. Attached to target PID
            STUTTO_ASSERT(wait_eng.try_attach_pid(1234));
            STUTTO_ASSERT(wait_eng.capture_mode() == CaptureMode::TARGETED);
            STUTTO_ASSERT(wait_eng.is_targeted_mode());

            // 4. Detached (simulates target exit during COLLECTING_POST): still targeted mode
            STUTTO_ASSERT(wait_eng.try_detach_pid(1234));
            STUTTO_ASSERT(wait_eng.capture_mode() == CaptureMode::WAITING_FOR_PROCESS);
            STUTTO_ASSERT(wait_eng.is_targeted_mode());

            // 5. Switched back to Monitor-All
            wait_eng.update_target_pid_and_name(0, "", /*waiting_for_process=*/false);
            STUTTO_ASSERT(wait_eng.capture_mode() == CaptureMode::MONITOR_ALL);
            STUTTO_ASSERT(!wait_eng.is_targeted_mode());

            // 6. Direct manual PID (no process name)
            stuttometer::TriggerConfig pid_cfg{};
            pid_cfg.target_pid = 4321;
            stuttometer::TriggerEngine pid_eng(pid_cfg, qpc_freq);
            STUTTO_ASSERT(pid_eng.capture_mode() == CaptureMode::TARGETED);
            STUTTO_ASSERT(pid_eng.is_targeted_mode());

            std::cout << "  -> TriggerEngine CaptureMode tests PASSED.\n";
        }

        std::cout << "\nAll 52 Session Benchmark tests PASSED successfully!\n";
        return 0;
    } catch (const std::exception& ex) {
        std::cerr << "\nTest suite failed with exception: " << ex.what() << "\n";
        return 1;
    }
}


