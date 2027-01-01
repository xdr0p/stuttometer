// ==============================================================================
// NOTE ON ATTRIBUTION CONFIDENCE ASSERTIONS:
// Attribution thresholds and confidence scaling validated in this test suite
// strictly align with the canonical scaling factors in severity_scales.hpp.
// ==============================================================================

#include "test_common.hpp"
#include "test_alloc_guard.hpp"
#include "stuttometer/correlator.hpp"
#include "stuttometer/trigger_engine.hpp"
#include "stuttometer/privilege_utils.hpp"
#include "stuttometer/internal/transition_thresholds.hpp"
#include "stuttometer/internal/redaction_utils.hpp"
#include <iostream>

static void test_dpc_spike_correlation() {
    std::cout << "[TEST] Validating DPC Latency Spike Hypothesis...\n";

    const uint64_t qpc_freq = stuttometer::get_qpc_frequency();
    const uint64_t base_qpc = stuttometer::get_current_qpc();

    stuttometer::DriverSymbolResolver driver_resolver;
    stuttometer::CorrelationEngine correlator(driver_resolver);

    stuttometer::TriggerInfo trigger;
    trigger.source = stuttometer::TriggerSource::DXGI_PRESENT_STUTTER;
    trigger.trigger_timestamp_qpc = base_qpc + stuttometer::ms_to_qpc_delta(250.0, qpc_freq);
    trigger.duration_ms = 45.0;
    trigger.target_pid = 4000;
    trigger.target_tid = 8000;

    std::vector<stuttometer::EtwEventRecord> snapshot;

    stuttometer::EtwEventRecord dpc{};
    dpc.category = static_cast<uint16_t>(stuttometer::EventCategory::DPC);
    dpc.qpc_timestamp = trigger.trigger_timestamp_qpc - stuttometer::ms_to_qpc_delta(5.0, qpc_freq);
    dpc.duration_us = 3500; // 3.5ms
    dpc.cpu_index = 3;
    dpc.payload.routine_addr = 0xFFFFF80012340000ULL;
    snapshot.push_back(dpc);

    stuttometer::ProviderContext p_ctx;
    p_ctx.kernel_dpc_active = true;

    auto report = correlator.correlate(snapshot, trigger, qpc_freq, p_ctx);

    STUTTO_ASSERT(!report.diagnoses.empty());
    STUTTO_ASSERT(report.diagnoses[0].hypothesis == "dpc_isr_spike");
    STUTTO_ASSERT(report.diagnoses[0].confidence >= 0.80);
    STUTTO_ASSERT(report.diagnoses[0].rank == 1);
    std::cout << "  -> Rank 1: " << report.diagnoses[0].hypothesis 
              << " (" << (report.diagnoses[0].confidence * 100.0) << "% confidence) PASSED.\n";
}

static void test_disk_stall_correlation() {
    std::cout << "[TEST] Validating Disk I/O Stall Hypothesis...\n";

    const uint64_t qpc_freq = stuttometer::get_qpc_frequency();
    const uint64_t base_qpc = stuttometer::get_current_qpc();

    stuttometer::DriverSymbolResolver driver_resolver;
    stuttometer::CorrelationEngine correlator(driver_resolver);

    stuttometer::TriggerInfo trigger;
    trigger.source = stuttometer::TriggerSource::DXGI_PRESENT_STUTTER;
    trigger.trigger_timestamp_qpc = base_qpc + stuttometer::ms_to_qpc_delta(250.0, qpc_freq);
    trigger.duration_ms = 55.0;
    trigger.target_pid = 4000;
    trigger.target_tid = 8000;

    std::vector<stuttometer::EtwEventRecord> snapshot;

    stuttometer::EtwEventRecord disk{};
    disk.category = static_cast<uint16_t>(stuttometer::EventCategory::DISK);
    disk.qpc_timestamp = trigger.trigger_timestamp_qpc - stuttometer::ms_to_qpc_delta(10.0, qpc_freq);
    disk.pid = 4000;
    disk.duration_us = 48000; // 48ms
    disk.auxiliary_data = 1048576; // 1 MB
    snapshot.push_back(disk);

    stuttometer::ProviderContext p_ctx;
    p_ctx.kernel_disk_active = true;

    auto report = correlator.correlate(snapshot, trigger, qpc_freq, p_ctx);

    STUTTO_ASSERT(!report.diagnoses.empty());
    STUTTO_ASSERT(report.diagnoses[0].hypothesis == "disk_io_stall");
    STUTTO_ASSERT(report.diagnoses[0].confidence >= 0.70);

    // Verify overflow immunity with large threshold (5000s)
    {
        stuttometer::CorrelatorThresholds large_thresh;
        large_thresh.disk_threshold_ms = 5000000;
        stuttometer::CorrelationEngine correlator_large(driver_resolver, large_thresh);
        std::vector<stuttometer::EtwEventRecord> large_snapshot;
        stuttometer::EtwEventRecord disk_large = disk;
        disk_large.duration_us = 800000000; // 800s (< 5000s threshold)
        large_snapshot.push_back(disk_large);
        auto rep_large = correlator_large.correlate(large_snapshot, trigger, qpc_freq, p_ctx);
        STUTTO_ASSERT(rep_large.diagnoses.empty() || rep_large.diagnoses[0].hypothesis != "disk_io_stall");
    }

    std::cout << "  -> Rank 1: " << report.diagnoses[0].hypothesis 
              << " (" << (report.diagnoses[0].confidence * 100.0) << "% confidence) PASSED.\n";
}

static void test_cswitch_preemption_correlation() {
    std::cout << "[TEST] Validating Context Switch Involuntary Preemption Hypothesis (Both-Way)...\n";

    const uint64_t qpc_freq = stuttometer::get_qpc_frequency();
    const uint64_t base_qpc = stuttometer::get_current_qpc();

    stuttometer::DriverSymbolResolver driver_resolver;
    stuttometer::CorrelationEngine correlator(driver_resolver);

    stuttometer::TriggerInfo trigger;
    trigger.source = stuttometer::TriggerSource::DXGI_PRESENT_STUTTER;
    trigger.trigger_timestamp_qpc = base_qpc + stuttometer::ms_to_qpc_delta(250.0, qpc_freq);
    trigger.duration_ms = 40.0;
    trigger.target_pid = 4000;
    trigger.target_tid = 8000;

    std::vector<stuttometer::EtwEventRecord> snapshot;

    // Switch-in resumption for thread 8000 after 12ms preemption
    stuttometer::EtwEventRecord cs{};
    cs.category = static_cast<uint16_t>(stuttometer::EventCategory::CSWITCH);
    cs.qpc_timestamp = trigger.trigger_timestamp_qpc - stuttometer::ms_to_qpc_delta(5.0, qpc_freq);
    cs.pid = 4000;
    cs.tid = 8000;
    cs.duration_us = 12000;
    cs.flags = 0; // Involuntary
    cs.payload.cswitch.prev_tid = 9999;
    snapshot.push_back(cs);

    stuttometer::ProviderContext p_ctx;
    p_ctx.kernel_cswitch_active = true;

    auto report = correlator.correlate(snapshot, trigger, qpc_freq, p_ctx);

    STUTTO_ASSERT(!report.diagnoses.empty());
    STUTTO_ASSERT(report.diagnoses[0].hypothesis == "context_switch_interference");
    STUTTO_ASSERT(report.diagnoses[0].confidence >= 0.65);
    std::cout << "  -> Rank 1: " << report.diagnoses[0].hypothesis 
              << " (" << (report.diagnoses[0].confidence * 100.0) << "% confidence) PASSED.\n";
}

static void test_smi_hardware_gap_and_provider_awareness() {
    std::cout << "[TEST] Validating Provider-Aware Hardware / SMI Gap Hypothesis...\n";

    const uint64_t qpc_freq = stuttometer::get_qpc_frequency();
    const uint64_t base_qpc = stuttometer::get_current_qpc();

    stuttometer::DriverSymbolResolver driver_resolver;
    stuttometer::CorrelationEngine correlator(driver_resolver);

    stuttometer::TriggerInfo trigger;
    trigger.source = stuttometer::TriggerSource::DXGI_PRESENT_STUTTER;
    trigger.trigger_timestamp_qpc = base_qpc + stuttometer::ms_to_qpc_delta(250.0, qpc_freq);
    trigger.duration_ms = 50.0;
    trigger.target_pid = 4000;
    trigger.target_tid = 8000;

    std::vector<stuttometer::EtwEventRecord> snapshot;

    // 1. When kernel providers ARE active and no events found -> SMI gap fires with capped confidence
    stuttometer::ProviderContext p_active;
    p_active.kernel_dpc_active = true;
    p_active.kernel_cswitch_active = true;

    auto report_active = correlator.correlate(snapshot, trigger, qpc_freq, p_active);
    STUTTO_ASSERT(!report_active.diagnoses.empty());
    STUTTO_ASSERT(report_active.diagnoses[0].hypothesis == "unprofiled_hardware_or_smi_stall");
    STUTTO_ASSERT(report_active.diagnoses[0].confidence <= 0.35);

    // 2. When kernel providers are DISABLED (e.g. minimal tier) -> SMI gap does NOT fire
    stuttometer::ProviderContext p_disabled;
    p_disabled.kernel_dpc_active = false;
    p_disabled.kernel_cswitch_active = false;

    auto report_disabled = correlator.correlate(snapshot, trigger, qpc_freq, p_disabled);
    STUTTO_ASSERT(!report_disabled.diagnoses.empty());
    STUTTO_ASSERT(report_disabled.diagnoses[0].hypothesis == "insufficient_evidence");

    std::cout << "  -> Active kernel providers correctly identified SMI gap (capped <= 35%).\n";
    std::cout << "  -> Disabled kernel providers prevented false SMI conclusion. Provider awareness PASSED.\n";
}

static void test_cswitch_switch_out_duration_non_pollution() {
    std::cout << "[TEST] Validating Switch-Out CSwitch duration does not pollute preemption ranking...\n";

    const uint64_t qpc_freq = stuttometer::get_qpc_frequency();
    const uint64_t base_qpc = stuttometer::get_current_qpc();

    stuttometer::DriverSymbolResolver driver_resolver;
    stuttometer::CorrelationEngine correlator(driver_resolver);

    stuttometer::TriggerInfo trigger;
    trigger.source = stuttometer::TriggerSource::DXGI_PRESENT_STUTTER;
    trigger.trigger_timestamp_qpc = base_qpc + stuttometer::ms_to_qpc_delta(250.0, qpc_freq);
    trigger.duration_ms = 40.0;
    trigger.target_pid = 4000;
    trigger.target_tid = 8000;

    std::vector<stuttometer::EtwEventRecord> snapshot;

    // 1. Genuine switch-in resumption for target thread 8000 with 6.0ms preemption
    stuttometer::EtwEventRecord resume_cs{};
    resume_cs.category = static_cast<uint16_t>(stuttometer::EventCategory::CSWITCH);
    resume_cs.qpc_timestamp = trigger.trigger_timestamp_qpc - stuttometer::ms_to_qpc_delta(15.0, qpc_freq);
    resume_cs.pid = 4000;
    resume_cs.tid = 8000;
    resume_cs.duration_us = 6000; // 6.0ms
    resume_cs.flags = 0; // Involuntary
    resume_cs.payload.cswitch.prev_tid = 9999;
    snapshot.push_back(resume_cs);

    // 2. Switch-out event for target thread 8000, where the incoming background thread (1111) was sleeping for 80ms
    stuttometer::EtwEventRecord switch_out_cs{};
    switch_out_cs.category = static_cast<uint16_t>(stuttometer::EventCategory::CSWITCH);
    switch_out_cs.qpc_timestamp = trigger.trigger_timestamp_qpc - stuttometer::ms_to_qpc_delta(2.0, qpc_freq);
    switch_out_cs.pid = 4000;
    switch_out_cs.tid = 1111; // incoming thread
    switch_out_cs.duration_us = 80000; // 80ms sleep of incoming thread
    switch_out_cs.flags = 0;
    switch_out_cs.payload.cswitch.prev_tid = 8000; // target thread switching OUT
    snapshot.push_back(switch_out_cs);

    stuttometer::ProviderContext p_ctx;
    p_ctx.kernel_cswitch_active = true;

    auto report = correlator.correlate(snapshot, trigger, qpc_freq, p_ctx);

    STUTTO_ASSERT(!report.diagnoses.empty());
    STUTTO_ASSERT(report.diagnoses[0].hypothesis == "context_switch_interference");
    // The summary must reflect the genuine 6.0ms preemption, not the 80ms incoming thread sleep
    STUTTO_ASSERT(report.diagnoses[0].summary.find("6.0ms") != std::string::npos);
    STUTTO_ASSERT(report.diagnoses[0].summary.find("80.0ms") == std::string::npos);
    std::cout << "  -> Switch-out record did not pollute candidate duration ranking PASSED.\n";
}

static void test_audio_glitch_smi_gap_correlation() {
    std::cout << "[TEST] Validating Audio Glitch Trigger SMI / Hardware Gap Hypothesis...\n";

    const uint64_t qpc_freq = stuttometer::get_qpc_frequency();
    const uint64_t base_qpc = stuttometer::get_current_qpc();

    stuttometer::DriverSymbolResolver driver_resolver;
    stuttometer::CorrelationEngine correlator(driver_resolver);

    stuttometer::TriggerInfo trigger;
    trigger.source = stuttometer::TriggerSource::AUDIO_GLITCH;
    trigger.trigger_timestamp_qpc = base_qpc + stuttometer::ms_to_qpc_delta(250.0, qpc_freq);
    trigger.duration_ms = 0.0; // Audio triggers carry duration_ms = 0
    trigger.glitch_count = 2;
    trigger.target_pid = 4000;
    trigger.target_tid = 0;

    std::vector<stuttometer::EtwEventRecord> snapshot;

    stuttometer::ProviderContext p_active;
    p_active.kernel_dpc_active = true;
    p_active.kernel_cswitch_active = true;

    auto report = correlator.correlate(snapshot, trigger, qpc_freq, p_active);
    STUTTO_ASSERT(!report.diagnoses.empty());
    STUTTO_ASSERT(report.diagnoses[0].hypothesis == "unprofiled_hardware_or_smi_stall");
    STUTTO_ASSERT(report.diagnoses[0].confidence <= 0.35);
    STUTTO_ASSERT(report.diagnoses[0].summary.find("Audio buffer underrun") != std::string::npos);
    std::cout << "  -> Audio glitch trigger successfully diagnosed SMI / Hardware Gap PASSED.\n";
}

static void test_auto_detect_disk_stall_correlation() {
    std::cout << "[TEST] Validating Disk I/O Stall under target_pid == 0 (Auto-Detect mode)...\n";

    const uint64_t qpc_freq = stuttometer::get_qpc_frequency();
    const uint64_t base_qpc = stuttometer::get_current_qpc();

    stuttometer::DriverSymbolResolver driver_resolver;
    stuttometer::CorrelationEngine correlator(driver_resolver);

    stuttometer::TriggerInfo trigger;
    trigger.source = stuttometer::TriggerSource::DXGI_PRESENT_STUTTER;
    trigger.trigger_timestamp_qpc = base_qpc + stuttometer::ms_to_qpc_delta(250.0, qpc_freq);
    trigger.duration_ms = 55.0;
    trigger.target_pid = 0; // Auto-detect / monitor all processes
    trigger.target_tid = 0;
    trigger.cpu_index = 2;

    std::vector<stuttometer::EtwEventRecord> snapshot;

    stuttometer::EtwEventRecord disk{};
    disk.category = static_cast<uint16_t>(stuttometer::EventCategory::DISK);
    disk.qpc_timestamp = trigger.trigger_timestamp_qpc - stuttometer::ms_to_qpc_delta(10.0, qpc_freq);
    disk.pid = 5432;
    disk.cpu_index = 2;
    disk.duration_us = 48000; // 48ms
    disk.auxiliary_data = 1048576; // 1 MB
    snapshot.push_back(disk);

    stuttometer::ProviderContext p_ctx;
    p_ctx.kernel_disk_active = true;

    auto report = correlator.correlate(snapshot, trigger, qpc_freq, p_ctx);

    STUTTO_ASSERT(!report.diagnoses.empty());
    STUTTO_ASSERT(report.diagnoses[0].hypothesis == "disk_io_stall");
    // Target PID == 0 must receive full confidence without penalty
    STUTTO_ASSERT(report.diagnoses[0].confidence >= 0.75);
    STUTTO_ASSERT(report.diagnoses[0].factors.duration_severity > 0.70);
    std::cout << "  -> Auto-detect target_pid == 0 disk stall correlation PASSED ("
              << (report.diagnoses[0].confidence * 100.0) << "% confidence).\n";
}

static void test_smi_gap_with_benign_dpcs() {
    std::cout << "[TEST] Validating SMI / Hardware Gap when baseline (benign) DPCs are present...\n";

    const uint64_t qpc_freq = stuttometer::get_qpc_frequency();
    const uint64_t base_qpc = stuttometer::get_current_qpc();

    stuttometer::DriverSymbolResolver driver_resolver;
    stuttometer::CorrelationEngine correlator(driver_resolver);

    stuttometer::TriggerInfo trigger;
    trigger.source = stuttometer::TriggerSource::DXGI_PRESENT_STUTTER;
    trigger.trigger_timestamp_qpc = base_qpc + stuttometer::ms_to_qpc_delta(250.0, qpc_freq);
    trigger.duration_ms = 50.0;
    trigger.target_pid = 4000;
    trigger.target_tid = 8000;

    std::vector<stuttometer::EtwEventRecord> snapshot;

    // Add 10 benign DPCs (e.g. 50us each, far below the 1000us threshold)
    for (int i = 0; i < 10; ++i) {
        stuttometer::EtwEventRecord benign_dpc{};
        benign_dpc.category = static_cast<uint16_t>(stuttometer::EventCategory::DPC);
        benign_dpc.qpc_timestamp = trigger.trigger_timestamp_qpc - stuttometer::ms_to_qpc_delta(20.0 + i, qpc_freq);
        benign_dpc.duration_us = 50;
        benign_dpc.cpu_index = static_cast<uint8_t>(i % 4);
        benign_dpc.payload.routine_addr = 0xFFFFF80012340000ULL;
        snapshot.push_back(benign_dpc);
    }

    stuttometer::ProviderContext p_active;
    p_active.kernel_dpc_active = true;
    p_active.kernel_cswitch_active = true;

    auto report = correlator.correlate(snapshot, trigger, qpc_freq, p_active);
    STUTTO_ASSERT(!report.diagnoses.empty());
    // Benign DPCs must not suppress SMI diagnosis
    STUTTO_ASSERT(report.diagnoses[0].hypothesis == "unprofiled_hardware_or_smi_stall");
    std::cout << "  -> Benign baseline DPCs correctly ignored by SMI gap diagnosis PASSED.\n";
}

static void test_cswitch_autodetect_mode_correlation() {
    std::cout << "[TEST] Validating CSwitch Preemption Hypothesis in Auto-Detect Mode (target_tid == 0)...\n";

    const uint64_t qpc_freq = stuttometer::get_qpc_frequency();
    const uint64_t base_qpc = stuttometer::get_current_qpc();

    stuttometer::DriverSymbolResolver driver_resolver;
    stuttometer::CorrelationEngine correlator(driver_resolver);

    stuttometer::TriggerInfo trigger;
    trigger.source = stuttometer::TriggerSource::DXGI_PRESENT_STUTTER;
    trigger.trigger_timestamp_qpc = base_qpc + stuttometer::ms_to_qpc_delta(250.0, qpc_freq);
    trigger.duration_ms = 40.0;
    trigger.target_pid = 0; // Auto-detect mode
    trigger.target_tid = 0;

    std::vector<stuttometer::EtwEventRecord> snapshot;

    // Resumption event for thread 5555 after 15ms involuntary deschedule
    stuttometer::EtwEventRecord cs{};
    cs.category = static_cast<uint16_t>(stuttometer::EventCategory::CSWITCH);
    cs.qpc_timestamp = trigger.trigger_timestamp_qpc - stuttometer::ms_to_qpc_delta(3.0, qpc_freq);
    cs.pid = 0;
    cs.tid = 5555;
    cs.duration_us = 15000;
    cs.flags = 0; // Involuntary
    cs.payload.cswitch.prev_tid = 6666;
    snapshot.push_back(cs);

    stuttometer::ProviderContext p_ctx;
    p_ctx.kernel_cswitch_active = true;

    auto report = correlator.correlate(snapshot, trigger, qpc_freq, p_ctx);

    STUTTO_ASSERT(!report.diagnoses.empty());
    STUTTO_ASSERT(report.diagnoses[0].hypothesis == "context_switch_interference");
    STUTTO_ASSERT(report.diagnoses[0].confidence >= 0.65);
    STUTTO_ASSERT(report.diagnoses[0].summary.find("15.0ms") != std::string::npos);
    STUTTO_ASSERT(report.diagnoses[0].summary.find("5555") != std::string::npos);
    std::cout << "  -> Auto-detect CSwitch preemption correlation PASSED ("
              << (report.diagnoses[0].confidence * 100.0) << "% confidence).\n";
}

static void test_cswitch_voluntary_wait_ignored() {
    std::cout << "[TEST] Validating Voluntary Context Switch Waits (CSWITCH_VOLUNTARY) are ignored by Preemption Hypothesis...\n";

    const uint64_t qpc_freq = stuttometer::get_qpc_frequency();
    const uint64_t base_qpc = stuttometer::get_current_qpc();

    stuttometer::DriverSymbolResolver driver_resolver;
    stuttometer::CorrelationEngine correlator(driver_resolver);

    stuttometer::TriggerInfo trigger;
    trigger.source = stuttometer::TriggerSource::DXGI_PRESENT_STUTTER;
    trigger.trigger_timestamp_qpc = base_qpc + stuttometer::ms_to_qpc_delta(250.0, qpc_freq);
    trigger.duration_ms = 40.0;
    trigger.target_pid = 4000;
    trigger.target_tid = 8000;

    std::vector<stuttometer::EtwEventRecord> snapshot;

    // Resumption event for thread 8000 after 15ms VOLUNTARY sleep
    stuttometer::EtwEventRecord cs{};
    cs.category = static_cast<uint16_t>(stuttometer::EventCategory::CSWITCH);
    cs.qpc_timestamp = trigger.trigger_timestamp_qpc - stuttometer::ms_to_qpc_delta(3.0, qpc_freq);
    cs.pid = 4000;
    cs.tid = 8000;
    cs.duration_us = 15000;
    cs.flags = stuttometer::EventFlags::CSWITCH_VOLUNTARY; // Voluntary wait/sleep
    cs.payload.cswitch.prev_tid = 6666;
    snapshot.push_back(cs);

    stuttometer::ProviderContext p_ctx;
    p_ctx.kernel_cswitch_active = true;
    p_ctx.kernel_dpc_active = true;

    auto report = correlator.correlate(snapshot, trigger, qpc_freq, p_ctx);

    // Context switch interference should NOT be diagnosed because sleep was voluntary
    for (const auto& diag : report.diagnoses) {
        STUTTO_ASSERT(diag.hypothesis != "context_switch_interference");
    }
    std::cout << "  -> Voluntary CSwitch wait successfully filtered from preemption diagnosis. PASSED.\n";
}

static void test_dwm_compositor_stall_correlation() {
    std::cout << "[TEST] Validating DWM Compositor Stall Hypothesis...\n";

    const uint64_t qpc_freq = stuttometer::get_qpc_frequency();
    const uint64_t base_qpc = stuttometer::get_current_qpc();

    stuttometer::DriverSymbolResolver driver_resolver;
    stuttometer::CorrelationEngine correlator(driver_resolver);

    // 1. DWM Glitch Trigger (33.3ms stall)
    stuttometer::TriggerInfo trigger;
    trigger.source = stuttometer::TriggerSource::DWM_GLITCH;
    trigger.trigger_timestamp_qpc = base_qpc + stuttometer::ms_to_qpc_delta(250.0, qpc_freq);
    trigger.duration_ms = 33.3;
    trigger.glitch_count = 2; // 2 missed vblanks
    trigger.target_pid = 4000;
    trigger.target_tid = 0;

    std::vector<stuttometer::EtwEventRecord> snapshot;

    stuttometer::EtwEventRecord dwm_rec{};
    dwm_rec.category = static_cast<uint16_t>(stuttometer::EventCategory::DWM_GLITCH);
    dwm_rec.qpc_timestamp = trigger.trigger_timestamp_qpc;
    dwm_rec.duration_us = 33300;
    dwm_rec.auxiliary_data = 2; // 2 missed vblanks
    snapshot.push_back(dwm_rec);

    stuttometer::ProviderContext p_ctx;
    p_ctx.user_dwm_active = true;

    auto report = correlator.correlate(snapshot, trigger, qpc_freq, p_ctx);
    STUTTO_ASSERT(!report.diagnoses.empty());
    STUTTO_ASSERT(report.diagnoses[0].hypothesis == "dwm_compositor_stall");
    // Expected confidence: 0.50 + 0.25 * min(1.0, 33.3 / 50.0) ≈ 0.6665
    STUTTO_ASSERT(report.diagnoses[0].confidence >= 0.60 && report.diagnoses[0].confidence <= 0.70);
    STUTTO_ASSERT(report.diagnoses[0].summary.find("missed 2 vertical sync interval") != std::string::npos);

    // 2. 50.0ms stall test
    trigger.duration_ms = 50.0;
    trigger.glitch_count = 3;
    auto report50 = correlator.correlate(snapshot, trigger, qpc_freq, p_ctx);
    STUTTO_ASSERT(!report50.diagnoses.empty());
    STUTTO_ASSERT(report50.diagnoses[0].hypothesis == "dwm_compositor_stall");
    // Expected confidence: 0.50 + 0.25 * (50.0 / 50.0) = 0.75
    STUTTO_ASSERT(report50.diagnoses[0].confidence >= 0.74 && report50.diagnoses[0].confidence <= 0.76);

    std::cout << "  -> DWM compositor stall hypothesis & confidence formula PASSED.\n";
}

static void test_dwm_secondary_diagnosis_and_smi_suppression() {
    std::cout << "[TEST] Validating DWM glitch secondary diagnosis on DXGI stutter and SMI suppression...\n";

    const uint64_t qpc_freq = stuttometer::get_qpc_frequency();
    const uint64_t base_qpc = stuttometer::get_current_qpc();

    stuttometer::DriverSymbolResolver driver_resolver;
    stuttometer::CorrelationEngine correlator(driver_resolver);

    // DXGI Present Stutter trigger (45.0ms stall)
    stuttometer::TriggerInfo trigger;
    trigger.source = stuttometer::TriggerSource::DXGI_PRESENT_STUTTER;
    trigger.trigger_timestamp_qpc = base_qpc + stuttometer::ms_to_qpc_delta(250.0, qpc_freq);
    trigger.duration_ms = 45.0;
    trigger.target_pid = 4000;
    trigger.target_tid = 5000;

    std::vector<stuttometer::EtwEventRecord> snapshot;

    // Add DWM glitch in the snapshot
    stuttometer::EtwEventRecord dwm_rec{};
    dwm_rec.category = static_cast<uint16_t>(stuttometer::EventCategory::DWM_GLITCH);
    dwm_rec.qpc_timestamp = trigger.trigger_timestamp_qpc;
    dwm_rec.duration_us = 33300;
    dwm_rec.auxiliary_data = 2; // Glitch type
    snapshot.push_back(dwm_rec);

    stuttometer::ProviderContext p_ctx;
    p_ctx.kernel_dpc_active = true;
    p_ctx.user_dwm_active = true;

    auto report = correlator.correlate(snapshot, trigger, qpc_freq, p_ctx);
    STUTTO_ASSERT(!report.diagnoses.empty());
    // DWM glitch must produce dwm_compositor_stall diagnosis
    STUTTO_ASSERT(report.diagnoses[0].hypothesis == "dwm_compositor_stall");
    // DWM glitch presence MUST suppress unprofiled_hardware_or_smi_stall
    for (const auto& diag : report.diagnoses) {
        STUTTO_ASSERT(diag.hypothesis != "unprofiled_hardware_or_smi_stall");
    }

    std::cout << "  -> DWM secondary diagnosis and SMI suppression PASSED.\n";
}

static void test_smi_gap_suppression_on_target_preemption() {
    std::cout << "[TEST] Validating SMI / Hardware Gap suppression when target thread preemption is present...\n";

    const uint64_t qpc_freq = stuttometer::get_qpc_frequency();
    const uint64_t base_qpc = stuttometer::get_current_qpc();

    stuttometer::DriverSymbolResolver driver_resolver;
    stuttometer::CorrelationEngine correlator(driver_resolver);

    stuttometer::TriggerInfo trigger;
    trigger.source = stuttometer::TriggerSource::DXGI_PRESENT_STUTTER;
    trigger.trigger_timestamp_qpc = base_qpc + stuttometer::ms_to_qpc_delta(250.0, qpc_freq);
    trigger.duration_ms = 50.0;
    trigger.target_pid = 4000;
    trigger.target_tid = 8000;

    std::vector<stuttometer::EtwEventRecord> snapshot;

    // Target thread 8000 experiences 12ms involuntary preemption (> 5ms threshold)
    stuttometer::EtwEventRecord target_cs{};
    target_cs.category = static_cast<uint16_t>(stuttometer::EventCategory::CSWITCH);
    target_cs.qpc_timestamp = trigger.trigger_timestamp_qpc - stuttometer::ms_to_qpc_delta(10.0, qpc_freq);
    target_cs.pid = 4000;
    target_cs.tid = 8000;
    target_cs.cpu_index = 1;
    target_cs.duration_us = 12000;
    target_cs.flags = 0; // Involuntary
    target_cs.payload.cswitch.prev_tid = 1111;
    snapshot.push_back(target_cs);

    stuttometer::ProviderContext p_active;
    p_active.kernel_dpc_active = true;
    p_active.kernel_cswitch_active = true;

    auto report = correlator.correlate(snapshot, trigger, qpc_freq, p_active);
    // SMI gap must NOT be diagnosed because target thread was preempted by scheduler
    for (const auto& diag : report.diagnoses) {
        STUTTO_ASSERT(diag.hypothesis != "unprofiled_hardware_or_smi_stall");
    }
    STUTTO_ASSERT(!report.diagnoses.empty());
    STUTTO_ASSERT(report.diagnoses[0].hypothesis == "context_switch_interference");
    std::cout << "  -> Target preemption correctly prioritized over SMI PASSED.\n";
}

static void test_smi_gap_standard_tier_without_cswitch() {
    std::cout << "[TEST] Validating SMI / Hardware Gap fires on Standard Tier (without cswitch provider)...\n";

    const uint64_t qpc_freq = stuttometer::get_qpc_frequency();
    const uint64_t base_qpc = stuttometer::get_current_qpc();

    stuttometer::DriverSymbolResolver driver_resolver;
    stuttometer::CorrelationEngine correlator(driver_resolver);

    stuttometer::TriggerInfo trigger;
    trigger.source = stuttometer::TriggerSource::DXGI_PRESENT_STUTTER;
    trigger.trigger_timestamp_qpc = base_qpc + stuttometer::ms_to_qpc_delta(250.0, qpc_freq);
    trigger.duration_ms = 50.0;
    trigger.target_pid = 4000;
    trigger.target_tid = 8000;

    std::vector<stuttometer::EtwEventRecord> snapshot;

    // Standard tier: kernel_dpc is active, but kernel_cswitch is inactive
    stuttometer::ProviderContext p_standard;
    p_standard.kernel_dpc_active = true;
    p_standard.kernel_cswitch_active = false;

    auto report = correlator.correlate(snapshot, trigger, qpc_freq, p_standard);
    STUTTO_ASSERT(!report.diagnoses.empty());
    STUTTO_ASSERT(report.diagnoses[0].hypothesis == "unprofiled_hardware_or_smi_stall");
    // Tier-aware coverage (Fix 2): standard tier intentionally omits kernel_cswitch_active
    // from software_coverage(), so base_cap (SMI_CAP_WITHOUT_CSWITCH = 0.30) is not
    // double-penalized -> 0.30 * (0.5 + 0.5 * 4/4) = 0.30 (>= MIN_ATTRIBUTION_CONFIDENCE).
    STUTTO_ASSERT(std::abs(report.diagnoses[0].confidence - 0.30) < 1e-4);
    STUTTO_ASSERT(report.diagnoses[0].summary.find("CSwitch: INACTIVE") != std::string::npos);
    std::cout << "  -> Standard tier SMI gap detection PASSED.\n";
}

static void test_page_fault_stall_correlation() {
    std::cout << "[TEST] Validating Hard Page Fault Stall Hypothesis...\n";

    const uint64_t qpc_freq = stuttometer::get_qpc_frequency();
    const uint64_t base_qpc = stuttometer::get_current_qpc();

    stuttometer::DriverSymbolResolver driver_resolver;
    stuttometer::CorrelationEngine correlator(driver_resolver);

    stuttometer::TriggerInfo trigger;
    trigger.source = stuttometer::TriggerSource::DXGI_PRESENT_STUTTER;
    trigger.trigger_timestamp_qpc = base_qpc + stuttometer::ms_to_qpc_delta(250.0, qpc_freq);
    trigger.duration_ms = 40.0;
    trigger.target_pid = 4000;
    trigger.target_tid = 8000;

    std::vector<stuttometer::EtwEventRecord> snapshot;

    stuttometer::EtwEventRecord pf{};
    pf.category = static_cast<uint16_t>(stuttometer::EventCategory::PAGE_FAULT);
    pf.qpc_timestamp = trigger.trigger_timestamp_qpc - stuttometer::ms_to_qpc_delta(15.0, qpc_freq);
    pf.pid = 4000;
    pf.tid = 8000;
    pf.duration_us = 8000; // 8.0ms hard page fault
    pf.auxiliary_data = 65536; // 64 KB read
    pf.payload.file_key = 0xFFFFFA8001234567ULL; // FILE_OBJECT pointer
    snapshot.push_back(pf);

    stuttometer::ProviderContext p_ctx;
    p_ctx.kernel_pagefault_active = true;

    auto report = correlator.correlate(snapshot, trigger, qpc_freq, p_ctx);

    STUTTO_ASSERT(!report.diagnoses.empty());
    STUTTO_ASSERT(report.diagnoses[0].hypothesis == "page_fault_stall");
    STUTTO_ASSERT(report.diagnoses[0].confidence >= 0.55);
    STUTTO_ASSERT(report.event_counts.page_fault == 1);
    std::cout << "  -> Rank 1: " << report.diagnoses[0].hypothesis 
              << " (" << (report.diagnoses[0].confidence * 100.0) << "% confidence) PASSED.\n";
}

static void test_thermal_throttle_correlation() {
    std::cout << "[TEST] Validating CPU Thermal Throttle Hypothesis...\n";

    const uint64_t qpc_freq = stuttometer::get_qpc_frequency();
    const uint64_t base_qpc = stuttometer::get_current_qpc();

    stuttometer::DriverSymbolResolver driver_resolver;
    stuttometer::CorrelationEngine correlator(driver_resolver);

    stuttometer::TriggerInfo trigger;
    trigger.source = stuttometer::TriggerSource::DXGI_PRESENT_STUTTER;
    trigger.trigger_timestamp_qpc = base_qpc + stuttometer::ms_to_qpc_delta(250.0, qpc_freq);
    trigger.duration_ms = 40.0;
    trigger.target_pid = 4000;
    trigger.target_tid = 8000;

    std::vector<stuttometer::EtwEventRecord> snapshot;

    stuttometer::EtwEventRecord tt{};
    tt.category = static_cast<uint16_t>(stuttometer::EventCategory::THERMAL_THROTTLE);
    tt.qpc_timestamp = trigger.trigger_timestamp_qpc - stuttometer::ms_to_qpc_delta(50.0, qpc_freq);
    tt.cpu_index = 2;
    tt.auxiliary_data = 15; // 15 seconds throttled
    tt.duration_us = 0; // Ambient state
    snapshot.push_back(tt);

    stuttometer::ProviderContext p_ctx;
    p_ctx.user_processor_power_active = true;

    auto report = correlator.correlate(snapshot, trigger, qpc_freq, p_ctx);

    STUTTO_ASSERT(!report.diagnoses.empty());
    STUTTO_ASSERT(report.diagnoses[0].hypothesis == "thermal_throttle");
    STUTTO_ASSERT(std::abs(report.diagnoses[0].confidence - 0.6375) < 0.001);
    STUTTO_ASSERT(report.diagnoses[0].evidence.size() == 1);
    STUTTO_ASSERT(report.diagnoses[0].evidence[0].event_type == "THERMAL_THROTTLE");
    STUTTO_ASSERT(report.event_counts.thermal_throttle == 1);
    std::cout << "  -> Rank 1: " << report.diagnoses[0].hypothesis 
              << " (" << (report.diagnoses[0].confidence * 100.0) << "% confidence) PASSED.\n";
}

static void test_antimalware_interference_correlation() {
    std::cout << "[TEST] Validating Antimalware Interference Hypothesis...\n";

    const uint64_t qpc_freq = stuttometer::get_qpc_frequency();
    const uint64_t base_qpc = stuttometer::get_current_qpc();

    stuttometer::DriverSymbolResolver driver_resolver;
    stuttometer::CorrelationEngine correlator(driver_resolver);

    stuttometer::TriggerInfo trigger;
    trigger.source = stuttometer::TriggerSource::DXGI_PRESENT_STUTTER;
    trigger.trigger_timestamp_qpc = base_qpc + stuttometer::ms_to_qpc_delta(250.0, qpc_freq);
    trigger.duration_ms = 40.0;
    trigger.target_pid = 4000;
    trigger.target_tid = 8000;

    std::vector<stuttometer::EtwEventRecord> snapshot;

    stuttometer::EtwEventRecord am{};
    am.category = static_cast<uint16_t>(stuttometer::EventCategory::ANTIMALWARE_SCAN);
    am.qpc_timestamp = trigger.trigger_timestamp_qpc - stuttometer::ms_to_qpc_delta(20.0, qpc_freq);
    am.duration_us = 25000; // 25ms real-time scan
    snapshot.push_back(am);

    stuttometer::ProviderContext p_ctx;
    p_ctx.user_antimalware_active = true;

    auto report = correlator.correlate(snapshot, trigger, qpc_freq, p_ctx);

    STUTTO_ASSERT(!report.diagnoses.empty());
    STUTTO_ASSERT(report.diagnoses[0].hypothesis == "antimalware_interference");
    STUTTO_ASSERT(report.diagnoses[0].confidence >= 0.45);
    STUTTO_ASSERT(report.event_counts.antimalware_scan == 1);
    std::cout << "  -> Rank 1: " << report.diagnoses[0].hypothesis 
              << " (" << (report.diagnoses[0].confidence * 100.0) << "% confidence) PASSED.\n";
}

static void test_smi_gap_suppression_on_autodetect_core_preemption() {
    std::cout << "[TEST] Validating SMI Gap suppression on cumulative sub-threshold preemption in auto-detect mode...\n";

    const uint64_t qpc_freq = stuttometer::get_qpc_frequency();
    const uint64_t base_qpc = stuttometer::get_current_qpc();

    stuttometer::DriverSymbolResolver driver_resolver;
    stuttometer::CorrelationEngine correlator(driver_resolver);

    stuttometer::TriggerInfo trigger;
    trigger.source = stuttometer::TriggerSource::DXGI_PRESENT_STUTTER;
    trigger.trigger_timestamp_qpc = base_qpc + stuttometer::ms_to_qpc_delta(250.0, qpc_freq);
    trigger.duration_ms = 45.0;
    trigger.target_pid = 0; // Auto-detect mode
    trigger.target_tid = 0;
    trigger.cpu_index = 2;

    std::vector<stuttometer::EtwEventRecord> snapshot;

    // Two 3ms involuntary preemptions on Core 2 on the SAME thread (each below 5ms threshold individually,
    // total = 6ms for TID 2001 on Core 2; distinct threads are intentionally NOT summed across overlap).
    stuttometer::EtwEventRecord cs1{};
    cs1.category = static_cast<uint16_t>(stuttometer::EventCategory::CSWITCH);
    cs1.qpc_timestamp = trigger.trigger_timestamp_qpc - stuttometer::ms_to_qpc_delta(15.0, qpc_freq);
    cs1.cpu_index = 2;
    cs1.duration_us = 3000;
    cs1.tid = 2001;
    cs1.payload.cswitch.prev_tid = 1001;
    snapshot.push_back(cs1);

    stuttometer::EtwEventRecord cs2{};
    cs2.category = static_cast<uint16_t>(stuttometer::EventCategory::CSWITCH);
    cs2.qpc_timestamp = trigger.trigger_timestamp_qpc - stuttometer::ms_to_qpc_delta(5.0, qpc_freq);
    cs2.cpu_index = 2;
    cs2.duration_us = 3000;
    cs2.tid = 2001;
    cs2.payload.cswitch.prev_tid = 1002;
    snapshot.push_back(cs2);

    stuttometer::ProviderContext p_ctx;
    p_ctx.kernel_dpc_active = true;
    p_ctx.kernel_cswitch_active = true;

    auto report = correlator.correlate(snapshot, trigger, qpc_freq, p_ctx);

    // SMI gap must NOT be diagnosed because Core 2 had 6ms of preemption
    for (const auto& diag : report.diagnoses) {
        STUTTO_ASSERT(diag.hypothesis != "unprofiled_hardware_or_smi_stall");
    }
    std::cout << "  -> Auto-detect cumulative preemption SMI suppression PASSED.\n";
}

static void test_smi_gap_autodetect_unrelated_core_preemption_does_not_suppress_smi() {
    std::cout << "[TEST] Validating auto-detect SMI is NOT suppressed by preemption on unrelated core...\n";

    const uint64_t qpc_freq = stuttometer::get_qpc_frequency();
    const uint64_t base_qpc = stuttometer::get_current_qpc();

    stuttometer::DriverSymbolResolver driver_resolver;
    stuttometer::CorrelationEngine correlator(driver_resolver);

    stuttometer::TriggerInfo trigger;
    trigger.source = stuttometer::TriggerSource::DXGI_PRESENT_STUTTER;
    trigger.trigger_timestamp_qpc = base_qpc + stuttometer::ms_to_qpc_delta(250.0, qpc_freq);
    trigger.duration_ms = 45.0;
    trigger.target_pid = 0; // Auto-detect mode
    trigger.target_tid = 0;
    trigger.cpu_index = 1; // Trigger on Core 1

    std::vector<stuttometer::EtwEventRecord> snapshot;

    // Two 3ms involuntary preemptions on Core 7 (unrelated to Core 1, cumulative 6ms on Core 7)
    stuttometer::EtwEventRecord cs1{};
    cs1.category = static_cast<uint16_t>(stuttometer::EventCategory::CSWITCH);
    cs1.qpc_timestamp = trigger.trigger_timestamp_qpc - stuttometer::ms_to_qpc_delta(15.0, qpc_freq);
    cs1.cpu_index = 7; // Unrelated Core 7
    cs1.duration_us = 3000;
    cs1.tid = 7001;
    cs1.payload.cswitch.prev_tid = 7002;
    snapshot.push_back(cs1);

    stuttometer::EtwEventRecord cs2{};
    cs2.category = static_cast<uint16_t>(stuttometer::EventCategory::CSWITCH);
    cs2.qpc_timestamp = trigger.trigger_timestamp_qpc - stuttometer::ms_to_qpc_delta(5.0, qpc_freq);
    cs2.cpu_index = 7; // Unrelated Core 7
    cs2.duration_us = 3000;
    cs2.tid = 7003;
    cs2.payload.cswitch.prev_tid = 7004;
    snapshot.push_back(cs2);

    stuttometer::ProviderContext p_ctx;
    p_ctx.kernel_dpc_active = true;
    p_ctx.kernel_cswitch_active = true;

    auto report = correlator.correlate(snapshot, trigger, qpc_freq, p_ctx);

    // SMI stall SHOULD be diagnosed for Core 1 despite Core 7 preemption
    bool has_smi = false;
    for (const auto& diag : report.diagnoses) {
        if (diag.hypothesis == "unprofiled_hardware_or_smi_stall") has_smi = true;
    }
    STUTTO_ASSERT(has_smi);
    std::cout << "  -> Auto-detect unrelated core preemption non-suppression PASSED.\n";
}

static void test_d3d12_pso_compilation_correlation() {
    std::cout << "[TEST] Validating Direct3D 12 PSO Compilation Hypothesis...\n";

    const uint64_t qpc_freq = stuttometer::get_qpc_frequency();
    const uint64_t base_qpc = stuttometer::get_current_qpc();

    stuttometer::DriverSymbolResolver driver_resolver;
    stuttometer::CorrelationEngine correlator(driver_resolver);

    stuttometer::TriggerInfo trigger;
    trigger.source = stuttometer::TriggerSource::DXGI_PRESENT_STUTTER;
    trigger.trigger_timestamp_qpc = base_qpc + stuttometer::ms_to_qpc_delta(250.0, qpc_freq);
    trigger.duration_ms = 45.0;
    trigger.target_pid = 5000;
    trigger.target_tid = 10000;

    std::vector<stuttometer::EtwEventRecord> snapshot;

    // 1. A 35ms D3D12 PSO compilation event on the render thread occurring 5ms before trigger
    stuttometer::EtwEventRecord pso{};
    pso.category = static_cast<uint16_t>(stuttometer::EventCategory::D3D12_PSO_CREATE);
    pso.qpc_timestamp = trigger.trigger_timestamp_qpc - stuttometer::ms_to_qpc_delta(5.0, qpc_freq);
    pso.duration_us = 35000; // 35ms
    pso.pid = 5000;
    pso.tid = 10000;
    pso.auxiliary_data = 0x7FFE12345678ULL;
    pso.flags = stuttometer::EventFlags::D3D12_GRAPHICS_PSO;
    snapshot.push_back(pso);

    // 2. A sub-threshold 2ms PSO creation (should not trigger diagnosis on its own)
    stuttometer::EtwEventRecord pso_sub{};
    pso_sub.category = static_cast<uint16_t>(stuttometer::EventCategory::D3D12_PSO_CREATE);
    pso_sub.qpc_timestamp = trigger.trigger_timestamp_qpc - stuttometer::ms_to_qpc_delta(50.0, qpc_freq);
    pso_sub.duration_us = 2000;
    pso_sub.pid = 5000;
    pso_sub.tid = 10000;
    snapshot.push_back(pso_sub);

    stuttometer::ProviderContext p_ctx;
    p_ctx.user_d3d12_active = true;

    auto report = correlator.correlate(snapshot, trigger, qpc_freq, p_ctx);

    STUTTO_ASSERT(!report.diagnoses.empty());
    STUTTO_ASSERT(report.diagnoses[0].hypothesis == "d3d12_shader_pso_compilation_stall");
    STUTTO_ASSERT(report.diagnoses[0].confidence >= 0.80);
    STUTTO_ASSERT(report.event_counts.d3d12_pso_create == 2);
    std::cout << "  -> Rank 1: " << report.diagnoses[0].hypothesis 
              << " (" << (report.diagnoses[0].confidence * 100.0) << "% confidence) PASSED.\n";
}

static void test_vram_exhaustion_paging_correlation() {
    std::cout << "[TEST] Validating GPU VRAM Exhaustion & PCIe Paging Hypothesis...\n";

    const uint64_t qpc_freq = stuttometer::get_qpc_frequency();
    const uint64_t base_qpc = stuttometer::get_current_qpc();

    stuttometer::DriverSymbolResolver driver_resolver;
    stuttometer::CorrelationEngine correlator(driver_resolver);

    stuttometer::TriggerInfo trigger;
    trigger.source = stuttometer::TriggerSource::DXGI_PRESENT_STUTTER;
    trigger.trigger_timestamp_qpc = base_qpc + stuttometer::ms_to_qpc_delta(250.0, qpc_freq);
    trigger.duration_ms = 45.0;
    trigger.target_pid = 4455;
    trigger.target_tid = 8899;

    std::vector<stuttometer::EtwEventRecord> snapshot;

    // 1. A 45 MB demoted commitment event on target PID occurring 10ms before trigger
    stuttometer::EtwEventRecord vram{};
    vram.category = static_cast<uint16_t>(stuttometer::EventCategory::DXGKRNL_VRAM_PAGING);
    vram.qpc_timestamp = trigger.trigger_timestamp_qpc - stuttometer::ms_to_qpc_delta(10.0, qpc_freq);
    vram.pid = 4455;
    vram.tid = 8899;
    vram.auxiliary_data = 45 * 1024 * 1024ULL; // 45 MB demoted
    vram.flags = stuttometer::EventFlags::VRAM_DEMOTED_COMMITMENT;
    snapshot.push_back(vram);

    // 2. A sub-threshold 2 MB VRAM demotion (should not trigger candidate threshold)
    stuttometer::EtwEventRecord vram_sub{};
    vram_sub.category = static_cast<uint16_t>(stuttometer::EventCategory::DXGKRNL_VRAM_PAGING);
    vram_sub.qpc_timestamp = trigger.trigger_timestamp_qpc - stuttometer::ms_to_qpc_delta(50.0, qpc_freq);
    vram_sub.pid = 4455;
    vram_sub.auxiliary_data = 2 * 1024 * 1024ULL;
    vram_sub.flags = stuttometer::EventFlags::VRAM_DEMOTED_COMMITMENT;
    snapshot.push_back(vram_sub);

    stuttometer::ProviderContext p_ctx;
    p_ctx.user_vram_paging_active = true;

    auto report = correlator.correlate(snapshot, trigger, qpc_freq, p_ctx);

    STUTTO_ASSERT(!report.diagnoses.empty());
    STUTTO_ASSERT(report.diagnoses[0].hypothesis == "vram_exhaustion_paging_stall");
    STUTTO_ASSERT(report.diagnoses[0].confidence >= 0.80);
    STUTTO_ASSERT(report.event_counts.dxgkrnl_vram_paging == 2);
    std::cout << "  -> Rank 1: " << report.diagnoses[0].hypothesis 
              << " (" << (report.diagnoses[0].confidence * 100.0) << "% confidence) PASSED.\n";
}

static void test_gpu_pipeline_stall_suppression_by_vram_candidates() {
    std::cout << "[TEST] Validating gpu_pipeline_stall suppression when VRAM candidates are present...\n";

    const uint64_t qpc_freq = stuttometer::get_qpc_frequency();
    const uint64_t base_qpc = stuttometer::get_current_qpc();

    stuttometer::DriverSymbolResolver driver_resolver;
    stuttometer::CorrelationEngine correlator(driver_resolver);

    stuttometer::TriggerInfo trigger;
    trigger.source = stuttometer::TriggerSource::KERNEL_FRAME_STALL;
    trigger.trigger_timestamp_qpc = base_qpc + stuttometer::ms_to_qpc_delta(250.0, qpc_freq);
    trigger.duration_ms = 50.0;
    trigger.target_pid = 4455;
    trigger.target_tid = 8899;

    std::vector<stuttometer::EtwEventRecord> snapshot;

    stuttometer::EtwEventRecord vram{};
    vram.category = static_cast<uint16_t>(stuttometer::EventCategory::DXGKRNL_VRAM_PAGING);
    vram.qpc_timestamp = trigger.trigger_timestamp_qpc - stuttometer::ms_to_qpc_delta(15.0, qpc_freq);
    vram.pid = 4455;
    vram.tid = 8899;
    vram.auxiliary_data = 30 * 1024 * 1024ULL; // 30 MB demoted
    vram.flags = stuttometer::EventFlags::VRAM_DEMOTED_COMMITMENT;
    snapshot.push_back(vram);

    stuttometer::ProviderContext p_ctx;
    p_ctx.user_vram_paging_active = true;

    auto report = correlator.correlate(snapshot, trigger, qpc_freq, p_ctx);

    // Verify vram_exhaustion_paging_stall is diagnosed and gpu_pipeline_stall is NOT present
    bool has_vram = false;
    bool has_gpu_pipe = false;
    for (const auto& diag : report.diagnoses) {
        if (diag.hypothesis == "vram_exhaustion_paging_stall") has_vram = true;
        if (diag.hypothesis == "gpu_pipeline_stall") has_gpu_pipe = true;
    }
    STUTTO_ASSERT(has_vram);
    STUTTO_ASSERT(!has_gpu_pipe);
    std::cout << "  -> gpu_pipeline_stall suppressed by VRAM paging candidate PASSED.\n";
}

static void test_gpu_pipeline_stall_suppression_by_memory_and_pagefault_candidates() {
    std::cout << "[TEST] Validating gpu_pipeline_stall suppression when memory or page fault candidates are present...\n";

    const uint64_t qpc_freq = stuttometer::get_qpc_frequency();
    const uint64_t base_qpc = stuttometer::get_current_qpc();

    stuttometer::DriverSymbolResolver driver_resolver;
    stuttometer::CorrelationEngine correlator(driver_resolver);

    stuttometer::TriggerInfo trigger;
    trigger.source = stuttometer::TriggerSource::KERNEL_FRAME_STALL;
    trigger.trigger_timestamp_qpc = base_qpc + stuttometer::ms_to_qpc_delta(250.0, qpc_freq);
    trigger.duration_ms = 50.0;
    trigger.target_pid = 4455;
    trigger.target_tid = 8899;

    std::vector<stuttometer::EtwEventRecord> snapshot;

    // Add a 64MB VirtualAlloc candidate
    stuttometer::EtwEventRecord mem{};
    mem.category = static_cast<uint16_t>(stuttometer::EventCategory::MEM_VIRTUAL_ALLOC);
    mem.qpc_timestamp = trigger.trigger_timestamp_qpc - stuttometer::ms_to_qpc_delta(10.0, qpc_freq);
    mem.pid = 4455;
    mem.auxiliary_data = 64 * 1024 * 1024ULL; // 64 MB
    mem.flags = stuttometer::EventFlags::MEM_ALLOC_COMMIT;
    snapshot.push_back(mem);

    stuttometer::ProviderContext p_ctx;
    p_ctx.kernel_pagefault_active = true;

    auto report = correlator.correlate(snapshot, trigger, qpc_freq, p_ctx);

    bool has_mem = false;
    bool has_gpu_pipe = false;
    for (const auto& diag : report.diagnoses) {
        if (diag.hypothesis == "virtual_memory_allocation_stall") has_mem = true;
        if (diag.hypothesis == "gpu_pipeline_stall") has_gpu_pipe = true;
    }
    STUTTO_ASSERT(has_mem);
    STUTTO_ASSERT(!has_gpu_pipe);
    std::cout << "  -> gpu_pipeline_stall suppressed by memory allocation candidate PASSED.\n";
}

static void test_gpu_pipeline_stall_suppression_by_cswitch_candidates() {
    std::cout << "[TEST] Validating gpu_pipeline_stall suppression when CSwitch preemption candidates are present...\n";

    const uint64_t qpc_freq = stuttometer::get_qpc_frequency();
    const uint64_t base_qpc = stuttometer::get_current_qpc();

    stuttometer::DriverSymbolResolver driver_resolver;
    stuttometer::CorrelationEngine correlator(driver_resolver);

    stuttometer::TriggerInfo trigger;
    trigger.source = stuttometer::TriggerSource::KERNEL_FRAME_STALL;
    trigger.trigger_timestamp_qpc = base_qpc + stuttometer::ms_to_qpc_delta(250.0, qpc_freq);
    trigger.duration_ms = 50.0;
    trigger.target_pid = 4455;
    trigger.target_tid = 8899;

    std::vector<stuttometer::EtwEventRecord> snapshot;

    // Add an involuntary context-switch preemption event on target thread (15ms duration >= 5ms threshold)
    stuttometer::EtwEventRecord cs{};
    cs.category = static_cast<uint16_t>(stuttometer::EventCategory::CSWITCH);
    cs.qpc_timestamp = trigger.trigger_timestamp_qpc - stuttometer::ms_to_qpc_delta(10.0, qpc_freq);
    cs.pid = 4455;
    cs.tid = 8899;
    cs.duration_us = 15000; // 15ms preemption
    cs.flags = 0; // Involuntary
    cs.payload.cswitch.prev_tid = 9999;
    cs.payload.cswitch.prev_pid = 1111;
    snapshot.push_back(cs);

    stuttometer::ProviderContext p_ctx;
    p_ctx.kernel_cswitch_active = true;

    auto report = correlator.correlate(snapshot, trigger, qpc_freq, p_ctx);

    bool has_cswitch = false;
    bool has_gpu_pipe = false;
    for (const auto& diag : report.diagnoses) {
        if (diag.hypothesis == "context_switch_interference") has_cswitch = true;
        if (diag.hypothesis == "gpu_pipeline_stall") has_gpu_pipe = true;
    }
    STUTTO_ASSERT(!report.diagnoses.empty());
    STUTTO_ASSERT(report.diagnoses[0].hypothesis == "context_switch_interference");
    STUTTO_ASSERT(report.diagnoses[0].rank == 1);
    STUTTO_ASSERT(has_cswitch);
    STUTTO_ASSERT(!has_gpu_pipe);
    std::cout << "  -> gpu_pipeline_stall suppressed by CSwitch candidate PASSED.\n";
}

static void test_virtual_alloc_stall_correlation() {
    std::cout << "[TEST] Validating VirtualAlloc Commit Stall Hypothesis...\n";

    const uint64_t qpc_freq = stuttometer::get_qpc_frequency();
    const uint64_t base_qpc = stuttometer::get_current_qpc();

    stuttometer::DriverSymbolResolver driver_resolver;
    stuttometer::CorrelationEngine correlator(driver_resolver);

    stuttometer::TriggerInfo trigger;
    trigger.source = stuttometer::TriggerSource::DXGI_PRESENT_STUTTER;
    trigger.trigger_timestamp_qpc = base_qpc + stuttometer::ms_to_qpc_delta(250.0, qpc_freq);
    trigger.duration_ms = 40.0;
    trigger.target_pid = 5000;
    trigger.target_tid = 9000;

    std::vector<stuttometer::EtwEventRecord> snapshot;

    stuttometer::EtwEventRecord valloc{};
    valloc.category = static_cast<uint16_t>(stuttometer::EventCategory::MEM_VIRTUAL_ALLOC);
    valloc.qpc_timestamp = trigger.trigger_timestamp_qpc - stuttometer::ms_to_qpc_delta(8.0, qpc_freq);
    valloc.pid = 5000;
    valloc.tid = 9000;
    valloc.auxiliary_data = 64 * 1024 * 1024ULL; // 64 MB
    valloc.flags = stuttometer::EventFlags::MEM_ALLOC_COMMIT;
    snapshot.push_back(valloc);

    stuttometer::ProviderContext p_ctx;
    p_ctx.kernel_pagefault_active = true;

    auto report = correlator.correlate(snapshot, trigger, qpc_freq, p_ctx);

    STUTTO_ASSERT(!report.diagnoses.empty());
    STUTTO_ASSERT(report.diagnoses[0].hypothesis == "virtual_memory_allocation_stall");
    STUTTO_ASSERT(report.diagnoses[0].confidence >= 0.70);
    STUTTO_ASSERT(report.diagnoses[0].rank == 1);
    STUTTO_ASSERT(report.event_counts.mem_virtual_alloc == 1);
    std::cout << "  -> Rank 1: " << report.diagnoses[0].hypothesis 
              << " (" << (report.diagnoses[0].confidence * 100.0) << "% confidence) PASSED.\n";
}

static void test_working_set_trim_correlation() {
    std::cout << "[TEST] Validating Working Set Out-Swap Trim Stall Hypothesis...\n";

    const uint64_t qpc_freq = stuttometer::get_qpc_frequency();
    const uint64_t base_qpc = stuttometer::get_current_qpc();

    stuttometer::DriverSymbolResolver driver_resolver;
    stuttometer::CorrelationEngine correlator(driver_resolver);

    stuttometer::TriggerInfo trigger;
    trigger.source = stuttometer::TriggerSource::DXGI_PRESENT_STUTTER;
    trigger.trigger_timestamp_qpc = base_qpc + stuttometer::ms_to_qpc_delta(250.0, qpc_freq);
    trigger.duration_ms = 50.0;
    trigger.target_pid = 5000;
    trigger.target_tid = 9000;

    std::vector<stuttometer::EtwEventRecord> snapshot;

    stuttometer::EtwEventRecord wstrim{};
    wstrim.category = static_cast<uint16_t>(stuttometer::EventCategory::MEM_WORKING_SET_TRIM);
    wstrim.qpc_timestamp = trigger.trigger_timestamp_qpc - stuttometer::ms_to_qpc_delta(12.0, qpc_freq);
    wstrim.pid = 5000;
    wstrim.duration_us = 15000; // 15ms duration
    wstrim.auxiliary_data = 16 * 1024 * 1024ULL; // 16 MB trimmed
    wstrim.flags = stuttometer::EventFlags::MEM_WS_TRIM_OUTSWAP;
    snapshot.push_back(wstrim);

    stuttometer::ProviderContext p_ctx;
    p_ctx.kernel_memory_active = true;

    auto report = correlator.correlate(snapshot, trigger, qpc_freq, p_ctx);

    STUTTO_ASSERT(!report.diagnoses.empty());
    STUTTO_ASSERT(report.diagnoses[0].hypothesis == "low_memory_working_set_trim_stall");
    STUTTO_ASSERT(report.diagnoses[0].confidence >= 0.75);
    STUTTO_ASSERT(report.diagnoses[0].rank == 1);
    STUTTO_ASSERT(report.event_counts.mem_working_set_trim == 1);
    std::cout << "  -> Rank 1: " << report.diagnoses[0].hypothesis 
              << " (" << (report.diagnoses[0].confidence * 100.0) << "% confidence) PASSED.\n";
}

static void test_physical_memory_latency_correlation() {
    std::cout << "[TEST] Validating Physical Memory Allocation Latency Hypothesis...\n";

    const uint64_t qpc_freq = stuttometer::get_qpc_frequency();
    const uint64_t base_qpc = stuttometer::get_current_qpc();

    stuttometer::DriverSymbolResolver driver_resolver;
    stuttometer::CorrelationEngine correlator(driver_resolver);

    stuttometer::TriggerInfo trigger;
    trigger.source = stuttometer::TriggerSource::DXGI_PRESENT_STUTTER;
    trigger.trigger_timestamp_qpc = base_qpc + stuttometer::ms_to_qpc_delta(250.0, qpc_freq);
    trigger.duration_ms = 45.0;
    trigger.target_pid = 5000;
    trigger.target_tid = 9000;

    std::vector<stuttometer::EtwEventRecord> snapshot;

    stuttometer::EtwEventRecord phys{};
    phys.category = static_cast<uint16_t>(stuttometer::EventCategory::MEM_PHYSICAL_ALLOC);
    phys.qpc_timestamp = trigger.trigger_timestamp_qpc - stuttometer::ms_to_qpc_delta(5.0, qpc_freq);
    phys.pid = 0;
    phys.duration_us = 4500; // 4.5ms (> 1000us)
    phys.auxiliary_data = 8 * 1024 * 1024ULL; // 8 MB
    phys.flags = stuttometer::EventFlags::MEM_PHYSICAL_CONTIGUOUS;
    snapshot.push_back(phys);

    stuttometer::ProviderContext p_ctx;
    p_ctx.kernel_memory_active = true;

    auto report = correlator.correlate(snapshot, trigger, qpc_freq, p_ctx);

    STUTTO_ASSERT(!report.diagnoses.empty());
    STUTTO_ASSERT(report.diagnoses[0].hypothesis == "physical_memory_allocation_latency");
    STUTTO_ASSERT(report.diagnoses[0].confidence >= 0.60);
    STUTTO_ASSERT(report.diagnoses[0].rank == 1);
    STUTTO_ASSERT(report.event_counts.mem_physical_alloc == 1);
    std::cout << "  -> Rank 1: " << report.diagnoses[0].hypothesis 
              << " (" << (report.diagnoses[0].confidence * 100.0) << "% confidence) PASSED.\n";
}

static void test_correlator_attribution_pipeline_wiring() {
    std::cout << "[TEST] Validating Attribution & Timeline Pipeline Wiring with Modern CorrelateOptions...\n";

    const uint64_t qpc_freq = stuttometer::get_qpc_frequency();
    const uint64_t base_qpc = stuttometer::get_current_qpc();

    stuttometer::DriverSymbolResolver driver_resolver;
    stuttometer::CorrelationEngine correlator(driver_resolver);

    stuttometer::TriggerInfo trigger;
    trigger.source = stuttometer::TriggerSource::DXGI_PRESENT_STUTTER;
    trigger.trigger_timestamp_qpc = base_qpc + stuttometer::ms_to_qpc_delta(250.0, qpc_freq);
    trigger.duration_ms = 45.0;
    trigger.target_pid = 4000;
    trigger.target_tid = 8000;

    std::vector<stuttometer::EtwEventRecord> snapshot;

    // Normal frame before stutter
    stuttometer::EtwEventRecord frame_normal{};
    frame_normal.category = static_cast<uint16_t>(stuttometer::EventCategory::DXGI);
    frame_normal.event_id = 43;
    frame_normal.pid = 4000;
    frame_normal.tid = 8000;
    frame_normal.qpc_timestamp = trigger.trigger_timestamp_qpc - stuttometer::ms_to_qpc_delta(16.67, qpc_freq);
    frame_normal.duration_us = 16000; // 16.0ms
    snapshot.push_back(frame_normal);

    // Trigger frame
    stuttometer::EtwEventRecord frame_trigger{};
    frame_trigger.category = static_cast<uint16_t>(stuttometer::EventCategory::DXGI);
    frame_trigger.event_id = 43;
    frame_trigger.pid = 4000;
    frame_trigger.tid = 8000;
    frame_trigger.qpc_timestamp = trigger.trigger_timestamp_qpc;
    frame_trigger.duration_us = 45000; // 45.0ms
    snapshot.push_back(frame_trigger);

    // Severe DPC spike (3500us > 1000us threshold)
    stuttometer::EtwEventRecord dpc{};
    dpc.category = static_cast<uint16_t>(stuttometer::EventCategory::DPC);
    dpc.qpc_timestamp = trigger.trigger_timestamp_qpc - stuttometer::ms_to_qpc_delta(5.0, qpc_freq);
    dpc.duration_us = 3500;
    dpc.cpu_index = 2;
    dpc.payload.routine_addr = 0xFFFFF80012340000ULL;
    snapshot.push_back(dpc);

    stuttometer::ProviderContext p_ctx;
    p_ctx.kernel_dpc_active = true;

    stuttometer::CorrelateOptions opts{
        .window_pre_ms = 250.0,
        .window_post_ms = 30.0,
        .present_threshold_ms = 16.67,
        .provider_tier = "standard",
        .redact = false
    };

    auto report = correlator.correlate(snapshot, trigger, qpc_freq, opts, p_ctx);

    STUTTO_ASSERT(!report.diagnoses.empty());
    STUTTO_ASSERT(report.diagnoses[0].hypothesis == "dpc_isr_spike");
    STUTTO_ASSERT(report.attribution == stuttometer::AttributionTag::EXTERNAL_CONTENTION);
    STUTTO_ASSERT(report.attribution_pid == 4);
    STUTTO_ASSERT(!report.attribution_process.empty());
    STUTTO_ASSERT(!report.attribution_redacted);

    STUTTO_ASSERT(report.frame_timeline.size() == 2);
    STUTTO_ASSERT(!report.frame_timeline[0].is_trigger_frame);
    STUTTO_ASSERT(!report.frame_timeline[0].is_pacing_stall);
    STUTTO_ASSERT(!report.frame_timeline[0].is_relative_spike);
    STUTTO_ASSERT(report.frame_timeline[1].is_trigger_frame);
    STUTTO_ASSERT(!report.frame_timeline[1].is_pacing_stall); // baseline_avg_ms == 0.0
    STUTTO_ASSERT(report.frame_timeline[1].is_relative_spike);

    std::cout << "  -> Attribution: " << stuttometer::attribution_to_string(report.attribution)
              << " (" << report.attribution_process << " PID " << report.attribution_pid << ") PASSED.\n";
    std::cout << "  -> Frame timeline points retained: " << report.frame_timeline.size() << " PASSED.\n";
}

static void test_cswitch_targeted_autodetect_filtering() {
    std::cout << "[TEST] Validating Targeted CSwitch Auto-Detect Filtering (target_pid != 0, target_tid == 0)...\n";

    const uint64_t qpc_freq = stuttometer::get_qpc_frequency();
    const uint64_t base_qpc = stuttometer::get_current_qpc();

    stuttometer::DriverSymbolResolver driver_resolver;
    stuttometer::CorrelationEngine correlator(driver_resolver);

    stuttometer::TriggerInfo trigger;
    trigger.source = stuttometer::TriggerSource::DXGI_PRESENT_STUTTER;
    trigger.trigger_timestamp_qpc = base_qpc + stuttometer::ms_to_qpc_delta(250.0, qpc_freq);
    trigger.duration_ms = 40.0;
    trigger.target_pid = 1234;
    trigger.target_tid = 0; // Auto-detect threads of PID 1234

    std::vector<stuttometer::EtwEventRecord> snapshot;

    // Involuntary preemption of unrelated background PID 9999
    stuttometer::EtwEventRecord cs_unrelated{};
    cs_unrelated.category = static_cast<uint16_t>(stuttometer::EventCategory::CSWITCH);
    cs_unrelated.qpc_timestamp = trigger.trigger_timestamp_qpc - stuttometer::ms_to_qpc_delta(15.0, qpc_freq);
    cs_unrelated.pid = 9999;
    cs_unrelated.tid = 5555;
    cs_unrelated.duration_us = 15000;
    cs_unrelated.flags = 0; // Involuntary
    cs_unrelated.payload.cswitch.prev_pid = 8888;
    cs_unrelated.payload.cswitch.prev_tid = 7777;
    snapshot.push_back(cs_unrelated);

    stuttometer::ProviderContext p_ctx;
    p_ctx.kernel_cswitch_active = true;

    auto report_unrelated = correlator.correlate(snapshot, trigger, qpc_freq, p_ctx);
    // Should NOT diagnose context_switch_interference because PID 9999 is not target_pid 1234
    for (const auto& diag : report_unrelated.diagnoses) {
        STUTTO_ASSERT(diag.hypothesis != "context_switch_interference");
    }

    // Now add involuntary preemption of target PID 1234
    stuttometer::EtwEventRecord cs_target{};
    cs_target.category = static_cast<uint16_t>(stuttometer::EventCategory::CSWITCH);
    cs_target.qpc_timestamp = trigger.trigger_timestamp_qpc - stuttometer::ms_to_qpc_delta(5.0, qpc_freq);
    cs_target.pid = 1234;
    cs_target.tid = 2222;
    cs_target.duration_us = 12000;
    cs_target.flags = 0; // Involuntary
    cs_target.payload.cswitch.prev_pid = 9999;
    cs_target.payload.cswitch.prev_tid = 5555;
    snapshot.push_back(cs_target);

    auto report_target = correlator.correlate(snapshot, trigger, qpc_freq, p_ctx);
    STUTTO_ASSERT(!report_target.diagnoses.empty());
    STUTTO_ASSERT(report_target.diagnoses[0].hypothesis == "context_switch_interference");
    STUTTO_ASSERT(report_target.diagnoses[0].confidence >= 0.65);

    std::cout << "  -> Targeted CSwitch Auto-Detect filtering PASSED.\n";
}

static void test_cswitch_target_pid_switch_out_regression() {
    std::cout << "[TEST] Validating Target PID CSwitch Switch-Out Regression...\n";

    const uint64_t qpc_freq = stuttometer::get_qpc_frequency();
    const uint64_t base_qpc = stuttometer::get_current_qpc();

    stuttometer::DriverSymbolResolver driver_resolver;
    stuttometer::CorrelationEngine correlator(driver_resolver);

    stuttometer::TriggerInfo trigger{};
    trigger.source = stuttometer::TriggerSource::KERNEL_FRAME_STALL;
    trigger.trigger_timestamp_qpc = base_qpc + stuttometer::ms_to_qpc_delta(250.0, qpc_freq);
    trigger.duration_ms = 40.0;
    trigger.target_pid = 1234;
    trigger.target_tid = 0;

    stuttometer::ProviderContext p_ctx{};
    p_ctx.kernel_cswitch_active = true;
    p_ctx.kernel_dpc_active = true;

    // 1. Outgoing target PID voluntary switch-out preempted by unrelated incoming thread with large wait time.
    //    Must NOT diagnose context_switch_interference using the unrelated incoming thread's duration/flags.
    {
        stuttometer::EtwEventRecord cs{};
        cs.category = static_cast<uint16_t>(stuttometer::EventCategory::CSWITCH);
        cs.qpc_timestamp = trigger.trigger_timestamp_qpc - stuttometer::ms_to_qpc_delta(5.0, qpc_freq);
        cs.pid = 9999; // unrelated incoming
        cs.tid = 5555;
        cs.duration_us = 25000; // unrelated incoming thread's wait time
        cs.flags = stuttometer::EventFlags::CSWITCH_OUT_VOLUNTARY; // target yielded voluntarily
        cs.payload.cswitch.prev_pid = 1234; // target outgoing
        cs.payload.cswitch.prev_tid = 2222;

        auto rep = correlator.correlate({ cs }, trigger, qpc_freq, p_ctx);
        for (const auto& diag : rep.diagnoses) {
            STUTTO_ASSERT(diag.hypothesis != "context_switch_interference");
        }
    }

    // 2. Outgoing target PID involuntary switch-out by unrelated incoming thread (which had waited voluntarily).
    //    Must record an initiation event (duration_us == 0, is_resumption == false) and NOT veto GPU stall.
    {
        stuttometer::EtwEventRecord cs{};
        cs.category = static_cast<uint16_t>(stuttometer::EventCategory::CSWITCH);
        cs.qpc_timestamp = trigger.trigger_timestamp_qpc - stuttometer::ms_to_qpc_delta(5.0, qpc_freq);
        cs.pid = 9999; // unrelated incoming
        cs.tid = 5555;
        cs.duration_us = 25000; // unrelated incoming thread's wait time
        cs.flags = stuttometer::EventFlags::CSWITCH_VOLUNTARY; // incoming waited voluntarily; outgoing was involuntary
        cs.payload.cswitch.prev_pid = 1234; // target outgoing
        cs.payload.cswitch.prev_tid = 2222;

        auto rep = correlator.correlate({ cs }, trigger, qpc_freq, p_ctx);
        bool found_cswitch = false;
        bool found_gpu_stall = false;
        for (const auto& diag : rep.diagnoses) {
            if (diag.hypothesis == "context_switch_interference") {
                found_cswitch = true;
                STUTTO_ASSERT(!diag.evidence.empty());
                STUTTO_ASSERT(diag.evidence[0].duration_us == 0);
                STUTTO_ASSERT(diag.evidence[0].extra_info.find("Preempted TID 2222 for TID 5555") != std::string::npos);
                STUTTO_ASSERT(diag.summary.find("on TID 2222 (switched for TID 5555)") != std::string::npos);
            } else if (diag.hypothesis == "gpu_pipeline_stall") {
                found_gpu_stall = true;
            }
        }
        STUTTO_ASSERT(found_cswitch);
        STUTTO_ASSERT(found_gpu_stall);
    }

    // 3. Intra-process switch (is_target_in && is_target_out): incoming voluntary/short, outgoing involuntary.
    //    Must still capture the involuntary preemption of the outgoing target thread.
    {
        stuttometer::EtwEventRecord cs{};
        cs.category = static_cast<uint16_t>(stuttometer::EventCategory::CSWITCH);
        cs.qpc_timestamp = trigger.trigger_timestamp_qpc - stuttometer::ms_to_qpc_delta(5.0, qpc_freq);
        cs.pid = 1234;
        cs.tid = 2223;
        cs.duration_us = 500;
        cs.flags = stuttometer::EventFlags::CSWITCH_VOLUNTARY;
        cs.payload.cswitch.prev_pid = 1234;
        cs.payload.cswitch.prev_tid = 2222;

        auto rep = correlator.correlate({ cs }, trigger, qpc_freq, p_ctx);
        bool found_cswitch = false;
        for (const auto& diag : rep.diagnoses) {
            if (diag.hypothesis == "context_switch_interference") {
                found_cswitch = true;
                STUTTO_ASSERT(!diag.evidence.empty());
                STUTTO_ASSERT(diag.evidence[0].duration_us == 0);
                STUTTO_ASSERT(diag.summary.find("on TID 2222 (switched for TID 2223)") != std::string::npos);
            }
        }
        STUTTO_ASSERT(found_cswitch);
    }

    std::cout << "  -> Target PID CSwitch Switch-Out Regression PASSED.\n";
}

static void test_dwm_glitch_suppresses_gpu_pipeline_stall() {
    std::cout << "[TEST] Validating DWM Glitch Suppresses GPU Pipeline Stall...\n";

    const uint64_t qpc_freq = stuttometer::get_qpc_frequency();
    const uint64_t base_qpc = stuttometer::get_current_qpc();

    stuttometer::DriverSymbolResolver driver_resolver;
    stuttometer::CorrelationEngine correlator(driver_resolver);

    stuttometer::TriggerInfo trigger;
    trigger.source = stuttometer::TriggerSource::KERNEL_FRAME_STALL;
    trigger.trigger_timestamp_qpc = base_qpc + stuttometer::ms_to_qpc_delta(250.0, qpc_freq);
    trigger.duration_ms = 40.0;
    trigger.target_pid = 1234;
    trigger.target_tid = 5678;

    std::vector<stuttometer::EtwEventRecord> snapshot;

    // Add a DWM glitch event in the snapshot
    stuttometer::EtwEventRecord dwm{};
    dwm.category = static_cast<uint16_t>(stuttometer::EventCategory::DWM_GLITCH);
    dwm.qpc_timestamp = trigger.trigger_timestamp_qpc - stuttometer::ms_to_qpc_delta(10.0, qpc_freq);
    dwm.duration_us = 33000; // 33ms DWM compositor stall
    dwm.auxiliary_data = 1; // glitch type
    snapshot.push_back(dwm);

    stuttometer::ProviderContext p_ctx;
    p_ctx.user_dwm_active = true;

    auto report = correlator.correlate(snapshot, trigger, qpc_freq, p_ctx);

    // dwm_compositor_stall must be diagnosed
    bool has_dwm = false;
    bool has_gpu = false;
    for (const auto& diag : report.diagnoses) {
        if (diag.hypothesis == "dwm_compositor_stall") has_dwm = true;
        if (diag.hypothesis == "gpu_pipeline_stall") has_gpu = true;
    }
    STUTTO_ASSERT(has_dwm);
    STUTTO_ASSERT(!has_gpu); // gpu_pipeline_stall suppressed by DWM candidates!

    std::cout << "  -> DWM compositor stall diagnosed and GPU pipeline stall suppressed PASSED.\n";
}

static void test_monitor_all_glitch_attribution() {
    std::cout << "[TEST] Validating Monitor-All Glitch Attribution (target_pid == 0)...\n";

    stuttometer::DriverSymbolResolver driver_resolver;
    stuttometer::CorrelationEngine correlator(driver_resolver);

    // 1. DWM glitch trigger in monitor-all mode (target_pid == 0)
    stuttometer::TriggerInfo dwm_trigger;
    dwm_trigger.source = stuttometer::TriggerSource::DWM_GLITCH;
    dwm_trigger.trigger_timestamp_qpc = 1000000;
    dwm_trigger.duration_ms = 33.3;
    dwm_trigger.target_pid = 0;
    dwm_trigger.target_tid = 0;

    std::vector<stuttometer::EtwEventRecord> snapshot;
    const uint64_t qpc_freq = stuttometer::get_qpc_frequency();
    stuttometer::ProviderContext p_ctx;

    auto dwm_report = correlator.correlate(snapshot, dwm_trigger, qpc_freq, p_ctx);
    STUTTO_ASSERT(dwm_report.target_process.empty());
    STUTTO_ASSERT(dwm_report.trigger.target_pid == 0);

    // 2. Audio glitch trigger in monitor-all mode (target_pid == 0)
    stuttometer::TriggerInfo audio_trigger;
    audio_trigger.source = stuttometer::TriggerSource::AUDIO_GLITCH;
    audio_trigger.trigger_timestamp_qpc = 1000000;
    audio_trigger.glitch_count = 3;
    audio_trigger.target_pid = 0;
    audio_trigger.target_tid = 0;

    auto audio_report = correlator.correlate(snapshot, audio_trigger, qpc_freq, p_ctx);
    STUTTO_ASSERT(audio_report.target_process.empty());
    STUTTO_ASSERT(audio_report.trigger.target_pid == 0);

    // Also verify TriggerEngine itself produces effective_pid = 0 in monitor-all mode
    // DWM glitch with DWM PID 999
    {
        stuttometer::TriggerConfig trg_cfg;
        stuttometer::TriggerEngine engine(trg_cfg, qpc_freq);
        engine.update_target_pid(0); // Monitor all mode
        bool dwm_fired = engine.on_dwm_glitch(999, 1000, 2, 33.3, 1000000, 0);
        STUTTO_ASSERT(dwm_fired);
        stuttometer::TriggerInfo trg_out{};
        uint64_t from_q = 0, to_q = 0;
        bool polled = engine.poll_state(stuttometer::get_current_qpc() + qpc_freq, trg_out, from_q, to_q);
        STUTTO_ASSERT(polled);
        STUTTO_ASSERT(trg_out.target_pid == 0);
        STUTTO_ASSERT(trg_out.target_tid == 0);
    }

    // Audio glitch with audiodg PID 888
    {
        stuttometer::TriggerConfig trg_cfg;
        trg_cfg.audio_trigger_enabled = true;
        stuttometer::TriggerEngine engine(trg_cfg, qpc_freq);
        engine.update_target_pid(0); // Monitor all mode
        bool audio_fired = engine.on_audio_glitch(888, 1001, 2, 2000000, 0);
        STUTTO_ASSERT(audio_fired);
        stuttometer::TriggerInfo trg_out{};
        uint64_t from_q = 0, to_q = 0;
        bool polled = engine.poll_state(stuttometer::get_current_qpc() + qpc_freq, trg_out, from_q, to_q);
        STUTTO_ASSERT(polled);
        STUTTO_ASSERT(trg_out.target_pid == 0);
        STUTTO_ASSERT(trg_out.target_tid == 0);
    }

    std::cout << "  -> Monitor-all glitch attribution verification PASSED.\n";
}

static void test_gpu_pipeline_stall_dxgi_relative_spike() {
    std::cout << "[TEST] Validating gpu_pipeline_stall on DXGI & Kernel relative spikes...\n";

    const uint64_t qpc_freq = stuttometer::get_qpc_frequency();
    stuttometer::DriverSymbolResolver driver_resolver;
    stuttometer::CorrelationEngine correlator(driver_resolver);

    // 1. Positive case: DXGI_PRESENT_STUTTER with RELATIVE_SPIKE (below static ceiling)
    {
        stuttometer::TriggerInfo trigger{};
        trigger.source = stuttometer::TriggerSource::DXGI_PRESENT_STUTTER;
        trigger.reason = stuttometer::TriggerReason::RELATIVE_SPIKE;
        trigger.duration_ms = 12.3;
        trigger.baseline_fps = 120.0;
        trigger.baseline_avg_ms = 8.33;
        trigger.spike_ratio = 1.48;
        trigger.target_pid = 1234;
        trigger.target_tid = 5678;
        trigger.cpu_index = 2;
        trigger.trigger_timestamp_qpc = stuttometer::get_current_qpc();

        std::vector<stuttometer::EtwEventRecord> snapshot;
        stuttometer::ProviderContext p_ctx;

        auto report = correlator.correlate(snapshot, trigger, qpc_freq, p_ctx);

        STUTTO_ASSERT(!report.diagnoses.empty());
        STUTTO_ASSERT(report.diagnoses[0].hypothesis == "gpu_pipeline_stall");
        STUTTO_ASSERT(report.diagnoses[0].confidence >= 0.50 && report.diagnoses[0].confidence <= 0.81);
        STUTTO_ASSERT(report.diagnoses[0].summary.find("DXGI Present relative spike") != std::string::npos);
        STUTTO_ASSERT(report.diagnoses[0].summary.find("static threshold") == std::string::npos);
        STUTTO_ASSERT(report.diagnoses[0].summary.find("kernel DxgKrnl") == std::string::npos);
        STUTTO_ASSERT(report.diagnoses[0].summary.find("1.5x spike") != std::string::npos);
        STUTTO_ASSERT(!report.diagnoses[0].evidence.empty());
        STUTTO_ASSERT(report.diagnoses[0].evidence[0].extra_info.find("DirectStorage") != std::string::npos);
    }

    // 2. Negative case: Same trigger with DPC candidate -> suppressed
    {
        stuttometer::TriggerInfo trigger{};
        trigger.source = stuttometer::TriggerSource::DXGI_PRESENT_STUTTER;
        trigger.reason = stuttometer::TriggerReason::RELATIVE_SPIKE;
        trigger.duration_ms = 12.3;
        trigger.baseline_fps = 120.0;
        trigger.baseline_avg_ms = 8.33;
        trigger.spike_ratio = 1.48;
        trigger.target_pid = 1234;
        trigger.target_tid = 5678;
        trigger.cpu_index = 2;
        trigger.trigger_timestamp_qpc = stuttometer::get_current_qpc();

        std::vector<stuttometer::EtwEventRecord> snapshot;
        stuttometer::EtwEventRecord dpc{};
        dpc.category = static_cast<uint16_t>(stuttometer::EventCategory::DPC);
        dpc.qpc_timestamp = trigger.trigger_timestamp_qpc - stuttometer::ms_to_qpc_delta(2.0, qpc_freq);
        dpc.duration_us = 3500;
        snapshot.push_back(dpc);

        stuttometer::ProviderContext p_ctx;
        p_ctx.kernel_dpc_active = true;

        auto report = correlator.correlate(snapshot, trigger, qpc_freq, p_ctx);
        STUTTO_ASSERT(!report.diagnoses.empty());
        STUTTO_ASSERT(report.diagnoses[0].hypothesis != "gpu_pipeline_stall");
    }

    // 3. Boundary case: KERNEL_FRAME_STALL with RELATIVE_SPIKE -> unpenalized confidence
    {
        stuttometer::TriggerInfo trigger{};
        trigger.source = stuttometer::TriggerSource::KERNEL_FRAME_STALL;
        trigger.reason = stuttometer::TriggerReason::RELATIVE_SPIKE;
        trigger.duration_ms = 12.3;
        trigger.baseline_fps = 120.0;
        trigger.baseline_avg_ms = 8.33;
        trigger.spike_ratio = 1.48;
        trigger.target_pid = 1234;
        trigger.target_tid = 5678;
        trigger.cpu_index = 2;
        trigger.trigger_timestamp_qpc = stuttometer::get_current_qpc();

        std::vector<stuttometer::EtwEventRecord> snapshot;
        stuttometer::ProviderContext p_ctx;

        auto report = correlator.correlate(snapshot, trigger, qpc_freq, p_ctx);

        STUTTO_ASSERT(!report.diagnoses.empty());
        STUTTO_ASSERT(report.diagnoses[0].hypothesis == "gpu_pipeline_stall");
        const double raw_conf = 0.60 + std::min(12.3 / 100.0, 0.30);
        STUTTO_ASSERT(std::abs(report.diagnoses[0].confidence - raw_conf) < 1e-6);
        STUTTO_ASSERT(report.diagnoses[0].summary.find("kernel DxgKrnl Flip delta") != std::string::npos);
        STUTTO_ASSERT(report.diagnoses[0].summary.find("1.5x spike") != std::string::npos);
    }

    std::cout << "  -> gpu_pipeline_stall DXGI & Kernel relative spike test PASSED.\n";
}

static void test_smi_auto_scaling_and_hardware_vblank() {
    std::cout << "[TEST] Validating SMI gap auto-scaling with high-refresh cadence and hardware_vblank_ms...\n";

    const uint64_t qpc_freq = stuttometer::get_qpc_frequency();
    const uint64_t base_qpc = stuttometer::get_current_qpc();
    stuttometer::DriverSymbolResolver driver_resolver;

    stuttometer::ProviderContext p_active;
    p_active.kernel_dpc_active = true;
    p_active.kernel_cswitch_active = true;
    std::vector<stuttometer::EtwEventRecord> snapshot;

    // 1. auto_scale_smi = true with 240Hz baseline (4.167 ms) -> clamped to 16.67 ms floor
    {
        stuttometer::CorrelatorThresholds thresholds;
        thresholds.auto_scale_smi = true;
        stuttometer::CorrelationEngine correlator(driver_resolver, thresholds);

        stuttometer::TriggerInfo trigger;
        trigger.source = stuttometer::TriggerSource::DXGI_PRESENT_STUTTER;
        trigger.trigger_timestamp_qpc = base_qpc + stuttometer::ms_to_qpc_delta(250.0, qpc_freq);
        trigger.target_pid = 4000;
        trigger.target_tid = 8000;
        trigger.baseline_avg_ms = 4.167; // 240 Hz
        trigger.spike_ratio = 2.4;

        // Sub-floor 10.0 ms (< 16.67 ms floor) -> insufficient evidence (high-refresh noise protection)
        trigger.duration_ms = 10.0;
        auto rep_sub = correlator.correlate(snapshot, trigger, qpc_freq, p_active);
        STUTTO_ASSERT(!rep_sub.diagnoses.empty());
        STUTTO_ASSERT(rep_sub.diagnoses[0].hypothesis == "insufficient_evidence");

        // Over-floor 20.0 ms (>= 16.67 ms floor) -> unprofiled_hardware_or_smi_stall
        trigger.duration_ms = 20.0;
        auto rep_over = correlator.correlate(snapshot, trigger, qpc_freq, p_active);
        STUTTO_ASSERT(!rep_over.diagnoses.empty());
        STUTTO_ASSERT(rep_over.diagnoses[0].hypothesis == "unprofiled_hardware_or_smi_stall");
    }

    // 2. auto_scale_smi = false -> fixed thresholds.smi_severity_threshold_ms (33.3 ms) is honored
    {
        stuttometer::CorrelatorThresholds thresholds;
        thresholds.auto_scale_smi = false;
        thresholds.smi_severity_threshold_ms = 33.3;
        stuttometer::CorrelationEngine correlator(driver_resolver, thresholds);

        stuttometer::TriggerInfo trigger;
        trigger.source = stuttometer::TriggerSource::DXGI_PRESENT_STUTTER;
        trigger.trigger_timestamp_qpc = base_qpc + stuttometer::ms_to_qpc_delta(250.0, qpc_freq);
        trigger.target_pid = 4000;
        trigger.target_tid = 8000;
        trigger.baseline_avg_ms = 4.167; // 240 Hz

        // 10.0 ms stall is < 33.3 ms -> does not trip SMI
        trigger.duration_ms = 10.0;
        auto rep_10ms = correlator.correlate(snapshot, trigger, qpc_freq, p_active);
        STUTTO_ASSERT(!rep_10ms.diagnoses.empty());
        STUTTO_ASSERT(rep_10ms.diagnoses[0].hypothesis == "insufficient_evidence");

        // 35.0 ms stall is >= 33.3 ms -> trips SMI
        trigger.duration_ms = 35.0;
        auto rep_35ms = correlator.correlate(snapshot, trigger, qpc_freq, p_active);
        STUTTO_ASSERT(!rep_35ms.diagnoses.empty());
        STUTTO_ASSERT(rep_35ms.diagnoses[0].hypothesis == "unprofiled_hardware_or_smi_stall");
    }

    // 3. Fallback to report.hardware_vblank_ms when trigger.baseline_avg_ms == 0.0
    {
        stuttometer::CorrelatorThresholds thresholds;
        thresholds.auto_scale_smi = true;
        stuttometer::CorrelationEngine correlator(driver_resolver, thresholds);

        stuttometer::TriggerInfo trigger;
        trigger.source = stuttometer::TriggerSource::DXGI_PRESENT_STUTTER;
        trigger.trigger_timestamp_qpc = base_qpc + stuttometer::ms_to_qpc_delta(250.0, qpc_freq);
        trigger.target_pid = 4000;
        trigger.target_tid = 8000;
        trigger.baseline_avg_ms = 0.0; // No baseline available

        stuttometer::CorrelateOptions opts;
        opts.hardware_vblank_ms = 16.67; // 60 Hz fallback -> threshold is max(16.67, 2 * 16.67) = 33.34 ms

        // Sub-threshold 30.0 ms (< 33.34 ms) -> insufficient evidence
        trigger.duration_ms = 30.0;
        auto rep_30ms = correlator.correlate(snapshot, trigger, qpc_freq, opts, p_active);
        STUTTO_ASSERT(!rep_30ms.diagnoses.empty());
        STUTTO_ASSERT(rep_30ms.diagnoses[0].hypothesis == "insufficient_evidence");

        // Over-threshold 35.0 ms (>= 33.34 ms) -> unprofiled_hardware_or_smi_stall
        trigger.duration_ms = 35.0;
        auto rep_35ms = correlator.correlate(snapshot, trigger, qpc_freq, opts, p_active);
        STUTTO_ASSERT(!rep_35ms.diagnoses.empty());
        STUTTO_ASSERT(rep_35ms.diagnoses[0].hypothesis == "unprofiled_hardware_or_smi_stall");
    }

    std::cout << "  -> SMI auto-scaling with high-refresh cadence and hardware_vblank_ms PASSED.\n";
}

static void test_meets_min_severity_matrix() {
    std::cout << "[TEST] Validating meets_min_severity 3x3 Truth Matrix...\n";

    using stuttometer::MetricSeverity;
    using stuttometer::ReportSeverity;
    using stuttometer::meets_min_severity;

    // ReportSeverity::ALL accepts all
    STUTTO_ASSERT(meets_min_severity(MetricSeverity::NORMAL, ReportSeverity::ALL) == true);
    STUTTO_ASSERT(meets_min_severity(MetricSeverity::WARNING, ReportSeverity::ALL) == true);
    STUTTO_ASSERT(meets_min_severity(MetricSeverity::DANGER, ReportSeverity::ALL) == true);

    // ReportSeverity::WARNING accepts WARNING and DANGER, rejects NORMAL
    STUTTO_ASSERT(meets_min_severity(MetricSeverity::NORMAL, ReportSeverity::WARNING) == false);
    STUTTO_ASSERT(meets_min_severity(MetricSeverity::WARNING, ReportSeverity::WARNING) == true);
    STUTTO_ASSERT(meets_min_severity(MetricSeverity::DANGER, ReportSeverity::WARNING) == true);

    // ReportSeverity::DANGER accepts DANGER only
    STUTTO_ASSERT(meets_min_severity(MetricSeverity::NORMAL, ReportSeverity::DANGER) == false);
    STUTTO_ASSERT(meets_min_severity(MetricSeverity::WARNING, ReportSeverity::DANGER) == false);
    STUTTO_ASSERT(meets_min_severity(MetricSeverity::DANGER, ReportSeverity::DANGER) == true);

    std::cout << "  -> meets_min_severity 3x3 Truth Matrix PASSED.\n";
}

static void test_classify_severity_allocation_free() {
    std::cout << "[TEST] Validating classify_severity Zero-Allocation Invariant...\n";

    using stuttometer::TriggerInfo;
    using stuttometer::TriggerSource;
    using stuttometer::TriggerReason;
    using stuttometer::MetricSeverity;

    TriggerInfo trig{};
    trig.source = TriggerSource::DXGI_PRESENT_STUTTER;
    trig.duration_ms = 45.0;
    trig.baseline_avg_ms = 16.67;
    trig.spike_ratio = 2.7;

    g_allocation_detected = false;
    g_disallow_allocations = true;

    for (int i = 0; i < 100; ++i) {
        // Test branch: has_baseline with spike_ratio >= 3.0 (DANGER)
        trig.spike_ratio = 3.5;
        trig.baseline_avg_ms = 16.67;
        auto sev1 = stuttometer::classify_severity(trig, 16.67);
        (void)sev1;

        // Test branch: has_baseline with spike_ratio >= 2.0 (WARNING)
        trig.spike_ratio = 2.2;
        auto sev2 = stuttometer::classify_severity(trig, 16.67);
        (void)sev2;

        // Test branch: has_baseline with spike_ratio < 2.0 (NORMAL)
        trig.spike_ratio = 1.2;
        auto sev3 = stuttometer::classify_severity(trig, 16.67);
        (void)sev3;

        // Test branch: audio glitch (DANGER)
        trig.source = TriggerSource::AUDIO_GLITCH;
        auto sev4 = stuttometer::classify_severity(trig, 16.67);
        (void)sev4;
        trig.source = TriggerSource::DXGI_PRESENT_STUTTER;

        // Test branch: no baseline (fallback) -> DANGER (>= 3.0 * ref)
        trig.baseline_avg_ms = 0.0;
        trig.spike_ratio = 0.0;
        trig.duration_ms = 60.0;
        auto sev5 = stuttometer::classify_severity(trig, 16.67);
        (void)sev5;

        // Test branch: no baseline (fallback) -> WARNING (>= 1.5 * ref)
        trig.duration_ms = 30.0;
        auto sev6 = stuttometer::classify_severity(trig, 16.67);
        (void)sev6;

        // Test branch: no baseline (fallback) -> NORMAL (< 1.5 * ref)
        trig.duration_ms = 18.0;
        auto sev7 = stuttometer::classify_severity(trig, 16.67);
        (void)sev7;

        // Test branch: cadence judder
        trig.reason = TriggerReason::CADENCE_JUDDER;
        auto sev8 = stuttometer::classify_severity(trig, 16.67);
        (void)sev8;
        trig.reason = TriggerReason::NONE;
    }

    g_disallow_allocations = false;
    STUTTO_ASSERT(!g_allocation_detected);
    std::cout << "  -> classify_severity 100 iterations 0 heap allocations PASSED.\n";
}

static void test_danger_invariants() {
    std::cout << "[TEST] Validating DANGER Invariants & Gate Bypass...\n";

    using stuttometer::TriggerInfo;
    using stuttometer::TriggerSource;
    using stuttometer::TriggerReason;
    using stuttometer::MetricSeverity;
    using stuttometer::ReportSeverity;
    using stuttometer::meets_min_severity;

    // Invariant 1: Audio glitches always classify as DANGER, under any baseline / duration condition
    {
        TriggerInfo audio_trig{};
        audio_trig.source = TriggerSource::AUDIO_GLITCH;
        audio_trig.duration_ms = 0.5;
        audio_trig.baseline_avg_ms = 0.0;
        audio_trig.spike_ratio = 0.0;
        audio_trig.glitch_count = 1;

        MetricSeverity sev = stuttometer::classify_severity(audio_trig);
        STUTTO_ASSERT(sev == MetricSeverity::DANGER);

        // Never filtered by any severity gate:
        STUTTO_ASSERT(meets_min_severity(sev, ReportSeverity::ALL) == true);
        STUTTO_ASSERT(meets_min_severity(sev, ReportSeverity::WARNING) == true);
        STUTTO_ASSERT(meets_min_severity(sev, ReportSeverity::DANGER) == true);

        // Even with positive baseline / tiny duration
        audio_trig.baseline_avg_ms = 16.67;
        audio_trig.spike_ratio = 0.1;
        STUTTO_ASSERT(stuttometer::classify_severity(audio_trig) == MetricSeverity::DANGER);
    }

    // Invariant 2: spike_ratio >= 3.0 with baseline always yields DANGER
    {
        TriggerInfo spike_trig{};
        spike_trig.source = TriggerSource::DXGI_PRESENT_STUTTER;
        spike_trig.baseline_avg_ms = 16.67;
        spike_trig.spike_ratio = 3.0; // Exact threshold
        STUTTO_ASSERT(stuttometer::classify_severity(spike_trig) == MetricSeverity::DANGER);

        spike_trig.spike_ratio = 5.0;
        STUTTO_ASSERT(stuttometer::classify_severity(spike_trig) == MetricSeverity::DANGER);
    }

    // Invariant 3: duration >= 3.0 * ref in fallback yields DANGER
    {
        TriggerInfo fallback_trig{};
        fallback_trig.source = TriggerSource::DXGI_PRESENT_STUTTER;
        fallback_trig.baseline_avg_ms = 0.0;
        fallback_trig.spike_ratio = 0.0;
        const double ref = 16.67;

        fallback_trig.duration_ms = 3.0 * ref; // Exact threshold (50.01 ms)
        STUTTO_ASSERT(stuttometer::classify_severity(fallback_trig, ref) == MetricSeverity::DANGER);

        fallback_trig.duration_ms = 100.0;
        STUTTO_ASSERT(stuttometer::classify_severity(fallback_trig, ref) == MetricSeverity::DANGER);
    }

    std::cout << "  -> DANGER Invariants & Gate Bypass PASSED.\n";
}

static void test_software_coverage_etw_loss_gate() {
    std::cout << "[TEST] Validating software coverage drops to 0.0 and caps confidence when ETW events are lost...\n";

    const uint64_t qpc_freq = stuttometer::get_qpc_frequency();
    stuttometer::DriverSymbolResolver driver_resolver;
    stuttometer::CorrelationEngine correlator(driver_resolver);

    stuttometer::TriggerInfo trigger{};
    trigger.source = stuttometer::TriggerSource::KERNEL_FRAME_STALL;
    trigger.duration_ms = 50.0;
    trigger.target_pid = 1234;
    trigger.target_tid = 5678;
    trigger.trigger_timestamp_qpc = stuttometer::get_current_qpc();

    std::vector<stuttometer::EtwEventRecord> snapshot;

    // 1. Loss-free: full tier coverage (5/5 active -> 1.0)
    stuttometer::ProviderContext p_clean{};
    p_clean.kernel_dpc_active = true;
    p_clean.kernel_cswitch_active = true;
    p_clean.kernel_disk_active = true;
    p_clean.user_dwm_active = true;
    p_clean.user_vram_paging_active = true;
    p_clean.etw_events_lost = 0;
    p_clean.etw_buffers_lost = 0;

    auto rep_clean = correlator.correlate(snapshot, trigger, qpc_freq, p_clean);
    STUTTO_ASSERT(!rep_clean.diagnoses.empty());
    STUTTO_ASSERT(rep_clean.diagnoses[0].hypothesis == "gpu_pipeline_stall");
    const double raw_conf = 0.60 + std::min(50.0 / 100.0, 0.30); // 0.90
    // clean coverage = 1.0 -> confidence = raw_conf * (0.5 + 0.5 * 1.0) = 0.90
    STUTTO_ASSERT(std::abs(rep_clean.diagnoses[0].confidence - raw_conf) < 1e-4);

    // 2. Loss-laden: etw_events_lost_delta > 0 -> software_coverage = 0.0 -> confidence = max(0.50, 0.90 * 0.5) = 0.50
    stuttometer::ProviderContext p_loss = p_clean;
    p_loss.etw_events_lost = 9766;
    p_loss.etw_events_lost_delta = 9766;

    auto rep_loss = correlator.correlate(snapshot, trigger, qpc_freq, p_loss);
    STUTTO_ASSERT(!rep_loss.diagnoses.empty());
    STUTTO_ASSERT(rep_loss.diagnoses[0].hypothesis == "gpu_pipeline_stall");
    STUTTO_ASSERT(std::abs(rep_loss.diagnoses[0].confidence - 0.50) < 1e-4);

    std::cout << "  -> software coverage ETW loss gate PASSED.\n";
}

static void test_gpu_pipeline_stall_suppression_by_cumulative_cswitch() {
    std::cout << "[TEST] Validating gpu_pipeline_stall suppression when cumulative sub-threshold CSwitches are present...\n";

    const uint64_t qpc_freq = stuttometer::get_qpc_frequency();
    stuttometer::DriverSymbolResolver driver_resolver;
    stuttometer::CorrelationEngine correlator(driver_resolver);

    stuttometer::TriggerInfo trigger{};
    trigger.source = stuttometer::TriggerSource::KERNEL_FRAME_STALL;
    trigger.duration_ms = 50.0;
    trigger.target_pid = 1234;
    trigger.target_tid = 5678;
    trigger.trigger_timestamp_qpc = stuttometer::get_current_qpc();

    std::vector<stuttometer::EtwEventRecord> snapshot;

    // Twelve 1.5ms involuntary CSwitches on target thread (each < 5ms threshold, but total = 18.0ms >= 5ms)
    for (int i = 0; i < 12; ++i) {
        stuttometer::EtwEventRecord cs{};
        cs.category = static_cast<uint16_t>(stuttometer::EventCategory::CSWITCH);
        cs.qpc_timestamp = trigger.trigger_timestamp_qpc - stuttometer::ms_to_qpc_delta(20.0 - i, qpc_freq);
        cs.pid = 1234;
        cs.tid = 5678;
        cs.duration_us = 1500;
        cs.flags = 0; // Involuntary
        cs.payload.cswitch.prev_pid = 9999;
        cs.payload.cswitch.prev_tid = 8888;
        snapshot.push_back(cs);
    }

    stuttometer::ProviderContext p_ctx{};
    p_ctx.kernel_dpc_active = true;
    p_ctx.kernel_cswitch_active = true;

    auto report = correlator.correlate(snapshot, trigger, qpc_freq, p_ctx);

    // gpu_pipeline_stall MUST be suppressed by the 18ms of cumulative preemption
    for (const auto& diag : report.diagnoses) {
        STUTTO_ASSERT(diag.hypothesis != "gpu_pipeline_stall");
    }

    std::cout << "  -> gpu_pipeline_stall suppression by cumulative CSwitch PASSED.\n";
}

static void test_gpu_pipeline_stall_software_veto_dominance() {
    std::cout << "[TEST] Validating gpu_pipeline_stall software veto dominance (F3)...\n";

    const uint64_t qpc_freq = stuttometer::get_qpc_frequency();
    const uint64_t base_qpc = stuttometer::get_current_qpc();
    stuttometer::DriverSymbolResolver driver_resolver;
    stuttometer::CorrelationEngine correlator(driver_resolver);

    stuttometer::TriggerInfo trigger{};
    trigger.source = stuttometer::TriggerSource::DXGI_PRESENT_STUTTER;
    trigger.reason = stuttometer::TriggerReason::STATIC_THRESHOLD;
    trigger.trigger_timestamp_qpc = base_qpc + stuttometer::ms_to_qpc_delta(250.0, qpc_freq);
    trigger.duration_ms = 40.0;
    trigger.target_pid = 4000;
    trigger.target_tid = 8000;

    stuttometer::ProviderContext p_ctx{};
    p_ctx.kernel_dpc_active = true;

    // 1. Non-dominant ISR candidate: 600 us (>= 500 us isr_threshold, but < 2.0 * min(dpc, isr) = 1000 us)
    // Both dpc_isr_spike and gpu_pipeline_stall should be emitted
    {
        std::vector<stuttometer::EtwEventRecord> snapshot;
        stuttometer::EtwEventRecord isr{};
        isr.category = static_cast<uint16_t>(stuttometer::EventCategory::ISR);
        isr.qpc_timestamp = trigger.trigger_timestamp_qpc - stuttometer::ms_to_qpc_delta(5.0, qpc_freq);
        isr.duration_us = 600; // 0.6 ms
        isr.cpu_index = 0;
        isr.payload.routine_addr = 0xFFFFF80012340000ULL;
        snapshot.push_back(isr);

        auto rep = correlator.correlate(snapshot, trigger, qpc_freq, p_ctx);
        bool found_gpu_stall = false;
        bool found_dpc_spike = false;
        for (const auto& diag : rep.diagnoses) {
            if (diag.hypothesis == "gpu_pipeline_stall") {
                found_gpu_stall = true;
                STUTTO_ASSERT(diag.confidence >= 0.50);
            }
            if (diag.hypothesis == "dpc_isr_spike") {
                found_dpc_spike = true;
            }
        }
        STUTTO_ASSERT(found_dpc_spike);
        STUTTO_ASSERT(found_gpu_stall);
    }

    // 2. Dominant DPC candidate: 2500 us (>= 2.0 * min(dpc, isr) = 1000 us)
    // gpu_pipeline_stall MUST be vetoed/suppressed
    {
        std::vector<stuttometer::EtwEventRecord> snapshot;
        stuttometer::EtwEventRecord dpc{};
        dpc.category = static_cast<uint16_t>(stuttometer::EventCategory::DPC);
        dpc.qpc_timestamp = trigger.trigger_timestamp_qpc - stuttometer::ms_to_qpc_delta(5.0, qpc_freq);
        dpc.duration_us = 2500; // 2.5 ms
        dpc.cpu_index = 0;
        dpc.payload.routine_addr = 0xFFFFF80012340000ULL;
        snapshot.push_back(dpc);

        auto rep = correlator.correlate(snapshot, trigger, qpc_freq, p_ctx);
        bool found_gpu_stall = false;
        bool found_dpc_spike = false;
        for (const auto& diag : rep.diagnoses) {
            if (diag.hypothesis == "gpu_pipeline_stall") {
                found_gpu_stall = true;
            }
            if (diag.hypothesis == "dpc_isr_spike") {
                found_dpc_spike = true;
            }
        }
        STUTTO_ASSERT(found_dpc_spike);
        STUTTO_ASSERT(!found_gpu_stall);
    }

    std::cout << "  -> gpu_pipeline_stall software veto dominance (F3) PASSED.\n";
}

namespace {

static std::vector<stuttometer::EtwEventRecord> make_synthetic_timeline(
    uint32_t pid,
    uint32_t tid,
    uint64_t trigger_qpc,
    uint64_t qpc_freq,
    double baseline_ms,
    double stall_dur_ms,
    const std::vector<double>& post_durs_ms
) {
    std::vector<stuttometer::EtwEventRecord> records;
    const uint64_t base_interval_ticks = stuttometer::ms_to_qpc_delta(baseline_ms > 0.0 ? baseline_ms : 16.67, qpc_freq);

    // Pre-frames
    for (size_t i = 8; i > 0; --i) {
        stuttometer::EtwEventRecord rec{};
        rec.category = static_cast<uint16_t>(stuttometer::EventCategory::DXGI);
        rec.event_id = 43;
        rec.pid = pid;
        rec.tid = tid;
        rec.duration_us = static_cast<uint32_t>((baseline_ms > 0.0 ? baseline_ms : 16.67) * 1000.0);
        rec.qpc_timestamp = trigger_qpc - (i * base_interval_ticks);
        records.push_back(rec);
    }

    // Anchor frame at trigger_qpc
    stuttometer::EtwEventRecord anchor{};
    anchor.category = static_cast<uint16_t>(stuttometer::EventCategory::DXGI);
    anchor.event_id = 43;
    anchor.pid = pid;
    anchor.tid = tid;
    anchor.duration_us = static_cast<uint32_t>(stall_dur_ms * 1000.0);
    anchor.qpc_timestamp = trigger_qpc;
    records.push_back(anchor);

    // Post-frames
    uint64_t cur_qpc = trigger_qpc;
    for (double post_ms : post_durs_ms) {
        const uint64_t post_interval = stuttometer::ms_to_qpc_delta(post_ms, qpc_freq);
        cur_qpc += post_interval;
        stuttometer::EtwEventRecord rec{};
        rec.category = static_cast<uint16_t>(stuttometer::EventCategory::DXGI);
        rec.event_id = 43;
        rec.pid = pid;
        rec.tid = tid;
        rec.duration_us = static_cast<uint32_t>(post_ms * 1000.0);
        rec.qpc_timestamp = cur_qpc;
        records.push_back(rec);
    }

    return records;
}

} // namespace

static void test_event_context_eligibility_fallbacks() {
    std::cout << "[TEST] Validating EventContext eligibility gates & fallbacks...\n";
    const uint64_t qpc_freq = stuttometer::get_qpc_frequency();
    const uint64_t base_qpc = 1000000000ULL;
    const uint32_t pid = 7788;
    const uint32_t tid = 9911;

    stuttometer::DriverSymbolResolver resolver;
    stuttometer::CorrelationEngine correlator(resolver);
    stuttometer::CorrelateOptions opts;

    // Case 1: Non-frame source (DWM_GLITCH)
    {
        stuttometer::TriggerInfo trig{};
        trig.source = stuttometer::TriggerSource::DWM_GLITCH;
        trig.reason = stuttometer::TriggerReason::DWM_COMPOSITOR_GLITCH;
        trig.trigger_timestamp_qpc = base_qpc;
        trig.duration_ms = 150.0;
        trig.baseline_avg_ms = 16.67;
        trig.target_pid = pid;
        auto snap = make_synthetic_timeline(pid, tid, base_qpc, qpc_freq, 16.67, 150.0, {16.67, 16.67, 16.67, 16.67});
        auto rep = correlator.correlate(snap, trig, qpc_freq, opts);
        STUTTO_ASSERT(rep.event_context.classification == stuttometer::EventContextClass::UNCLASSIFIED);
        STUTTO_ASSERT(rep.event_context.confidence == 0.0);
        STUTTO_ASSERT(rep.event_context.policy_applied == false);
    }

    // Case 2: Sub-PROBE_MIN_DURATION_MS stall (14ms < 15ms)
    {
        stuttometer::TriggerInfo trig{};
        trig.source = stuttometer::TriggerSource::DXGI_PRESENT_STUTTER;
        trig.reason = stuttometer::TriggerReason::RELATIVE_SPIKE;
        trig.trigger_timestamp_qpc = base_qpc;
        trig.duration_ms = stuttometer::transition_thresholds::PROBE_MIN_DURATION_MS - 1.0;
        trig.baseline_avg_ms = 1.0;
        trig.target_pid = pid;
        auto snap = make_synthetic_timeline(pid, tid, base_qpc, qpc_freq, 1.0, trig.duration_ms, {1.0, 1.0, 1.0, 1.0});
        auto rep = correlator.correlate(snap, trig, qpc_freq, opts);
        STUTTO_ASSERT(rep.event_context.classification == stuttometer::EventContextClass::UNCLASSIFIED);
        STUTTO_ASSERT(rep.event_context.confidence == 0.0);
        STUTTO_ASSERT(rep.event_context.policy_applied == false);
    }

    // Case 3: Duration < PROBE_MIN_BASELINE_MULT * baseline (e.g. 40ms with baseline 20ms -> 2x < 3x)
    {
        stuttometer::TriggerInfo trig{};
        trig.source = stuttometer::TriggerSource::DXGI_PRESENT_STUTTER;
        trig.reason = stuttometer::TriggerReason::RELATIVE_SPIKE;
        trig.trigger_timestamp_qpc = base_qpc;
        trig.duration_ms = 40.0;
        trig.baseline_avg_ms = 20.0;
        trig.target_pid = pid;
        auto snap = make_synthetic_timeline(pid, tid, base_qpc, qpc_freq, 20.0, 40.0, {20.0, 20.0, 20.0, 20.0});
        auto rep = correlator.correlate(snap, trig, qpc_freq, opts);
        STUTTO_ASSERT(rep.event_context.classification == stuttometer::EventContextClass::UNCLASSIFIED);
        STUTTO_ASSERT(rep.event_context.confidence == 0.0);
        STUTTO_ASSERT(rep.event_context.policy_applied == false);
    }

    // Case 4: Monitor-all degradation (target_pid == 0)
    {
        stuttometer::TriggerInfo trig{};
        trig.source = stuttometer::TriggerSource::DXGI_PRESENT_STUTTER;
        trig.reason = stuttometer::TriggerReason::RELATIVE_SPIKE;
        trig.trigger_timestamp_qpc = base_qpc;
        trig.duration_ms = 200.0;
        trig.baseline_avg_ms = 16.67;
        trig.target_pid = 0;
        auto snap = make_synthetic_timeline(pid, tid, base_qpc, qpc_freq, 16.67, 200.0, {16.67, 16.67, 16.67, 16.67});
        auto rep = correlator.correlate(snap, trig, qpc_freq, opts);
        STUTTO_ASSERT(rep.event_context.classification == stuttometer::EventContextClass::UNCLASSIFIED);
        STUTTO_ASSERT(rep.event_context.confidence == 0.0);
        STUTTO_ASSERT(rep.event_context.policy_applied == false);
    }

    // Case 5: Empty timeline (no DXGI frames in snapshot)
    {
        stuttometer::TriggerInfo trig{};
        trig.source = stuttometer::TriggerSource::DXGI_PRESENT_STUTTER;
        trig.reason = stuttometer::TriggerReason::RELATIVE_SPIKE;
        trig.trigger_timestamp_qpc = base_qpc;
        trig.duration_ms = 200.0;
        trig.baseline_avg_ms = 16.67;
        trig.target_pid = pid;
        std::vector<stuttometer::EtwEventRecord> empty_snap;
        auto rep = correlator.correlate(empty_snap, trig, qpc_freq, opts);
        STUTTO_ASSERT(rep.event_context.classification == stuttometer::EventContextClass::UNCLASSIFIED);
        STUTTO_ASSERT(rep.event_context.confidence == 0.0);
        STUTTO_ASSERT(rep.event_context.policy_applied == false);
    }

    std::cout << "  -> EventContext eligibility gates & fallbacks PASSED.\n";
}

static void test_event_context_rule2_impulse_terminal_override() {
    std::cout << "[TEST] Validating Rule 2: S1a impulse return confirmed terminal override (with heavy I/O)...\n";
    const uint64_t qpc_freq = stuttometer::get_qpc_frequency();
    const uint64_t base_qpc = 1000000000ULL;
    const uint32_t pid = 7788;
    const uint32_t tid = 9911;

    stuttometer::DriverSymbolResolver resolver;
    stuttometer::CorrelationEngine correlator(resolver);
    stuttometer::CorrelateOptions opts;

    stuttometer::TriggerInfo trig{};
    trig.source = stuttometer::TriggerSource::DXGI_PRESENT_STUTTER;
    trig.reason = stuttometer::TriggerReason::RELATIVE_SPIKE;
    trig.trigger_timestamp_qpc = base_qpc;
    trig.duration_ms = 200.0; // >= 100ms, >= 8x 16.67
    trig.baseline_avg_ms = 16.67;
    trig.target_pid = pid;
    trig.target_tid = tid;

    // Post samples cleanly return to baseline (6 samples at 16.67ms)
    auto snap = make_synthetic_timeline(pid, tid, base_qpc, qpc_freq, 16.67, 200.0, {16.67, 16.67, 16.67, 16.67, 16.67, 16.67});

    // Add heavy target I/O into snapshot (50 events, 1MB each = 50MB, with 20 post-trigger events = 40% >= 25%)
    for (size_t i = 0; i < 50; ++i) {
        stuttometer::EtwEventRecord disk{};
        disk.category = static_cast<uint16_t>(stuttometer::EventCategory::DISK);
        disk.pid = pid;
        disk.tid = tid;
        disk.auxiliary_data = 1024ULL * 1024ULL; // 1 MB
        disk.duration_us = 5000;
        if (i < 30) {
            disk.qpc_timestamp = base_qpc - ((30 - i) * 10000ULL);
        } else {
            disk.qpc_timestamp = base_qpc + ((i - 30 + 1) * 10000ULL);
        }
        snap.push_back(disk);
    }

    auto rep = correlator.correlate(snap, trig, qpc_freq, opts);
    STUTTO_ASSERT(rep.event_context.classification == stuttometer::EventContextClass::GAMEPLAY);
    STUTTO_ASSERT(rep.event_context.impulse_confirmed == true);
    STUTTO_ASSERT(rep.event_context.policy_applied == false);

    std::cout << "  -> Rule 2: S1a impulse return confirmed terminal override PASSED.\n";
}

static void test_event_context_rule3_d4_branches() {
    std::cout << "[TEST] Validating Rule 3 / D4 dominant stutter evidence branches (A and B)...\n";
    const uint64_t qpc_freq = stuttometer::get_qpc_frequency();
    const uint64_t base_qpc = 1000000000ULL;
    const uint32_t pid = 7788;
    const uint32_t tid = 9911;
    const uint8_t cpu_core = 2;

    stuttometer::DriverSymbolResolver resolver;
    stuttometer::CorrelationEngine correlator(resolver);
    stuttometer::CorrelateOptions opts;

    stuttometer::TriggerInfo trig{};
    trig.source = stuttometer::TriggerSource::DXGI_PRESENT_STUTTER;
    trig.reason = stuttometer::TriggerReason::RELATIVE_SPIKE;
    trig.trigger_timestamp_qpc = base_qpc;
    trig.duration_ms = 200.0;
    trig.baseline_avg_ms = 16.67;
    trig.target_pid = pid;
    trig.target_tid = tid;
    trig.cpu_index = cpu_core;

    // Branch A1: Dominant in-gap core-affine DPC evidence (>= 2.0x threshold) + unstable post timeline (dispersion > 0.25)
    {
        // Widely varying post samples [10.0, 50.0, 12.0, 65.0, 15.0, 70.0] ensuring dispersion > 0.25
        auto snap = make_synthetic_timeline(pid, tid, base_qpc, qpc_freq, 16.67, 200.0, {10.0, 50.0, 12.0, 65.0, 15.0, 70.0});

        // In-gap core-affine dominant DPC: offset -10ms (gap is [-200ms, 0ms])
        // Boundary: VETO_DOMINANCE_FACTOR (2.0) * min(dpc_threshold_us (1000), isr_threshold_us (1000)) = 2000 us.
        // Use 2100 us (> 2000 us) to test dominance.
        stuttometer::EtwEventRecord dpc{};
        dpc.category = static_cast<uint16_t>(stuttometer::EventCategory::DPC);
        dpc.cpu_index = cpu_core;
        dpc.duration_us = 2100;
        dpc.qpc_timestamp = base_qpc - stuttometer::ms_to_qpc_delta(10.0, qpc_freq);
        snap.push_back(dpc);

        auto rep = correlator.correlate(snap, trig, qpc_freq, opts);
        STUTTO_ASSERT(rep.event_context.stutter_evidence_dominant == true);
        STUTTO_ASSERT(rep.event_context.post_dispersion > stuttometer::transition_thresholds::REGIME_MAX_DISPERSION);
        STUTTO_ASSERT(rep.event_context.classification == stuttometer::EventContextClass::GAMEPLAY);
        STUTTO_ASSERT(rep.event_context.policy_applied == false);
    }

    // Branch A2: Non-dominant in-gap ISR contrast (1.5x threshold = 750 us < 2.0x dominance boundary 1000 us)
    // Default thresholds: dpc_threshold_us = 1000, isr_threshold_us = 500.
    // min(dpc, isr) = 500 us; dominance boundary = 2.0 * 500 = 1000 us.
    // An ISR of 750 us exceeds isr_threshold_us (500 us) to form a candidate, but is below 1000 us.
    {
        auto snap = make_synthetic_timeline(pid, tid, base_qpc, qpc_freq, 16.67, 200.0, {10.0, 50.0, 12.0, 65.0, 15.0, 70.0});

        stuttometer::EtwEventRecord isr{};
        isr.category = static_cast<uint16_t>(stuttometer::EventCategory::ISR);
        isr.cpu_index = cpu_core;
        isr.duration_us = 750; // 1.5x isr_threshold_us, below 1000 us dominance boundary
        isr.qpc_timestamp = base_qpc - stuttometer::ms_to_qpc_delta(10.0, qpc_freq);
        snap.push_back(isr);

        auto rep = correlator.correlate(snap, trig, qpc_freq, opts);
        STUTTO_ASSERT(rep.event_context.stutter_evidence_dominant == false);
        STUTTO_ASSERT(rep.event_context.classification == stuttometer::EventContextClass::UNCLASSIFIED);
        STUTTO_ASSERT(rep.event_context.policy_applied == false);
    }

    // Branch B: Dominant in-gap DPC evidence + confirmed stable regime step (dispersion <= 0.25, no S2)
    {
        // 8 post samples all at 33.34ms (2.0x baseline, dispersion == 0.0 <= 0.25)
        auto snap = make_synthetic_timeline(pid, tid, base_qpc, qpc_freq, 16.67, 200.0,
            {33.34, 33.34, 33.34, 33.34, 33.34, 33.34, 33.34, 33.34});

        stuttometer::EtwEventRecord dpc{};
        dpc.category = static_cast<uint16_t>(stuttometer::EventCategory::DPC);
        dpc.cpu_index = cpu_core;
        dpc.duration_us = 2100;
        dpc.qpc_timestamp = base_qpc - stuttometer::ms_to_qpc_delta(10.0, qpc_freq);
        snap.push_back(dpc);

        auto rep = correlator.correlate(snap, trig, qpc_freq, opts);
        STUTTO_ASSERT(rep.event_context.stutter_evidence_dominant == true);
        STUTTO_ASSERT(rep.event_context.post_dispersion <= stuttometer::transition_thresholds::REGIME_MAX_DISPERSION);
        // Fix 6: dominant core-affine in-gap DPC evidence overrides s1b_regime and classifies as GAMEPLAY.
        STUTTO_ASSERT(rep.event_context.classification == stuttometer::EventContextClass::GAMEPLAY);
        STUTTO_ASSERT(rep.event_context.policy_applied == false);
    }

    std::cout << "  -> Rule 3 / D4 dominant stutter evidence branches (A and B) PASSED.\n";
}

static void test_event_context_rule4_state_transition_and_loading_screen() {
    std::cout << "[TEST] Validating Rule 4: State Transition & Loading Screen (with S2 post-fraction contrast)...\n";
    const uint64_t qpc_freq = stuttometer::get_qpc_frequency();
    const uint64_t base_qpc = 1000000000ULL;
    const uint32_t pid = 7788;
    const uint32_t tid = 9911;

    stuttometer::DriverSymbolResolver resolver;
    stuttometer::CorrelationEngine correlator(resolver);
    stuttometer::CorrelateOptions opts;

    stuttometer::TriggerInfo trig{};
    trig.source = stuttometer::TriggerSource::DXGI_PRESENT_STUTTER;
    trig.reason = stuttometer::TriggerReason::RELATIVE_SPIKE;
    trig.trigger_timestamp_qpc = base_qpc;
    trig.duration_ms = 200.0;
    trig.baseline_avg_ms = 16.67;
    trig.target_pid = pid;
    trig.target_tid = tid;

    // Case A: Confirmed regime step without I/O burst -> STATE_TRANSITION
    {
        // 10 post frames at 33.34ms (dispersion 0.0 <= 0.15, >= 10 samples)
        auto snap = make_synthetic_timeline(pid, tid, base_qpc, qpc_freq, 16.67, 200.0,
            {33.34, 33.34, 33.34, 33.34, 33.34, 33.34, 33.34, 33.34, 33.34, 33.34});

        auto rep = correlator.correlate(snap, trig, qpc_freq, opts);
        STUTTO_ASSERT(rep.event_context.classification == stuttometer::EventContextClass::STATE_TRANSITION);
        STUTTO_ASSERT(rep.event_context.confidence >= stuttometer::transition_thresholds::POLICY_CONFIDENCE_GATE);
        STUTTO_ASSERT(rep.event_context.policy_applied == false);
    }

    // Case B: Confirmed regime step + target I/O burst (40 events, 8MB, 12 post = 30% >= 25%) -> LOADING_SCREEN
    {
        auto snap = make_synthetic_timeline(pid, tid, base_qpc, qpc_freq, 16.67, 200.0,
            {33.34, 33.34, 33.34, 33.34, 33.34, 33.34, 33.34, 33.34, 33.34, 33.34});

        for (size_t i = 0; i < stuttometer::transition_thresholds::DISK_BURST_MIN_EVENTS; ++i) {
            stuttometer::EtwEventRecord disk{};
            disk.category = static_cast<uint16_t>(stuttometer::EventCategory::DISK);
            disk.pid = pid;
            disk.tid = tid;
            disk.auxiliary_data = (stuttometer::transition_thresholds::DISK_BURST_MIN_BYTES / stuttometer::transition_thresholds::DISK_BURST_MIN_EVENTS) + 1;
            disk.duration_us = 5000;
            if (i < 28) {
                disk.qpc_timestamp = base_qpc - ((28 - i) * 1000ULL);
            } else {
                disk.qpc_timestamp = base_qpc + ((i - 28 + 1) * 1000ULL);
            }
            snap.push_back(disk);
        }

        auto rep = correlator.correlate(snap, trig, qpc_freq, opts);
        STUTTO_ASSERT(rep.event_context.classification == stuttometer::EventContextClass::LOADING_SCREEN);
        // F-02 monotonicity floor: adding 8 MB I/O burst must never drop confidence below
        // STATE_TRANSITION (compute_regime_confidence(10, 0.0, false) == 0.70 >= 0.60).
        // opts.enable_transition_salience is false by default, so policy_applied remains false.
        STUTTO_ASSERT(rep.event_context.confidence >= stuttometer::transition_thresholds::POLICY_CONFIDENCE_GATE);
        STUTTO_ASSERT(rep.event_context.policy_applied == false);
    }

    // Case B2: Confirmed regime step + heavy target I/O burst (>= 32MB) -> LOADING_SCREEN clearing POLICY_CONFIDENCE_GATE
    {
        auto snap = make_synthetic_timeline(pid, tid, base_qpc, qpc_freq, 16.67, 200.0,
            {33.34, 33.34, 33.34, 33.34, 33.34, 33.34, 33.34, 33.34, 33.34, 33.34});

        for (size_t i = 0; i < 50; ++i) {
            stuttometer::EtwEventRecord disk{};
            disk.category = static_cast<uint16_t>(stuttometer::EventCategory::DISK);
            disk.pid = pid;
            disk.tid = tid;
            disk.auxiliary_data = 1024ULL * 1024ULL; // 1 MB each -> 50MB >= DISK_BURST_HEAVY_BYTES
            disk.duration_us = 5000;
            if (i < 35) {
                disk.qpc_timestamp = base_qpc - ((35 - i) * 1000ULL);
            } else {
                disk.qpc_timestamp = base_qpc + ((i - 35 + 1) * 1000ULL); // 15 post-trigger events = 30% >= 25%
            }
            snap.push_back(disk);
        }

        auto rep_heavy = correlator.correlate(snap, trig, qpc_freq, opts);
        STUTTO_ASSERT(rep_heavy.event_context.classification == stuttometer::EventContextClass::LOADING_SCREEN);
        // Heavy I/O (>= 32MB) raw 0.70 >= POLICY_CONFIDENCE_GATE (0.60)
        STUTTO_ASSERT(rep_heavy.event_context.confidence >= stuttometer::transition_thresholds::POLICY_CONFIDENCE_GATE);
        STUTTO_ASSERT(rep_heavy.event_context.policy_applied == false);
    }

    // Case C: Contrast check: 40 events, 8MB, but only 1 event strictly post-trigger (1/40 = 2.5% < 25%) -> S2 fails -> STATE_TRANSITION
    {
        auto snap = make_synthetic_timeline(pid, tid, base_qpc, qpc_freq, 16.67, 200.0,
            {33.34, 33.34, 33.34, 33.34, 33.34, 33.34, 33.34, 33.34, 33.34, 33.34});

        for (size_t i = 0; i < stuttometer::transition_thresholds::DISK_BURST_MIN_EVENTS; ++i) {
            stuttometer::EtwEventRecord disk{};
            disk.category = static_cast<uint16_t>(stuttometer::EventCategory::DISK);
            disk.pid = pid;
            disk.tid = tid;
            disk.auxiliary_data = (stuttometer::transition_thresholds::DISK_BURST_MIN_BYTES / stuttometer::transition_thresholds::DISK_BURST_MIN_EVENTS) + 1;
            disk.duration_us = 5000;
            if (i < 39) {
                disk.qpc_timestamp = base_qpc - ((39 - i) * 1000ULL);
            } else {
                disk.qpc_timestamp = base_qpc + 1000ULL; // Exactly 1 post-trigger event
            }
            snap.push_back(disk);
        }

        auto rep = correlator.correlate(snap, trig, qpc_freq, opts);
        STUTTO_ASSERT(rep.event_context.classification == stuttometer::EventContextClass::STATE_TRANSITION);
        STUTTO_ASSERT(rep.event_context.policy_applied == false);
    }

    std::cout << "  -> Rule 4: State Transition & Loading Screen PASSED.\n";
}

static void test_event_context_rule5_unstable_loading() {
    std::cout << "[TEST] Validating Rule 5: Unstable Loading Screen (S2 burst + elevated post frames + dispersion > 0.25)...\n";
    const uint64_t qpc_freq = stuttometer::get_qpc_frequency();
    const uint64_t base_qpc = 1000000000ULL;
    const uint32_t pid = 7788;
    const uint32_t tid = 9911;

    stuttometer::DriverSymbolResolver resolver;
    stuttometer::CorrelationEngine correlator(resolver);
    stuttometer::CorrelateOptions opts;

    stuttometer::TriggerInfo trig{};
    trig.source = stuttometer::TriggerSource::DXGI_PRESENT_STUTTER;
    trig.reason = stuttometer::TriggerReason::RELATIVE_SPIKE;
    trig.trigger_timestamp_qpc = base_qpc;
    trig.duration_ms = 200.0;
    trig.baseline_avg_ms = 16.67;
    trig.target_pid = pid;
    trig.target_tid = tid;

    // Post frames: 8 samples all >= 1.5x baseline (25.0ms), but alternating widely so MAD/median > 0.25
    auto snap = make_synthetic_timeline(pid, tid, base_qpc, qpc_freq, 16.67, 200.0,
        {26.0, 55.0, 27.0, 60.0, 28.0, 58.0, 26.0, 62.0});

    // Add S2 disk burst (40 events, 8MB, 12 post = 30% >= 25%)
    for (size_t i = 0; i < stuttometer::transition_thresholds::DISK_BURST_MIN_EVENTS; ++i) {
        stuttometer::EtwEventRecord disk{};
        disk.category = static_cast<uint16_t>(stuttometer::EventCategory::DISK);
        disk.pid = pid;
        disk.tid = tid;
        disk.auxiliary_data = (stuttometer::transition_thresholds::DISK_BURST_MIN_BYTES / stuttometer::transition_thresholds::DISK_BURST_MIN_EVENTS) + 1;
        disk.duration_us = 5000;
        if (i < 28) {
            disk.qpc_timestamp = base_qpc - ((28 - i) * 1000ULL);
        } else {
            disk.qpc_timestamp = base_qpc + ((i - 28 + 1) * 1000ULL);
        }
        snap.push_back(disk);
    }

    auto rep = correlator.correlate(snap, trig, qpc_freq, opts);
    STUTTO_ASSERT(rep.event_context.post_dispersion > stuttometer::transition_thresholds::REGIME_MAX_DISPERSION);
    STUTTO_ASSERT(rep.event_context.classification == stuttometer::EventContextClass::LOADING_SCREEN);
    STUTTO_ASSERT(rep.event_context.policy_applied == false);

    std::cout << "  -> Rule 5: Unstable Loading Screen PASSED.\n";
}

static void test_event_context_rule7_unclassified_fallback() {
    std::cout << "[TEST] Validating Rule 7: Unclassified fallback for eligible stall with non-regime fluctuations...\n";
    const uint64_t qpc_freq = stuttometer::get_qpc_frequency();
    const uint64_t base_qpc = 1000000000ULL;
    const uint32_t pid = 7788;
    const uint32_t tid = 9911;

    stuttometer::DriverSymbolResolver resolver;
    stuttometer::CorrelationEngine correlator(resolver);
    stuttometer::CorrelateOptions opts;

    stuttometer::TriggerInfo trig{};
    trig.source = stuttometer::TriggerSource::DXGI_PRESENT_STUTTER;
    trig.reason = stuttometer::TriggerReason::RELATIVE_SPIKE;
    trig.trigger_timestamp_qpc = base_qpc;
    trig.duration_ms = 250.0;
    trig.baseline_avg_ms = 16.67;
    trig.target_pid = pid;
    trig.target_tid = tid;

    // Post samples fluctuate between 10ms and 35ms (median 22.5ms):
    // - Not impulse return: |22.5 - 16.67| = 5.83ms > max(1.5ms, 20% = 3.33ms) -> S1a false
    // - Not regime step: median 22.5ms < 1.5x baseline (25.0ms) and dispersion > 0.25 -> S1b false
    // - No I/O burst -> S2 false
    // Yields Step 7 UNCLASSIFIED fallback
    auto snap = make_synthetic_timeline(pid, tid, base_qpc, qpc_freq, 16.67, 250.0,
        {10.0, 35.0, 12.0, 33.0, 11.0, 34.0});

    auto rep = correlator.correlate(snap, trig, qpc_freq, opts);
    STUTTO_ASSERT(rep.event_context.classification == stuttometer::EventContextClass::UNCLASSIFIED);
    STUTTO_ASSERT(rep.event_context.confidence == 0.0);
    STUTTO_ASSERT(rep.event_context.policy_applied == false);

    std::cout << "  -> Rule 7: Unclassified fallback PASSED.\n";
}

static void test_event_context_approved_coverage_scaling() {
    std::cout << "[TEST] Validating approved coverage scaling formula (0.5 + 0.5 * coverage)...\n";
    const uint64_t qpc_freq = stuttometer::get_qpc_frequency();
    const uint64_t base_qpc = 1000000000ULL;
    const uint32_t pid = 7788;
    const uint32_t tid = 9911;

    stuttometer::DriverSymbolResolver resolver;
    stuttometer::CorrelationEngine correlator(resolver);
    stuttometer::CorrelateOptions opts;

    stuttometer::TriggerInfo trig{};
    trig.source = stuttometer::TriggerSource::DXGI_PRESENT_STUTTER;
    trig.reason = stuttometer::TriggerReason::RELATIVE_SPIKE;
    trig.trigger_timestamp_qpc = base_qpc;
    trig.duration_ms = 200.0;
    trig.baseline_avg_ms = 16.67;
    trig.target_pid = pid;
    trig.target_tid = tid;

    // Implementation Note 1: Use STATE_TRANSITION fixture (no S2 disk dependence)
    auto snap = make_synthetic_timeline(pid, tid, base_qpc, qpc_freq, 16.67, 200.0,
        {33.34, 33.34, 33.34, 33.34, 33.34, 33.34, 33.34, 33.34, 33.34, 33.34});

    // 1. Full coverage: all active providers enabled, 0 events lost -> software_coverage() == 1.0
    stuttometer::ProviderContext p_ctx_full{};
    auto rep_full = correlator.correlate(snap, trig, qpc_freq, opts, p_ctx_full);
    STUTTO_ASSERT(rep_full.event_context.classification == stuttometer::EventContextClass::STATE_TRANSITION);
    STUTTO_ASSERT(rep_full.event_context.confidence > 0.0);
    STUTTO_ASSERT(rep_full.event_context.policy_applied == false);

    // 2. Zero coverage: etw_events_lost_delta > 0 -> software_coverage() == 0.0
    stuttometer::ProviderContext p_ctx_zero{};
    p_ctx_zero.etw_events_lost = 5;
    p_ctx_zero.etw_events_lost_delta = 5;
    auto rep_zero = correlator.correlate(snap, trig, qpc_freq, opts, p_ctx_zero);
    STUTTO_ASSERT(rep_zero.event_context.classification == stuttometer::EventContextClass::STATE_TRANSITION);
    STUTTO_ASSERT(rep_zero.event_context.policy_applied == false);

    // Approved formula: scaled = raw * (0.5 + 0.5 * coverage). At coverage == 0, confidence_zero == 0.5 * confidence_full
    const double expected_zero_conf = 0.5 * rep_full.event_context.confidence;
    STUTTO_ASSERT(std::abs(rep_zero.event_context.confidence - expected_zero_conf) < 1e-4);

    std::cout << "  -> Approved coverage scaling formula PASSED.\n";
}

static void test_s4_present_mode_and_policy_activation() {
    std::cout << "[TEST] Validating S4 present-mode signal & transition salience policy...\n";

    const uint64_t qpc_freq = 10000000ULL;
    const uint64_t base_qpc = 2000000000ULL;
    const uint32_t pid = 7789;
    const uint32_t tid = 9912;

    stuttometer::DriverSymbolResolver resolver;
    stuttometer::CorrelationEngine correlator(resolver);

    stuttometer::TriggerInfo trig{};
    trig.source = stuttometer::TriggerSource::DXGI_PRESENT_STUTTER;
    trig.reason = stuttometer::TriggerReason::RELATIVE_SPIKE;
    trig.trigger_timestamp_qpc = base_qpc;
    trig.duration_ms = 200.0;
    trig.baseline_avg_ms = 16.67;
    trig.target_pid = pid;
    trig.target_tid = tid;

    auto snap = make_synthetic_timeline(pid, tid, base_qpc, qpc_freq, 16.67, 200.0,
        {33.34, 33.34, 33.34, 33.34, 33.34, 33.34, 33.34, 33.34});

    // Stamp SyncInterval=0 + ALLOW_TEARING pre-trigger, SyncInterval=1 post-trigger
    for (auto& rec : snap) {
        if (static_cast<stuttometer::EventCategory>(rec.category) == stuttometer::EventCategory::DXGI) {
            if (rec.qpc_timestamp < base_qpc) {
                rec.payload.dxgi_present = { 0U, 0x00000200U }; // ALLOW_TEARING
            } else {
                rec.payload.dxgi_present = { 1U, 0x00000008U }; // DO_NOT_WAIT (transient)
            }
        }
    }

    stuttometer::ProviderContext p_ctx{};
    stuttometer::CorrelateOptions opts_off{};
    opts_off.enable_transition_salience = false;
    auto rep_off = correlator.correlate(snap, trig, qpc_freq, opts_off, p_ctx);
    STUTTO_ASSERT(rep_off.event_context.classification == stuttometer::EventContextClass::STATE_TRANSITION);
    STUTTO_ASSERT(rep_off.event_context.present_mode_changed == true);
    STUTTO_ASSERT(rep_off.event_context.policy_applied == false);
    STUTTO_ASSERT(!stuttometer::should_suppress_event_context(rep_off.event_context));

    stuttometer::CorrelateOptions opts_on{};
    opts_on.enable_transition_salience = true;
    auto rep_on = correlator.correlate(snap, trig, qpc_freq, opts_on, p_ctx);
    STUTTO_ASSERT(rep_on.event_context.present_mode_changed == true);
    STUTTO_ASSERT(rep_on.event_context.policy_applied == true);
    STUTTO_ASSERT(stuttometer::should_suppress_event_context(rep_on.event_context));

    std::cout << "  -> S4 present-mode & transition salience policy PASSED.\n";
}

static void test_s4_post_trigger_earliest_frame_regression() {
    std::cout << "[TEST] Validating S4 locks onto earliest post-trigger DXGI frame...\n";

    const uint64_t qpc_freq = 10000000ULL;
    const uint64_t base_qpc = 2000000000ULL;
    const uint32_t pid = 7790;
    const uint32_t tid = 9913;

    stuttometer::DriverSymbolResolver resolver;
    stuttometer::CorrelationEngine correlator(resolver);

    stuttometer::TriggerInfo trig{};
    trig.source = stuttometer::TriggerSource::DXGI_PRESENT_STUTTER;
    trig.reason = stuttometer::TriggerReason::RELATIVE_SPIKE;
    trig.trigger_timestamp_qpc = base_qpc;
    trig.duration_ms = 200.0;
    trig.baseline_avg_ms = 16.67;
    trig.target_pid = pid;
    trig.target_tid = tid;

    stuttometer::ProviderContext p_ctx{};
    stuttometer::CorrelateOptions opts{};

    // Case A (Fix 6): Trigger frame (== base_qpc) still carries old SyncInterval=0, while the
    // earliest strictly-post frame (> base_qpc) flips to SyncInterval=1. S4 must prefer the
    // strictly-post frame and detect the present-mode change (true).
    {
        auto snap = make_synthetic_timeline(pid, tid, base_qpc, qpc_freq, 16.67, 200.0,
            {33.34, 33.34, 33.34, 33.34, 33.34, 33.34});
        for (auto& rec : snap) {
            if (static_cast<stuttometer::EventCategory>(rec.category) == stuttometer::EventCategory::DXGI) {
                if (rec.qpc_timestamp <= base_qpc) {
                    rec.payload.dxgi_present = { 0U, 0x00000200U }; // ALLOW_TEARING
                } else {
                    rec.payload.dxgi_present = { 1U, 0x00000000U }; // Strictly-post frame flips to SyncInterval=1
                }
            }
        }
        auto rep = correlator.correlate(snap, trig, qpc_freq, opts, p_ctx);
        STUTTO_ASSERT(rep.event_context.present_mode_changed == true);
    }

    // Case B (Fix 6): When a strictly-post frame exists and matches pre-trigger mode, S4 uses it
    // instead of the trigger-boundary frame (== base_qpc) -> false.
    {
        auto snap = make_synthetic_timeline(pid, tid, base_qpc, qpc_freq, 16.67, 200.0,
            {33.34, 33.34, 33.34, 33.34, 33.34, 33.34});
        for (auto& rec : snap) {
            if (static_cast<stuttometer::EventCategory>(rec.category) == stuttometer::EventCategory::DXGI) {
                if (rec.qpc_timestamp == base_qpc) {
                    rec.payload.dxgi_present = { 1U, 0x00000000U }; // Boundary frame flips
                } else {
                    rec.payload.dxgi_present = { 0U, 0x00000200U }; // Pre-trigger and strictly-post frames match
                }
            }
        }
        auto rep = correlator.correlate(snap, trig, qpc_freq, opts, p_ctx);
        STUTTO_ASSERT(rep.event_context.present_mode_changed == false);
    }

    std::cout << "  -> S4 earliest post-trigger frame regression PASSED.\n";
}

static void test_event_context_probe_tier_ladder() {
    std::cout << "[TEST] Validating C1 probe-tier ladder (sub-100ms / sub-8x)...\n";
    stuttometer::DriverSymbolResolver resolver;
    stuttometer::CorrelationEngine correlator(resolver);
    const uint64_t qpc_freq = 10000000ULL;
    const uint64_t base_qpc = 500000000ULL;
    const uint32_t pid = 4400;
    const uint32_t tid = 4401;

    stuttometer::CorrelateOptions opts_on;
    opts_on.window_pre_ms = 200.0;
    opts_on.window_post_ms = 350.0;
    opts_on.enable_transition_salience = true;

    stuttometer::ProviderContext p_ctx{};
    p_ctx.kernel_dpc_active = true;
    p_ctx.kernel_cswitch_active = true;
    p_ctx.kernel_disk_active = true;

    // 1. Sub-100ms impulse return (25 ms at 5 ms baseline -> 5x >= 3x) -> GAMEPLAY, never suppressed
    {
        stuttometer::TriggerInfo trig{};
        trig.source = stuttometer::TriggerSource::DXGI_PRESENT_STUTTER;
        trig.reason = stuttometer::TriggerReason::RELATIVE_SPIKE;
        trig.trigger_timestamp_qpc = base_qpc;
        trig.duration_ms = 25.0;
        trig.baseline_avg_ms = 5.0;
        trig.target_pid = pid;

        auto snap = make_synthetic_timeline(pid, tid, base_qpc, qpc_freq, 5.0, 25.0, {5.0, 5.0, 5.0, 5.0});
        auto rep = correlator.correlate(snap, trig, qpc_freq, opts_on, p_ctx);
        STUTTO_ASSERT(rep.event_context.classification == stuttometer::EventContextClass::GAMEPLAY);
        STUTTO_ASSERT(rep.event_context.impulse_confirmed == true);
        STUTTO_ASSERT(std::abs(rep.event_context.confidence - 0.85) < 1e-6);
        STUTTO_ASSERT(rep.event_context.policy_applied == false);
    }

    // 2. Sub-100ms regime step without S4 (VSync-off menu hitch: 25 ms at 5 ms baseline, 10 post frames @ 16.67 ms)
    //    -> STATE_TRANSITION with confidence 0.50 + 0.10 (N>=10) + 0.10 (low disp) = 0.70 >= 0.60
    {
        stuttometer::TriggerInfo trig{};
        trig.source = stuttometer::TriggerSource::DXGI_PRESENT_STUTTER;
        trig.reason = stuttometer::TriggerReason::RELATIVE_SPIKE;
        trig.trigger_timestamp_qpc = base_qpc;
        trig.duration_ms = 25.0;
        trig.baseline_avg_ms = 5.0;
        trig.target_pid = pid;

        auto snap = make_synthetic_timeline(
            pid, tid, base_qpc, qpc_freq, 5.0, 25.0,
            {16.67, 16.67, 16.67, 16.67, 16.67, 16.67, 16.67, 16.67, 16.67, 16.67});
        auto rep = correlator.correlate(snap, trig, qpc_freq, opts_on, p_ctx);
        STUTTO_ASSERT(rep.event_context.classification == stuttometer::EventContextClass::STATE_TRANSITION);
        STUTTO_ASSERT(rep.event_context.present_mode_changed == false);
        STUTTO_ASSERT(std::abs(rep.event_context.confidence - 0.70) < 1e-6);
        STUTTO_ASSERT(rep.event_context.policy_applied == true);
    }

    // 3. Sub-100ms regime step with S4 bonus (6 post frames @ 16.67 ms, SyncInterval 0 -> 1)
    //    -> STATE_TRANSITION with confidence 0.50 + 0.10 (low disp) + 0.15 (S4) = 0.75
    {
        stuttometer::TriggerInfo trig{};
        trig.source = stuttometer::TriggerSource::DXGI_PRESENT_STUTTER;
        trig.reason = stuttometer::TriggerReason::RELATIVE_SPIKE;
        trig.trigger_timestamp_qpc = base_qpc;
        trig.duration_ms = 25.0;
        trig.baseline_avg_ms = 5.0;
        trig.target_pid = pid;

        auto snap = make_synthetic_timeline(
            pid, tid, base_qpc, qpc_freq, 5.0, 25.0,
            {16.67, 16.67, 16.67, 16.67, 16.67, 16.67});
        for (auto& rec : snap) {
            if (static_cast<stuttometer::EventCategory>(rec.category) == stuttometer::EventCategory::DXGI) {
                rec.payload.dxgi_present.sync_interval = (rec.qpc_timestamp < base_qpc) ? 0u : 1u;
            }
        }
        auto rep = correlator.correlate(snap, trig, qpc_freq, opts_on, p_ctx);
        STUTTO_ASSERT(rep.event_context.classification == stuttometer::EventContextClass::STATE_TRANSITION);
        STUTTO_ASSERT(rep.event_context.present_mode_changed == true);
        STUTTO_ASSERT(std::abs(rep.event_context.confidence - 0.75) < 1e-6);
        STUTTO_ASSERT(rep.event_context.policy_applied == true);
    }

    // 4. Sub-100ms without impulse or regime (only 2 post frames) -> UNCLASSIFIED
    {
        stuttometer::TriggerInfo trig{};
        trig.source = stuttometer::TriggerSource::DXGI_PRESENT_STUTTER;
        trig.reason = stuttometer::TriggerReason::RELATIVE_SPIKE;
        trig.trigger_timestamp_qpc = base_qpc;
        trig.duration_ms = 25.0;
        trig.baseline_avg_ms = 5.0;
        trig.target_pid = pid;

        auto snap = make_synthetic_timeline(pid, tid, base_qpc, qpc_freq, 5.0, 25.0, {16.67, 16.67});
        auto rep = correlator.correlate(snap, trig, qpc_freq, opts_on, p_ctx);
        STUTTO_ASSERT(rep.event_context.classification == stuttometer::EventContextClass::UNCLASSIFIED);
        STUTTO_ASSERT(rep.event_context.confidence == 0.0);
        STUTTO_ASSERT(rep.event_context.policy_applied == false);
    }

    std::cout << "  -> C1 probe-tier ladder PASSED.\n";
}

static void test_phase4_attribution_and_calibration() {
    std::cout << "[TEST] Validating Phase 4 attribution & calibration fixes (B6, C1-core, B9-core, C7, N1)...\n";

    const uint64_t qpc_freq = stuttometer::get_qpc_frequency();
    const uint64_t base_qpc = stuttometer::get_current_qpc();
    stuttometer::DriverSymbolResolver driver_resolver;
    stuttometer::CorrelationEngine correlator(driver_resolver);

    // 1. B6: Deduplicated DWM glitches must not produce DWM hypothesis or veto GPU stall
    {
        stuttometer::TriggerInfo trig{};
        trig.source = stuttometer::TriggerSource::DXGI_PRESENT_STUTTER;
        trig.reason = stuttometer::TriggerReason::RELATIVE_SPIKE;
        trig.trigger_timestamp_qpc = base_qpc + stuttometer::ms_to_qpc_delta(100.0, qpc_freq);
        trig.duration_ms = 50.0;
        trig.baseline_avg_ms = 5.0;
        trig.spike_ratio = 10.0;
        trig.target_pid = 5000;
        trig.target_tid = 5001;

        stuttometer::EtwEventRecord dwm{};
        dwm.category = static_cast<uint16_t>(stuttometer::EventCategory::DWM_GLITCH);
        dwm.qpc_timestamp = trig.trigger_timestamp_qpc - stuttometer::ms_to_qpc_delta(5.0, qpc_freq);
        dwm.duration_us = 16670;
        dwm.flags = stuttometer::EventFlags::DWM_GLITCH_DEDUPLICATED;

        stuttometer::ProviderContext p_ctx{};
        auto rep = correlator.correlate({ dwm }, trig, qpc_freq, p_ctx);
        STUTTO_ASSERT(rep.event_counts.dwm_glitch == 1);
        STUTTO_ASSERT(!rep.diagnoses.empty());
        STUTTO_ASSERT(rep.diagnoses[0].hypothesis == "gpu_pipeline_stall");
    }

    // 2. C1-core: Cumulative etw_events_lost > 0 with delta == 0 must not penalize coverage
    {
        stuttometer::TriggerInfo trig{};
        trig.source = stuttometer::TriggerSource::AUDIO_GLITCH;
        trig.reason = stuttometer::TriggerReason::AUDIO_BUFFER_UNDERRUN;
        trig.trigger_timestamp_qpc = base_qpc + stuttometer::ms_to_qpc_delta(100.0, qpc_freq);
        trig.glitch_count = 1;
        trig.target_pid = 5000;

        stuttometer::ProviderContext p_ctx{};
        p_ctx.etw_events_lost = 5;
        p_ctx.etw_events_lost_delta = 0;
        auto rep_clean = correlator.correlate({}, trig, qpc_freq, p_ctx);

        p_ctx.etw_events_lost_delta = 2;
        auto rep_lost = correlator.correlate({}, trig, qpc_freq, p_ctx);
        STUTTO_ASSERT(rep_clean.diagnoses[0].hypothesis == "unprofiled_hardware_or_smi_stall");
        STUTTO_ASSERT(rep_lost.diagnoses[0].hypothesis == "unprofiled_hardware_or_smi_stall");
        STUTTO_ASSERT(rep_clean.diagnoses[0].confidence > rep_lost.diagnoses[0].confidence);
    }

    // 3. B9-core: Audio glitch originating in external PID appends origin caveat
    {
        stuttometer::TriggerInfo trig{};
        trig.source = stuttometer::TriggerSource::AUDIO_GLITCH;
        trig.reason = stuttometer::TriggerReason::AUDIO_BUFFER_UNDERRUN;
        trig.trigger_timestamp_qpc = base_qpc + stuttometer::ms_to_qpc_delta(100.0, qpc_freq);
        trig.target_pid = 5000;
        trig.audio_origin_pid = 8888;
        trig.glitch_count = 1;

        stuttometer::ProviderContext p_ctx{};
        auto rep = correlator.correlate({}, trig, qpc_freq, p_ctx);
        STUTTO_ASSERT(!rep.diagnoses.empty());
        STUTTO_ASSERT(rep.diagnoses[0].summary.find("Audio engine glitch originated in PID 8888") != std::string::npos);
    }

    // 4. C7: Pause-ceiling DXGI frames (>= PAUSE_CEILING_US) are excluded from frame_timeline
    {
        stuttometer::TriggerInfo trig{};
        trig.source = stuttometer::TriggerSource::DXGI_PRESENT_STUTTER;
        trig.reason = stuttometer::TriggerReason::STATIC_THRESHOLD;
        trig.trigger_timestamp_qpc = base_qpc + stuttometer::ms_to_qpc_delta(100.0, qpc_freq);
        trig.duration_ms = 25.0;
        trig.target_pid = 5000;

        stuttometer::EtwEventRecord pause_rec{};
        pause_rec.category = static_cast<uint16_t>(stuttometer::EventCategory::DXGI);
        pause_rec.pid = 5000;
        pause_rec.qpc_timestamp = trig.trigger_timestamp_qpc - stuttometer::ms_to_qpc_delta(10.0, qpc_freq);
        pause_rec.duration_us = static_cast<uint32_t>(stuttometer::PAUSE_CEILING_US);

        stuttometer::EtwEventRecord normal_rec{};
        normal_rec.category = static_cast<uint16_t>(stuttometer::EventCategory::DXGI);
        normal_rec.pid = 5000;
        normal_rec.qpc_timestamp = trig.trigger_timestamp_qpc;
        normal_rec.duration_us = 25000;

        stuttometer::ProviderContext p_ctx{};
        auto rep = correlator.correlate({ pause_rec, normal_rec }, trig, qpc_freq, p_ctx);
        STUTTO_ASSERT(rep.frame_timeline.size() == 1);
        STUTTO_ASSERT(std::abs(rep.frame_timeline[0].duration_ms - 25.0) < 0.01);
    }

    // 5. N1: Zero-duration CSwitch initiation-only candidate is capped at 0.35 confidence
    {
        stuttometer::TriggerInfo trig{};
        trig.source = stuttometer::TriggerSource::DXGI_PRESENT_STUTTER;
        trig.reason = stuttometer::TriggerReason::STATIC_THRESHOLD;
        trig.trigger_timestamp_qpc = base_qpc + stuttometer::ms_to_qpc_delta(100.0, qpc_freq);
        trig.duration_ms = 30.0;
        trig.target_pid = 5000;
        trig.target_tid = 5001;
        trig.cpu_index = 2;

        stuttometer::EtwEventRecord cs{};
        cs.category = static_cast<uint16_t>(stuttometer::EventCategory::CSWITCH);
        cs.qpc_timestamp = trig.trigger_timestamp_qpc;
        cs.cpu_index = 2;
        cs.tid = 9999;
        cs.payload.cswitch.prev_tid = 5001;
        cs.duration_us = 0;

        stuttometer::ProviderContext p_ctx{};
        auto rep = correlator.correlate({ cs }, trig, qpc_freq, p_ctx);
        bool found_cs = false;
        for (const auto& d : rep.diagnoses) {
            if (d.hypothesis == "context_switch_interference") {
                found_cs = true;
                STUTTO_ASSERT(d.confidence <= 0.350001);
            }
        }
        STUTTO_ASSERT(found_cs);
    }

    std::cout << "  -> Phase 4 attribution & calibration checks PASSED.\n";
}

int main() {
    std::cout << "=== Stuttometer Correlation Engine Tests ===\n";
    try {
        test_meets_min_severity_matrix();
        test_classify_severity_allocation_free();
        test_danger_invariants();
        test_dpc_spike_correlation();
        test_disk_stall_correlation();
        test_auto_detect_disk_stall_correlation();
        test_cswitch_preemption_correlation();
        test_cswitch_voluntary_wait_ignored();
        test_cswitch_switch_out_duration_non_pollution();
        test_cswitch_autodetect_mode_correlation();
        test_cswitch_targeted_autodetect_filtering();
        test_cswitch_target_pid_switch_out_regression();
        test_dwm_compositor_stall_correlation();
        test_dwm_glitch_suppresses_gpu_pipeline_stall();
        test_dwm_secondary_diagnosis_and_smi_suppression();
        test_monitor_all_glitch_attribution();
        test_page_fault_stall_correlation();
        test_thermal_throttle_correlation();
        test_antimalware_interference_correlation();
        test_d3d12_pso_compilation_correlation();
        test_vram_exhaustion_paging_correlation();
        test_gpu_pipeline_stall_suppression_by_vram_candidates();
        test_gpu_pipeline_stall_suppression_by_memory_and_pagefault_candidates();
        test_gpu_pipeline_stall_suppression_by_cswitch_candidates();
        test_virtual_alloc_stall_correlation();
        test_working_set_trim_correlation();
        test_physical_memory_latency_correlation();
        test_smi_hardware_gap_and_provider_awareness();
        test_smi_gap_suppression_on_target_preemption();
        test_smi_gap_suppression_on_autodetect_core_preemption();
        test_smi_gap_autodetect_unrelated_core_preemption_does_not_suppress_smi();
        test_smi_gap_standard_tier_without_cswitch();
        test_audio_glitch_smi_gap_correlation();
        test_smi_gap_with_benign_dpcs();
        test_correlator_attribution_pipeline_wiring();
        test_gpu_pipeline_stall_dxgi_relative_spike();
        test_smi_auto_scaling_and_hardware_vblank();
        test_software_coverage_etw_loss_gate();
        test_gpu_pipeline_stall_suppression_by_cumulative_cswitch();
        test_gpu_pipeline_stall_software_veto_dominance();
        test_event_context_eligibility_fallbacks();
        test_event_context_rule2_impulse_terminal_override();
        test_event_context_rule3_d4_branches();
        test_s4_present_mode_and_policy_activation();
        test_s4_post_trigger_earliest_frame_regression();
        test_event_context_rule4_state_transition_and_loading_screen();
        test_event_context_rule5_unstable_loading();
        test_event_context_rule7_unclassified_fallback();
        test_event_context_approved_coverage_scaling();
        test_event_context_probe_tier_ladder();
        test_phase4_attribution_and_calibration();
        // Defender path resolver & NT device path redaction
        {
            std::cout << "[TEST] Verifying AntimalwarePathResolver & NT path redaction...\n";
            struct StubAmResolver : public stuttometer::AntimalwarePathResolver {
                bool resolve(uint64_t token, uint64_t expected_qpc, wchar_t (&out_path)[260]) const noexcept override {
                    if (token == 0x1234ULL && expected_qpc == 2000000ULL) {
                        const wchar_t p[] = L"\\Device\\HarddiskVolume3\\Users\\Alice\\shader.bin";
                        std::memcpy(out_path, p, sizeof(p));
                        return true;
                    }
                    return false;
                }
            } am_stub;

            stuttometer::DriverSymbolResolver sym_res;
            stuttometer::CorrelationEngine engine(sym_res, {}, &am_stub);

            stuttometer::TriggerInfo trig{};
            trig.trigger_timestamp_qpc = 2050000ULL;
            trig.duration_ms = 35.0;
            trig.source = stuttometer::TriggerSource::DXGI_PRESENT_STUTTER;

            stuttometer::EtwEventRecord am{};
            am.category = static_cast<uint16_t>(stuttometer::EventCategory::ANTIMALWARE_SCAN);
            am.qpc_timestamp = 2000000ULL;
            am.duration_us = 25000;
            am.payload.payload_u64 = 0x1234ULL;

            auto rep = engine.correlate({ am }, trig, 10000000ULL);
            STUTTO_ASSERT(!rep.diagnoses.empty());
            STUTTO_ASSERT(rep.diagnoses[0].hypothesis == "antimalware_interference");
            STUTTO_ASSERT(!rep.diagnoses[0].evidence.empty());
            const std::string& extra = rep.diagnoses[0].evidence[0].extra_info;
            STUTTO_ASSERT(extra.find("\\Device\\HarddiskVolume3\\Users\\Alice\\shader.bin") != std::string::npos);

            // Redact NT device paths, object-namespace paths, and truncated root-preserved paths
            const std::string redacted = stuttometer::redact_paths_and_usernames_in_text(extra);
            STUTTO_ASSERT(redacted.find("HarddiskVolume3") == std::string::npos);
            STUTTO_ASSERT(redacted.find("Alice") == std::string::npos);
            STUTTO_ASSERT(redacted.find("[PATH_REDACTED]") != std::string::npos);

            STUTTO_ASSERT(stuttometer::redact_paths_and_usernames_in_text("\\??\\C:\\Games\\test.exe") == "[PATH_REDACTED]");
            STUTTO_ASSERT(stuttometer::redact_paths_and_usernames_in_text("\\SystemRoot\\System32\\ntoskrnl.exe") == "[PATH_REDACTED]");
            STUTTO_ASSERT(stuttometer::redact_paths_and_usernames_in_text("\\Device\\HarddiskVolume3\\\xE2\x80\xA6\\deep.dxil") == "[PATH_REDACTED]");

            // Stale QPC mismatch -> path omitted, duration preserved
            am.qpc_timestamp = 2000001ULL;
            auto rep_stale = engine.correlate({ am }, trig, 10000000ULL);
            STUTTO_ASSERT(rep_stale.diagnoses[0].evidence[0].extra_info == "Real-time scan (25ms)");
            std::cout << "  -> AntimalwarePathResolver & NT path redaction PASSED.\n";
        }
        {
            std::cout << "[TEST] Verifying CorrelateOptions::dwm_pid override for restarted dwm.exe...\n";
            stuttometer::DriverSymbolResolver sym_res;
            stuttometer::CorrelationEngine engine(sym_res);

            stuttometer::TriggerInfo trig{};
            trig.trigger_timestamp_qpc = 2000000ULL;
            trig.duration_ms = 35.0;
            trig.target_pid = 4242;
            trig.source = stuttometer::TriggerSource::DWM_GLITCH;

            const uint32_t restarted_dwm_pid = 987654;
            stuttometer::EtwEventRecord dwm_ev{};
            dwm_ev.category = static_cast<uint16_t>(stuttometer::EventCategory::DWM_GLITCH);
            dwm_ev.qpc_timestamp = 1950000ULL;
            dwm_ev.pid = restarted_dwm_pid;
            dwm_ev.duration_us = 33000;
            dwm_ev.auxiliary_data = 2;

            stuttometer::CorrelateOptions opts{};
            opts.dwm_pid = restarted_dwm_pid;

            auto rep = engine.correlate({ dwm_ev }, trig, 10000000ULL, opts);
            STUTTO_ASSERT(rep.attribution == stuttometer::AttributionTag::DWM_COMPOSITION);
            STUTTO_ASSERT(rep.attribution_pid == restarted_dwm_pid);
            std::cout << "  -> CorrelateOptions::dwm_pid override PASSED.\n";
        }
        {
            std::cout << "[TEST] Validating DPC vs ISR independent dominance thresholds (C2-5)...\n";
            const uint64_t qpc_freq = stuttometer::get_qpc_frequency();
            const uint64_t base_qpc = 2000000000ULL;
            const uint32_t pid = 7788;
            const uint32_t tid = 9911;
            const uint8_t cpu_core = 2;

            stuttometer::DriverSymbolResolver resolver;
            stuttometer::CorrelationEngine correlator(resolver);
            stuttometer::ProviderContext pctx{};
            pctx.kernel_dpc_active = true;
            stuttometer::CorrelateOptions opts{};

            stuttometer::TriggerInfo trig{};
            trig.source = stuttometer::TriggerSource::KERNEL_FRAME_STALL;
            trig.reason = stuttometer::TriggerReason::RELATIVE_SPIKE;
            trig.trigger_timestamp_qpc = base_qpc;
            trig.duration_ms = 200.0;
            trig.baseline_avg_ms = 16.67;
            trig.target_pid = pid;
            trig.target_tid = tid;
            trig.cpu_index = cpu_core;

            auto has_hyp = [](const stuttometer::DiagnosticReport& rep, const char* name) {
                for (const auto& d : rep.diagnoses) {
                    if (d.hypothesis == name) return true;
                }
                return false;
            };

            // 1. DPC 1500 us (1.5x DPC threshold 1000 us, < 2000 us dominance):
            //    must NOT veto gpu_pipeline_stall and must NOT set stutter_evidence_dominant
            {
                auto snap = make_synthetic_timeline(pid, tid, base_qpc, qpc_freq, 16.67, 200.0,
                    {10.0, 50.0, 12.0, 65.0, 15.0, 70.0});
                stuttometer::EtwEventRecord dpc{};
                dpc.category = static_cast<uint16_t>(stuttometer::EventCategory::DPC);
                dpc.cpu_index = cpu_core;
                dpc.duration_us = 1500;
                dpc.qpc_timestamp = base_qpc - stuttometer::ms_to_qpc_delta(10.0, qpc_freq);
                snap.push_back(dpc);

                auto rep = correlator.correlate(snap, trig, qpc_freq, opts, pctx);
                STUTTO_ASSERT(has_hyp(rep, "dpc_isr_spike"));
                STUTTO_ASSERT(has_hyp(rep, "gpu_pipeline_stall"));
                STUTTO_ASSERT(rep.event_context.stutter_evidence_dominant == false);
            }

            // 2. ISR 1100 us (2.2x ISR threshold 500 us, >= 1000 us dominance):
            //    MUST veto gpu_pipeline_stall AND set stutter_evidence_dominant == true (GAMEPLAY)
            {
                auto snap = make_synthetic_timeline(pid, tid, base_qpc, qpc_freq, 16.67, 200.0,
                    {10.0, 50.0, 12.0, 65.0, 15.0, 70.0});
                stuttometer::EtwEventRecord isr{};
                isr.category = static_cast<uint16_t>(stuttometer::EventCategory::ISR);
                isr.cpu_index = cpu_core;
                isr.duration_us = 1100;
                isr.qpc_timestamp = base_qpc - stuttometer::ms_to_qpc_delta(10.0, qpc_freq);
                snap.push_back(isr);

                auto rep = correlator.correlate(snap, trig, qpc_freq, opts, pctx);
                STUTTO_ASSERT(has_hyp(rep, "dpc_isr_spike"));
                STUTTO_ASSERT(!has_hyp(rep, "gpu_pipeline_stall"));
                STUTTO_ASSERT(rep.event_context.stutter_evidence_dominant == true);
                STUTTO_ASSERT(rep.event_context.classification == stuttometer::EventContextClass::GAMEPLAY);
            }
            std::cout << "  -> DPC vs ISR independent dominance thresholds (C2-5) PASSED.\n";
        }
        {
            std::cout << "[TEST] Validating CSwitch initiation pruning & abs(offset_ms) tie-break (C2-6)...\n";
            const uint64_t qpc_freq = 10000000ULL;
            const uint64_t trig_qpc = 1000000000ULL;
            stuttometer::DriverSymbolResolver resolver;
            stuttometer::CorrelationEngine correlator(resolver);
            stuttometer::ProviderContext pctx{};

            auto find_cs = [](const stuttometer::DiagnosticReport& rep) -> const stuttometer::Diagnosis* {
                for (const auto& d : rep.diagnoses) {
                    if (d.hypothesis == "context_switch_interference") return &d;
                }
                return nullptr;
            };

            // 1. Sub-threshold resumed preemption: initiation pruned -> no context_switch_interference
            {
                stuttometer::TriggerInfo trig{};
                trig.source = stuttometer::TriggerSource::MANUAL;
                trig.trigger_timestamp_qpc = trig_qpc;
                trig.duration_ms = 40.0;
                trig.target_pid = 1234;
                trig.target_tid = 2222;

                stuttometer::EtwEventRecord init_ev{};
                init_ev.category = static_cast<uint16_t>(stuttometer::EventCategory::CSWITCH);
                init_ev.qpc_timestamp = trig_qpc - stuttometer::ms_to_qpc_delta(20.0, qpc_freq);
                init_ev.pid = 9999;
                init_ev.tid = 8888;
                init_ev.payload.cswitch.prev_pid = 1234;
                init_ev.payload.cswitch.prev_tid = 2222;
                init_ev.flags = 0; // involuntary

                stuttometer::EtwEventRecord resume_ev{};
                resume_ev.category = static_cast<uint16_t>(stuttometer::EventCategory::CSWITCH);
                resume_ev.qpc_timestamp = trig_qpc - stuttometer::ms_to_qpc_delta(19.0, qpc_freq);
                resume_ev.pid = 1234;
                resume_ev.tid = 2222;
                resume_ev.duration_us = 1000; // < 5000 us threshold
                resume_ev.payload.cswitch.prev_pid = 9999;
                resume_ev.payload.cswitch.prev_tid = 8888;

                auto rep = correlator.correlate({init_ev, resume_ev}, trig, qpc_freq, pctx);
                STUTTO_ASSERT(find_cs(rep) == nullptr);
            }

            // 2. Above-threshold resumed preemption: initiation pruned, resumption kept alone
            {
                stuttometer::TriggerInfo trig{};
                trig.source = stuttometer::TriggerSource::MANUAL;
                trig.trigger_timestamp_qpc = trig_qpc;
                trig.duration_ms = 40.0;
                trig.target_pid = 1234;
                trig.target_tid = 2222;

                stuttometer::EtwEventRecord init_ev{};
                init_ev.category = static_cast<uint16_t>(stuttometer::EventCategory::CSWITCH);
                init_ev.qpc_timestamp = trig_qpc - stuttometer::ms_to_qpc_delta(20.0, qpc_freq);
                init_ev.pid = 9999;
                init_ev.tid = 8888;
                init_ev.payload.cswitch.prev_pid = 1234;
                init_ev.payload.cswitch.prev_tid = 2222;

                stuttometer::EtwEventRecord resume_ev{};
                resume_ev.category = static_cast<uint16_t>(stuttometer::EventCategory::CSWITCH);
                resume_ev.qpc_timestamp = trig_qpc - stuttometer::ms_to_qpc_delta(5.0, qpc_freq);
                resume_ev.pid = 1234;
                resume_ev.tid = 2222;
                resume_ev.duration_us = 15000; // >= 5000 us
                resume_ev.payload.cswitch.prev_pid = 9999;
                resume_ev.payload.cswitch.prev_tid = 8888;

                auto rep = correlator.correlate({init_ev, resume_ev}, trig, qpc_freq, pctx);
                const auto* cs = find_cs(rep);
                STUTTO_ASSERT(cs != nullptr);
                STUTTO_ASSERT(cs->evidence.size() == 1);
                STUTTO_ASSERT(cs->evidence[0].is_initiation == false);
                STUTTO_ASSERT(cs->evidence[0].duration_us == 15000);
            }

            // 3. Un-resumed initiation retained
            {
                stuttometer::TriggerInfo trig{};
                trig.source = stuttometer::TriggerSource::MANUAL;
                trig.trigger_timestamp_qpc = trig_qpc;
                trig.duration_ms = 40.0;
                trig.target_pid = 1234;
                trig.target_tid = 2222;

                stuttometer::EtwEventRecord init_ev{};
                init_ev.category = static_cast<uint16_t>(stuttometer::EventCategory::CSWITCH);
                init_ev.qpc_timestamp = trig_qpc - stuttometer::ms_to_qpc_delta(5.0, qpc_freq);
                init_ev.pid = 9999;
                init_ev.tid = 8888;
                init_ev.payload.cswitch.prev_pid = 1234;
                init_ev.payload.cswitch.prev_tid = 2222;

                auto rep = correlator.correlate({init_ev}, trig, qpc_freq, pctx);
                const auto* cs = find_cs(rep);
                STUTTO_ASSERT(cs != nullptr);
                STUTTO_ASSERT(cs->evidence.size() == 1);
                STUTTO_ASSERT(cs->evidence[0].is_initiation == true);
            }

            // 4. Tie-break duration_us == 0 by abs(offset_ms): -3ms sorts ahead of -40ms
            {
                stuttometer::TriggerInfo trig{};
                trig.source = stuttometer::TriggerSource::MANUAL;
                trig.trigger_timestamp_qpc = trig_qpc;
                trig.duration_ms = 40.0;
                trig.target_pid = 1234;
                trig.target_tid = 0;

                stuttometer::EtwEventRecord far_ev{};
                far_ev.category = static_cast<uint16_t>(stuttometer::EventCategory::CSWITCH);
                far_ev.qpc_timestamp = trig_qpc - stuttometer::ms_to_qpc_delta(40.0, qpc_freq);
                far_ev.pid = 9999;
                far_ev.tid = 8881;
                far_ev.payload.cswitch.prev_pid = 1234;
                far_ev.payload.cswitch.prev_tid = 2222;

                stuttometer::EtwEventRecord near_ev{};
                near_ev.category = static_cast<uint16_t>(stuttometer::EventCategory::CSWITCH);
                near_ev.qpc_timestamp = trig_qpc - stuttometer::ms_to_qpc_delta(3.0, qpc_freq);
                near_ev.pid = 9999;
                near_ev.tid = 8882;
                near_ev.payload.cswitch.prev_pid = 1234;
                near_ev.payload.cswitch.prev_tid = 2223;

                auto rep = correlator.correlate({far_ev, near_ev}, trig, qpc_freq, pctx);
                const auto* cs = find_cs(rep);
                STUTTO_ASSERT(cs != nullptr);
                STUTTO_ASSERT(cs->evidence.size() == 2);
                STUTTO_ASSERT(cs->evidence[0].secondary_tid == 2223);
                STUTTO_ASSERT(cs->evidence[1].secondary_tid == 2222);
            }
            std::cout << "  -> CSwitch initiation pruning & abs(offset_ms) tie-break (C2-6) PASSED.\n";
        }

        // Regression (#1): 350 ms probe tail must not leak post-trigger events into root-cause hypotheses
        {
            std::cout << "[TEST] Verifying probe tail isolation & causality overlap (#1)...\n";
            const uint64_t qpc_freq = stuttometer::get_qpc_frequency();
            const uint64_t trig_qpc = stuttometer::get_current_qpc() + stuttometer::ms_to_qpc_delta(300.0, qpc_freq);
            stuttometer::DriverSymbolResolver resolver;
            stuttometer::CorrelationEngine correlator(resolver);

            stuttometer::TriggerInfo trig{};
            trig.source = stuttometer::TriggerSource::DXGI_PRESENT_STUTTER;
            trig.reason = stuttometer::TriggerReason::RELATIVE_SPIKE;
            trig.trigger_timestamp_qpc = trig_qpc;
            trig.duration_ms = 40.0;
            trig.baseline_avg_ms = 8.0;
            trig.target_pid = 4242;
            trig.target_tid = 101;

            std::vector<stuttometer::EtwEventRecord> snap;
            // DXGI trigger frame + post-trigger frames at +100ms, +200ms, +300ms
            for (double off : { -8.0, 0.0, 100.0, 200.0, 300.0 }) {
                stuttometer::EtwEventRecord dxgi{};
                dxgi.category = static_cast<uint16_t>(stuttometer::EventCategory::DXGI);
                dxgi.qpc_timestamp = (off >= 0.0)
                    ? (trig_qpc + stuttometer::ms_to_qpc_delta(off, qpc_freq))
                    : (trig_qpc - stuttometer::ms_to_qpc_delta(-off, qpc_freq));
                dxgi.pid = 4242;
                dxgi.tid = 101;
                dxgi.duration_us = (off == 0.0) ? 40000 : 8000;
                snap.push_back(dxgi);
            }

            // Unrelated 5ms DPC at +200ms (starts at +195ms > 30ms) -> must be excluded
            stuttometer::EtwEventRecord late_dpc{};
            late_dpc.category = static_cast<uint16_t>(stuttometer::EventCategory::DPC);
            late_dpc.qpc_timestamp = trig_qpc + stuttometer::ms_to_qpc_delta(200.0, qpc_freq);
            late_dpc.duration_us = 5000;
            snap.push_back(late_dpc);

            // Long 200ms PSO ending at +150ms (starts at -50ms <= 30ms) -> must be captured
            stuttometer::EtwEventRecord overlap_pso{};
            overlap_pso.category = static_cast<uint16_t>(stuttometer::EventCategory::D3D12_PSO_CREATE);
            overlap_pso.qpc_timestamp = trig_qpc + stuttometer::ms_to_qpc_delta(150.0, qpc_freq);
            overlap_pso.pid = 4242;
            overlap_pso.tid = 101;
            overlap_pso.duration_us = 200000;
            snap.push_back(overlap_pso);

            stuttometer::CorrelateOptions opts{};
            opts.window_pre_ms = 250.0;
            opts.window_post_ms = 350.0;
            opts.correlation_post_ms = 30.0;
            opts.enable_transition_salience = true;

            stuttometer::ProviderContext pctx{};
            pctx.kernel_dpc_active = true;

            auto rep = correlator.correlate(snap, trig, qpc_freq, opts, pctx);
            bool has_dpc = false, has_pso = false;
            for (const auto& d : rep.diagnoses) {
                if (d.hypothesis == "dpc_isr_spike") has_dpc = true;
                if (d.hypothesis == "d3d12_shader_pso_compilation_stall") has_pso = true;
            }
            STUTTO_ASSERT(!has_dpc);
            STUTTO_ASSERT(has_pso);
            STUTTO_ASSERT(rep.event_context.post_frame_samples == 3);
            std::cout << "  -> Probe tail isolation & causality overlap PASSED.\n";
        }

        // Regression (#3): Adaptive high-refresh severity alignment
        {
            std::cout << "[TEST] Verifying adaptive high-refresh severity alignment (#3)...\n";
            stuttometer::TriggerInfo t240{};
            t240.source = stuttometer::TriggerSource::DXGI_PRESENT_STUTTER;
            t240.reason = stuttometer::TriggerReason::RELATIVE_SPIKE;
            t240.baseline_avg_ms = 1000.0 / 240.0;
            t240.duration_ms = 8.0;
            t240.spike_ratio = t240.duration_ms / t240.baseline_avg_ms; // ~1.92x
            STUTTO_ASSERT(stuttometer::classify_severity(t240, 1000.0 / 240.0) == stuttometer::MetricSeverity::WARNING);

            stuttometer::TriggerInfo t60{};
            t60.source = stuttometer::TriggerSource::DXGI_PRESENT_STUTTER;
            t60.reason = stuttometer::TriggerReason::RELATIVE_SPIKE;
            t60.baseline_avg_ms = 16.67;
            t60.duration_ms = 20.0;
            t60.spike_ratio = 20.0 / 16.67; // 1.20x
            STUTTO_ASSERT(stuttometer::classify_severity(t60, 16.67) == stuttometer::MetricSeverity::NORMAL);
            std::cout << "  -> Adaptive high-refresh severity alignment PASSED.\n";
        }

        // Regression (#9): External-PID dominant event does not veto gpu_pipeline_stall; thermal_throttle does veto
        {
            std::cout << "[TEST] Verifying any_dominant PID affinity & thermal veto (#9)...\n";
            const uint64_t qpc_freq = stuttometer::get_qpc_frequency();
            const uint64_t trig_qpc = stuttometer::get_current_qpc() + stuttometer::ms_to_qpc_delta(300.0, qpc_freq);
            stuttometer::DriverSymbolResolver resolver;
            stuttometer::CorrelationEngine correlator(resolver);

            stuttometer::TriggerInfo trig{};
            trig.source = stuttometer::TriggerSource::DXGI_PRESENT_STUTTER;
            trig.reason = stuttometer::TriggerReason::RELATIVE_SPIKE;
            trig.trigger_timestamp_qpc = trig_qpc;
            trig.duration_ms = 45.0;
            trig.target_pid = 4242;
            trig.target_tid = 101;

            stuttometer::ProviderContext pctx{};
            pctx.kernel_dpc_active = true;
            pctx.kernel_disk_active = true;

            stuttometer::EtwEventRecord ext_disk{};
            ext_disk.category = static_cast<uint16_t>(stuttometer::EventCategory::DISK);
            ext_disk.qpc_timestamp = trig_qpc - stuttometer::ms_to_qpc_delta(5.0, qpc_freq);
            ext_disk.pid = 9999; // External PID
            ext_disk.duration_us = 30000;
            auto rep1 = correlator.correlate({ext_disk}, trig, qpc_freq, pctx);
            bool has_gpu1 = false;
            for (const auto& d : rep1.diagnoses) {
                if (d.hypothesis == "gpu_pipeline_stall") has_gpu1 = true;
            }
            STUTTO_ASSERT(has_gpu1);

            stuttometer::EtwEventRecord therm{};
            therm.category = static_cast<uint16_t>(stuttometer::EventCategory::THERMAL_THROTTLE);
            therm.qpc_timestamp = trig_qpc - stuttometer::ms_to_qpc_delta(5.0, qpc_freq);
            therm.auxiliary_data = 5;
            auto rep2 = correlator.correlate({therm}, trig, qpc_freq, pctx);
            bool has_gpu2 = false;
            for (const auto& d : rep2.diagnoses) {
                if (d.hypothesis == "gpu_pipeline_stall") has_gpu2 = true;
            }
            STUTTO_ASSERT(!has_gpu2);
            STUTTO_ASSERT(!rep2.diagnoses.empty());
            STUTTO_ASSERT(rep2.diagnoses[0].hypothesis == "thermal_throttle");
            std::cout << "  -> any_dominant PID affinity & thermal veto PASSED.\n";
        }

        // Regression (#10): Target switch-out CSwitch carrying incoming background thread duration must not pollute core_cswitch_preempt_us
        {
            std::cout << "[TEST] Verifying switch-out CSwitch does not pollute core_cswitch_preempt_us (#10)...\n";
            const uint64_t qpc_freq = stuttometer::get_qpc_frequency();
            const uint64_t trig_qpc = stuttometer::get_current_qpc() + stuttometer::ms_to_qpc_delta(300.0, qpc_freq);
            stuttometer::DriverSymbolResolver resolver;
            stuttometer::CorrelationEngine correlator(resolver);

            stuttometer::TriggerInfo trig{};
            trig.source = stuttometer::TriggerSource::AUDIO_GLITCH;
            trig.reason = stuttometer::TriggerReason::AUDIO_BUFFER_UNDERRUN;
            trig.trigger_timestamp_qpc = trig_qpc;
            trig.target_pid = 4242;
            trig.target_tid = 0;
            trig.cpu_index = 2;

            stuttometer::EtwEventRecord sw_out{};
            sw_out.category = static_cast<uint16_t>(stuttometer::EventCategory::CSWITCH);
            sw_out.qpc_timestamp = trig_qpc - stuttometer::ms_to_qpc_delta(2.0, qpc_freq);
            sw_out.pid = 9999; // Incoming background thread
            sw_out.tid = 8888;
            sw_out.cpu_index = 2;
            sw_out.duration_us = 20000;
            sw_out.payload.cswitch.prev_pid = 4242;
            sw_out.payload.cswitch.prev_tid = 101;
            sw_out.flags = stuttometer::EventFlags::CSWITCH_OUT_VOLUNTARY; // Target left voluntarily, incoming has 20ms duration

            stuttometer::ProviderContext pctx{};
            pctx.kernel_dpc_active = true;
            pctx.kernel_cswitch_active = true;
            pctx.kernel_disk_active = true;

            auto rep = correlator.correlate({sw_out}, trig, qpc_freq, pctx);
            bool has_smi = false;
            for (const auto& d : rep.diagnoses) {
                if (d.hypothesis == "unprofiled_hardware_or_smi_stall") has_smi = true;
            }
            STUTTO_ASSERT(has_smi);
            std::cout << "  -> CSwitch switch-out core_cswitch_preempt_us isolation PASSED.\n";
        }

        // Mixed-refresh DWM_GLITCH scoring, non-adjacent DWM non-veto, and malformed saturation guard
        {
            const uint64_t qpc_freq = stuttometer::get_qpc_frequency();
            const uint64_t trig_qpc = stuttometer::get_current_qpc() + stuttometer::ms_to_qpc_delta(300.0, qpc_freq);
            stuttometer::DriverSymbolResolver resolver;
            stuttometer::CorrelationEngine correlator(resolver);
            stuttometer::CorrelateOptions opts{};
            opts.hardware_vblank_ms = 5.0; // 200 Hz primary

            stuttometer::ProviderContext pctx{};
            pctx.kernel_dpc_active = true;

            // 1. DWM_GLITCH trigger on 60 Hz secondary (33.3ms, baseline_avg_ms=16.67) -> ~0.667, NOT 0.75
            stuttometer::TriggerInfo trig_dwm{};
            trig_dwm.source = stuttometer::TriggerSource::DWM_GLITCH;
            trig_dwm.reason = stuttometer::TriggerReason::DWM_COMPOSITOR_GLITCH;
            trig_dwm.trigger_timestamp_qpc = trig_qpc;
            trig_dwm.duration_ms = 33.3;
            trig_dwm.baseline_avg_ms = 16.67;
            trig_dwm.glitch_count = 2;
            auto rep_dwm = correlator.correlate({}, trig_dwm, qpc_freq, opts, pctx);
            STUTTO_ASSERT(!rep_dwm.diagnoses.empty());
            STUTTO_ASSERT(rep_dwm.diagnoses[0].hypothesis == "dwm_compositor_stall");
            STUTTO_ASSERT(rep_dwm.diagnoses[0].confidence >= 0.65 && rep_dwm.diagnoses[0].confidence <= 0.68);

            // 2. Non-adjacent DWM candidate (-150ms) does NOT veto gpu_pipeline_stall
            stuttometer::TriggerInfo trig_dxgi{};
            trig_dxgi.source = stuttometer::TriggerSource::DXGI_PRESENT_STUTTER;
            trig_dxgi.reason = stuttometer::TriggerReason::STATIC_THRESHOLD;
            trig_dxgi.trigger_timestamp_qpc = trig_qpc;
            trig_dxgi.duration_ms = 30.0;
            trig_dxgi.target_pid = 4242;

            stuttometer::EtwEventRecord dwm_far{};
            dwm_far.category = static_cast<uint16_t>(stuttometer::EventCategory::DWM_GLITCH);
            dwm_far.qpc_timestamp = trig_qpc - stuttometer::ms_to_qpc_delta(150.0, qpc_freq);
            dwm_far.duration_us = 20000;
            dwm_far.payload.dwm = { 4, 5000 };
            auto rep_far = correlator.correlate({dwm_far}, trig_dxgi, qpc_freq, opts, pctx);
            bool saw_gpu_far = false;
            for (const auto& d : rep_far.diagnoses) {
                if (d.hypothesis == "gpu_pipeline_stall") saw_gpu_far = true;
            }
            STUTTO_ASSERT(saw_gpu_far);

            // 3. Adjacent >=2-vblank DWM candidate DOES veto gpu_pipeline_stall
            stuttometer::EtwEventRecord dwm_near = dwm_far;
            dwm_near.qpc_timestamp = trig_qpc - stuttometer::ms_to_qpc_delta(5.0, qpc_freq);
            auto rep_near = correlator.correlate({dwm_near}, trig_dxgi, qpc_freq, opts, pctx);
            for (const auto& d : rep_near.diagnoses) {
                STUTTO_ASSERT(d.hypothesis != "gpu_pipeline_stall");
            }

            // 4. Malformed DWM record (missed_vblanks=0, vblank_us=1, duration_us=UINT32_MAX) -> no UB
            stuttometer::EtwEventRecord dwm_bad{};
            dwm_bad.category = static_cast<uint16_t>(stuttometer::EventCategory::DWM_GLITCH);
            dwm_bad.qpc_timestamp = trig_qpc;
            dwm_bad.duration_us = UINT32_MAX;
            dwm_bad.payload.dwm = { 0, 1 };
            auto rep_bad = correlator.correlate({dwm_bad}, trig_dxgi, qpc_freq, opts, pctx);
            STUTTO_ASSERT(!rep_bad.diagnoses.empty());
            std::cout << "  -> Mixed-refresh DWM scoring, non-adjacent non-veto & UB guard PASSED.\n";
        }

        // Audio GlitchDetection Monitor-All caveat guard & fallback AUDIO_GLITCH evidence
        {
            const uint64_t qpc_freq = stuttometer::get_qpc_frequency();
            const uint64_t trig_qpc = stuttometer::get_current_qpc() + stuttometer::ms_to_qpc_delta(300.0, qpc_freq);
            stuttometer::DriverSymbolResolver resolver;
            stuttometer::CorrelationEngine correlator(resolver);
            stuttometer::CorrelateOptions opts{};
            stuttometer::ProviderContext pctx{};
            pctx.kernel_dpc_active = true;
            pctx.kernel_cswitch_active = false;

            stuttometer::EtwEventRecord audio_rec{};
            audio_rec.category = static_cast<uint16_t>(stuttometer::EventCategory::AUDIO);
            audio_rec.event_id = 38;
            audio_rec.auxiliary_data = 38;
            audio_rec.flags = stuttometer::EventFlags::AUDIO_BUFFER_UNDERRUN;
            audio_rec.payload.audio.glitch_count = 1;
            audio_rec.pid = 14716;
            audio_rec.tid = 8864;
            audio_rec.cpu_index = 2;
            audio_rec.qpc_timestamp = trig_qpc;

            // 1. Monitor-All (target_pid == 0): caveat absent, fallback AUDIO_GLITCH evidence present
            stuttometer::TriggerInfo trig_all{};
            trig_all.source = stuttometer::TriggerSource::AUDIO_GLITCH;
            trig_all.reason = stuttometer::TriggerReason::AUDIO_BUFFER_UNDERRUN;
            trig_all.trigger_timestamp_qpc = trig_qpc;
            trig_all.target_pid = 0;
            trig_all.audio_origin_pid = 14716;
            trig_all.glitch_count = 1;

            auto rep_all = correlator.correlate({audio_rec}, trig_all, qpc_freq, opts, pctx);
            STUTTO_ASSERT(!rep_all.diagnoses.empty());
            STUTTO_ASSERT(rep_all.diagnoses[0].summary.find("correlational, not causal") == std::string::npos);
            STUTTO_ASSERT(!rep_all.diagnoses[0].evidence.empty());
            STUTTO_ASSERT(rep_all.diagnoses[0].evidence[0].event_type == "AUDIO_GLITCH");
            STUTTO_ASSERT(rep_all.diagnoses[0].evidence[0].driver_module == "audiodg.exe");
            STUTTO_ASSERT(rep_all.diagnoses[0].evidence[0].extra_info.find("Event 38") != std::string::npos);

            // 2. Targeted (target_pid == 5000 != audio_origin_pid): caveat present
            stuttometer::TriggerInfo trig_tgt = trig_all;
            trig_tgt.target_pid = 5000;
            auto rep_tgt = correlator.correlate({audio_rec}, trig_tgt, qpc_freq, opts, pctx);
            STUTTO_ASSERT(!rep_tgt.diagnoses.empty());
            STUTTO_ASSERT(rep_tgt.diagnoses[0].summary.find("correlational, not causal") != std::string::npos);
            std::cout << "  -> Audio GlitchDetection Monitor-All caveat & fallback evidence PASSED.\n";
        }

        // Phase 4 Regression Tests: H-7, H-8, H-9, M-7, M-11, L-8
        {
            std::cout << "[TEST] Phase 4 Correlator: H-7 PSO filter, H-8 ranking, H-9 switch-out, M-7 D4 overlap, M-11 NaN...\n";
            const uint64_t qpc_freq = 10'000'000ULL;
            const uint64_t trig_qpc = 500'000'000ULL;
            stuttometer::DriverSymbolResolver resolver;
            stuttometer::CorrelatorThresholds thresh{};
            stuttometer::CorrelationEngine correlator(resolver, thresh);
            stuttometer::CorrelateOptions opts{};
            opts.window_pre_ms = 250.0;
            opts.window_post_ms = 30.0;
            opts.correlation_post_ms = 30.0;
            stuttometer::ProviderContext pctx{};
            pctx.kernel_dpc_active = true;
            pctx.kernel_disk_active = true;
            pctx.kernel_cswitch_active = true;
            pctx.user_vram_paging_active = true;
            pctx.user_d3d12_active = true;
            pctx.user_dwm_active = true;

            stuttometer::TriggerInfo trig{};
            trig.source = stuttometer::TriggerSource::DXGI_PRESENT_STUTTER;
            trig.reason = stuttometer::TriggerReason::STATIC_THRESHOLD;
            trig.trigger_timestamp_qpc = trig_qpc;
            trig.duration_ms = 120.0;
            trig.baseline_avg_ms = 10.0;
            trig.baseline_fps = 100.0;
            trig.spike_ratio = 12.0;
            trig.target_pid = 1000;
            trig.target_tid = 2000;

            // H-7: Unrelated-PID D3D12_PSO_CREATE must be excluded
            {
                stuttometer::EtwEventRecord bg_pso{};
                bg_pso.category = static_cast<uint16_t>(stuttometer::EventCategory::D3D12_PSO_CREATE);
                bg_pso.qpc_timestamp = trig_qpc;
                bg_pso.pid = 9999; // unrelated
                bg_pso.tid = 8888;
                bg_pso.duration_us = 80'000;
                auto rep = correlator.correlate({bg_pso}, trig, qpc_freq, opts, pctx);
                for (const auto& d : rep.diagnoses) {
                    STUTTO_ASSERT(d.hypothesis != "d3d12_shader_pso_compilation_stall");
                }
            }

            // H-8: Target VRAM/Disk candidate must outrank slightly larger background candidate
            {
                stuttometer::EtwEventRecord bg_disk{};
                bg_disk.category = static_cast<uint16_t>(stuttometer::EventCategory::DISK);
                bg_disk.qpc_timestamp = trig_qpc;
                bg_disk.pid = 9999;
                bg_disk.duration_us = 25'000;
                bg_disk.auxiliary_data = 4096;

                stuttometer::EtwEventRecord tgt_disk = bg_disk;
                tgt_disk.pid = 1000;
                tgt_disk.duration_us = 20'000;

                auto rep_disk = correlator.correlate({bg_disk, tgt_disk}, trig, qpc_freq, opts, pctx);
                bool found_disk = false;
                for (const auto& d : rep_disk.diagnoses) {
                    if (d.hypothesis == "disk_io_stall") {
                        found_disk = true;
                        STUTTO_ASSERT(!d.evidence.empty());
                        STUTTO_ASSERT(d.evidence[0].pid == 1000);
                    }
                }
                STUTTO_ASSERT(found_disk);

                stuttometer::EtwEventRecord bg_vram{};
                bg_vram.category = static_cast<uint16_t>(stuttometer::EventCategory::DXGKRNL_VRAM_PAGING);
                bg_vram.qpc_timestamp = trig_qpc;
                bg_vram.pid = 9999;
                bg_vram.flags = stuttometer::EventFlags::VRAM_DEMOTED_COMMITMENT;
                bg_vram.auxiliary_data = 160ULL * 1024ULL * 1024ULL;

                stuttometer::EtwEventRecord tgt_vram = bg_vram;
                tgt_vram.pid = 1000;
                tgt_vram.auxiliary_data = 140ULL * 1024ULL * 1024ULL;

                auto rep_vram = correlator.correlate({bg_vram, tgt_vram}, trig, qpc_freq, opts, pctx);
                bool found_vram = false;
                for (const auto& d : rep_vram.diagnoses) {
                    if (d.hypothesis == "vram_exhaustion_paging_stall") {
                        found_vram = true;
                        STUTTO_ASSERT(!d.evidence.empty());
                        STUTTO_ASSERT(d.evidence[0].pid == 1000);
                        STUTTO_ASSERT(d.evidence[0].routine_address == "0x0000000000000000"); // L-8
                    }
                }
                STUTTO_ASSERT(found_vram);

                // DWM per-candidate vblank normalization (H-8)
                stuttometer::EtwEventRecord dwm_200hz{};
                dwm_200hz.category = static_cast<uint16_t>(stuttometer::EventCategory::DWM_GLITCH);
                dwm_200hz.qpc_timestamp = trig_qpc;
                dwm_200hz.pid = 4;
                dwm_200hz.duration_us = 15'000; // 3 vblanks at 200Hz (5ms)
                dwm_200hz.payload.dwm.vblank_us = 5'000;
                dwm_200hz.payload.dwm.missed_vblanks = 0; // test fallback L-8

                stuttometer::EtwEventRecord dwm_60hz{};
                dwm_60hz.category = static_cast<uint16_t>(stuttometer::EventCategory::DWM_GLITCH);
                dwm_60hz.qpc_timestamp = trig_qpc;
                dwm_60hz.pid = 4;
                dwm_60hz.duration_us = 18'000; // ~1 vblank at 60Hz (16.67ms)
                dwm_60hz.payload.dwm.vblank_us = 16'667;
                dwm_60hz.payload.dwm.missed_vblanks = 1;

                auto rep_dwm = correlator.correlate({dwm_60hz, dwm_200hz}, trig, qpc_freq, opts, pctx);
                bool found_dwm = false;
                for (const auto& d : rep_dwm.diagnoses) {
                    if (d.hypothesis == "dwm_compositor_stall") {
                        found_dwm = true;
                        STUTTO_ASSERT(!d.evidence.empty());
                        STUTTO_ASSERT(d.evidence[0].duration_us == 15'000);
                        STUTTO_ASSERT(d.evidence[0].extra_info == "Missed vblanks: 3"); // L-8
                    }
                }
                STUTTO_ASSERT(found_dwm);
            }

            // H-9: CSWITCH switch-out at +345 ms must be rejected despite long duration overlapping window
            {
                stuttometer::EtwEventRecord late_out{};
                late_out.category = static_cast<uint16_t>(stuttometer::EventCategory::CSWITCH);
                late_out.qpc_timestamp = trig_qpc + 345ULL * 10'000ULL;
                late_out.pid = 9999;
                late_out.tid = 8888;
                late_out.duration_us = 400'000; // start_offset_ms = -55ms, but switch-out is at +345ms
                late_out.payload.cswitch.prev_pid = 1000;
                late_out.payload.cswitch.prev_tid = 2000;

                auto rep_cs = correlator.correlate({late_out}, trig, qpc_freq, opts, pctx);
                for (const auto& d : rep_cs.diagnoses) {
                    STUTTO_ASSERT(d.hypothesis != "context_switch_interference");
                }
            }

            // M-7: D4 interval overlap detects a PSO ending after +5ms that started inside the stall gap
            {
                stuttometer::EtwEventRecord spanning_pso{};
                spanning_pso.category = static_cast<uint16_t>(stuttometer::EventCategory::D3D12_PSO_CREATE);
                spanning_pso.qpc_timestamp = trig_qpc + 20ULL * 10'000ULL; // ends at +20ms
                spanning_pso.pid = 1000;
                spanning_pso.tid = 2000;
                spanning_pso.duration_us = 80'000; // starts at -60ms (inside [-125, +5]ms gap)

                // Add post-frame timeline so classify_event_context runs past empty check
                std::vector<stuttometer::EtwEventRecord> snap;
                snap.push_back(spanning_pso);
                for (int i = -2; i <= 2; ++i) {
                    stuttometer::EtwEventRecord f{};
                    f.category = static_cast<uint16_t>(stuttometer::EventCategory::DXGI);
                    f.pid = 1000;
                    f.duration_us = 10'000;
                    f.qpc_timestamp = (i >= 0)
                        ? (trig_qpc + static_cast<uint64_t>(i) * 100'000ULL)
                        : (trig_qpc - static_cast<uint64_t>(-i) * 100'000ULL);
                    snap.push_back(f);
                }
                auto rep_d4 = correlator.correlate(snap, trig, qpc_freq, opts, pctx);
                STUTTO_ASSERT(rep_d4.event_context.stutter_evidence_dominant);
            }

            // M-11: NaN / Inf trigger fields are sanitized cleanly
            {
                stuttometer::TriggerInfo nan_trig = trig;
                nan_trig.duration_ms = std::numeric_limits<double>::quiet_NaN();
                nan_trig.baseline_avg_ms = std::numeric_limits<double>::infinity();
                nan_trig.baseline_fps = -std::numeric_limits<double>::infinity();
                nan_trig.spike_ratio = std::numeric_limits<double>::quiet_NaN();

                auto rep_nan = correlator.correlate({}, nan_trig, qpc_freq, opts, pctx);
                STUTTO_ASSERT(std::isfinite(rep_nan.trigger.duration_ms));
                STUTTO_ASSERT(std::isfinite(rep_nan.trigger.baseline_avg_ms));
                STUTTO_ASSERT(std::isfinite(rep_nan.trigger.baseline_fps));
                STUTTO_ASSERT(std::isfinite(rep_nan.trigger.spike_ratio));
                for (const auto& d : rep_nan.diagnoses) {
                    STUTTO_ASSERT(std::isfinite(d.confidence));
                }
            }

            std::cout << "  -> Phase 4 Correlator regression tests PASSED.\n";
        }

        // Issue #5: Provider-aware insufficient_evidence summary branches
        {
            std::cout << "[TEST] Validating provider-aware insufficient_evidence summary branches (Issue #5)...\n";
            const uint64_t qpc_freq = 10'000'000ULL;
            stuttometer::DriverSymbolResolver resolver;
            stuttometer::CorrelatorThresholds thresh{};
            stuttometer::CorrelationEngine correlator(resolver, thresh);

            stuttometer::TriggerInfo trig{};
            trig.source = stuttometer::TriggerSource::DXGI_PRESENT_STUTTER;
            trig.reason = stuttometer::TriggerReason::NONE;
            trig.trigger_timestamp_qpc = 500ULL * 10'000ULL;
            trig.duration_ms = 20.0; // Below 60Hz SMI threshold (33.34 ms) so fallback is insufficient_evidence
            trig.baseline_avg_ms = 0.0;
            trig.spike_ratio = 0.0;
            trig.target_pid = 1000;
            trig.target_tid = 2000;

            std::vector<stuttometer::EtwEventRecord> empty_snap;

            // 1. All 4 kernel providers active -> exact legacy wording
            {
                stuttometer::CorrelateOptions opts{};
                opts.provider_tier = "full";
                stuttometer::ProviderContext p_all{};
                auto rep = correlator.correlate(empty_snap, trig, qpc_freq, opts, p_all);
                STUTTO_ASSERT(!rep.diagnoses.empty());
                STUTTO_ASSERT(rep.diagnoses[0].hypothesis == "insufficient_evidence");
                STUTTO_ASSERT(std::abs(rep.diagnoses[0].confidence - 0.15) < 1e-6);
                STUTTO_ASSERT(rep.diagnoses[0].summary ==
                    "No decisive kernel-level driver DPC, disk stall, or thread preemption anomalies were detected in this window.");
                STUTTO_ASSERT(rep.diagnoses[0].summary.find("\xE2\x80\x94") == std::string::npos);
            }

            // 2. All 4 kernel providers inactive under full tier -> degraded warning
            {
                stuttometer::CorrelateOptions opts{};
                opts.provider_tier = "full";
                stuttometer::ProviderContext p_none{};
                p_none.kernel_dpc_active = false;
                p_none.kernel_disk_active = false;
                p_none.kernel_cswitch_active = false;
                p_none.kernel_pagefault_active = false;
                auto rep = correlator.correlate(empty_snap, trig, qpc_freq, opts, p_none);
                STUTTO_ASSERT(!rep.diagnoses.empty());
                STUTTO_ASSERT(rep.diagnoses[0].hypothesis == "insufficient_evidence");
                STUTTO_ASSERT(std::abs(rep.diagnoses[0].confidence - 0.15) < 1e-6);
                STUTTO_ASSERT(rep.diagnoses[0].summary.find("Kernel ETW session inactive") != std::string::npos);
                STUTTO_ASSERT(rep.diagnoses[0].summary.find("could not be performed") != std::string::npos);
                STUTTO_ASSERT(rep.diagnoses[0].summary.find("\xE2\x80\x94") == std::string::npos);
            }

            // 3. All 4 kernel providers inactive under minimal tier -> minimal tier wording
            {
                stuttometer::CorrelateOptions opts{};
                opts.provider_tier = "minimal";
                stuttometer::ProviderContext p_min{};
                p_min.kernel_dpc_active = false;
                p_min.kernel_disk_active = false;
                p_min.kernel_cswitch_active = false;
                p_min.kernel_pagefault_active = false;
                auto rep = correlator.correlate(empty_snap, trig, qpc_freq, opts, p_min);
                STUTTO_ASSERT(!rep.diagnoses.empty());
                STUTTO_ASSERT(rep.diagnoses[0].hypothesis == "insufficient_evidence");
                STUTTO_ASSERT(rep.diagnoses[0].summary.find("Minimal provider tier active") != std::string::npos);
                STUTTO_ASSERT(rep.diagnoses[0].summary.find("\xE2\x80\x94") == std::string::npos);
            }

            // 4. Partial coverage (standard tier: CSwitch off, DPC/Disk/PageFault active)
            {
                stuttometer::CorrelateOptions opts{};
                opts.provider_tier = "standard";
                stuttometer::ProviderContext p_std{};
                p_std.kernel_dpc_active = true;
                p_std.kernel_disk_active = true;
                p_std.kernel_pagefault_active = true;
                p_std.kernel_cswitch_active = false;
                auto rep = correlator.correlate(empty_snap, trig, qpc_freq, opts, p_std);
                STUTTO_ASSERT(!rep.diagnoses.empty());
                STUTTO_ASSERT(rep.diagnoses[0].hypothesis == "insufficient_evidence");
                STUTTO_ASSERT(rep.diagnoses[0].summary.find("active kernel providers (DPC/ISR, Disk I/O, Page Fault)") != std::string::npos);
                STUTTO_ASSERT(rep.diagnoses[0].summary.find("Inactive: Context Switch (not enabled in standard tier).") != std::string::npos);
                STUTTO_ASSERT(rep.diagnoses[0].summary.find("\xE2\x80\x94") == std::string::npos);

                // Step 16 non-contradiction check on healthy standard tier
                auto trig_smi = trig;
                trig_smi.duration_ms = 50.0;
                auto rep_smi = correlator.correlate(empty_snap, trig_smi, qpc_freq, opts, p_std);
                STUTTO_ASSERT(!rep_smi.diagnoses.empty());
                STUTTO_ASSERT(rep_smi.diagnoses[0].hypothesis == "unprofiled_hardware_or_smi_stall");
                STUTTO_ASSERT(std::abs(rep_smi.diagnoses[0].confidence - 0.30) < 1e-4);
                STUTTO_ASSERT(rep_smi.diagnoses[0].summary.find("CSwitch: INACTIVE") != std::string::npos);
                STUTTO_ASSERT(rep_smi.diagnoses[0].summary.find("\xE2\x80\x94") == std::string::npos);
            }

            // 5. All-inactive standard tier (omits Context Switch since not enabled in standard)
            {
                stuttometer::CorrelateOptions opts{};
                opts.provider_tier = "standard";
                stuttometer::ProviderContext p_none{};
                p_none.kernel_dpc_active = false;
                p_none.kernel_disk_active = false;
                p_none.kernel_cswitch_active = false;
                p_none.kernel_pagefault_active = false;
                auto rep = correlator.correlate(empty_snap, trig, qpc_freq, opts, p_none);
                STUTTO_ASSERT(!rep.diagnoses.empty());
                STUTTO_ASSERT(rep.diagnoses[0].hypothesis == "insufficient_evidence");
                STUTTO_ASSERT(rep.diagnoses[0].summary.find("Kernel ETW session inactive") != std::string::npos);
                STUTTO_ASSERT(rep.diagnoses[0].summary.find("DPC/ISR, Disk I/O, and Page Fault") != std::string::npos);
                STUTTO_ASSERT(rep.diagnoses[0].summary.find("Context Switch") == std::string::npos);
                STUTTO_ASSERT(rep.diagnoses[0].summary.find("\xE2\x80\x94") == std::string::npos);
            }

            // 6. 1-active / 3-inactive partial case (exercises comma separator in inactive_list)
            {
                stuttometer::CorrelateOptions opts{};
                opts.provider_tier = "full";
                stuttometer::ProviderContext p_partial{};
                p_partial.kernel_dpc_active = true;
                p_partial.kernel_disk_active = false;
                p_partial.kernel_cswitch_active = false;
                p_partial.kernel_pagefault_active = false;
                auto rep = correlator.correlate(empty_snap, trig, qpc_freq, opts, p_partial);
                STUTTO_ASSERT(!rep.diagnoses.empty());
                STUTTO_ASSERT(rep.diagnoses[0].hypothesis == "insufficient_evidence");
                STUTTO_ASSERT(rep.diagnoses[0].summary.find("active kernel providers (DPC/ISR)") != std::string::npos);
                STUTTO_ASSERT(rep.diagnoses[0].summary.find("Inactive: Disk I/O, Context Switch, Page Fault.") != std::string::npos);
                STUTTO_ASSERT(rep.diagnoses[0].summary.find("\xE2\x80\x94") == std::string::npos);
            }

            // 7. Shared tier helpers (case-insensitive) + end-to-end "MINIMAL" check
            {
                STUTTO_ASSERT(stuttometer::is_minimal_provider_tier("minimal"));
                STUTTO_ASSERT(stuttometer::is_minimal_provider_tier("MINIMAL"));
                STUTTO_ASSERT(stuttometer::is_minimal_provider_tier("Minimal"));
                STUTTO_ASSERT(!stuttometer::is_minimal_provider_tier("standard"));
                STUTTO_ASSERT(!stuttometer::is_minimal_provider_tier("full"));
                STUTTO_ASSERT(!stuttometer::is_minimal_provider_tier(""));
                STUTTO_ASSERT(stuttometer::is_full_provider_tier("full"));
                STUTTO_ASSERT(stuttometer::is_full_provider_tier("FULL"));
                STUTTO_ASSERT(stuttometer::is_full_provider_tier("extended"));

                stuttometer::ProviderContext p_all_false{};
                p_all_false.kernel_dpc_active = false;
                p_all_false.kernel_disk_active = false;
                p_all_false.kernel_cswitch_active = false;
                p_all_false.kernel_pagefault_active = false;
                STUTTO_ASSERT(stuttometer::is_kernel_etw_degraded(p_all_false, "full"));
                STUTTO_ASSERT(stuttometer::is_kernel_etw_degraded(p_all_false, "standard"));
                STUTTO_ASSERT(!stuttometer::is_kernel_etw_degraded(p_all_false, "minimal"));
                STUTTO_ASSERT(!stuttometer::is_kernel_etw_degraded(p_all_false, "MINIMAL"));
                STUTTO_ASSERT(!stuttometer::is_kernel_etw_degraded(p_all_false, "Minimal"));

                stuttometer::CorrelateOptions opts{};
                opts.provider_tier = "MINIMAL";
                auto rep = correlator.correlate(empty_snap, trig, qpc_freq, opts, p_all_false);
                STUTTO_ASSERT(!rep.diagnoses.empty());
                STUTTO_ASSERT(rep.diagnoses[0].summary.find("Minimal provider tier active") != std::string::npos);
                STUTTO_ASSERT(rep.diagnoses[0].summary.find("Kernel ETW session inactive") == std::string::npos);
            }

            std::cout << "  -> Provider-aware insufficient_evidence summary branches PASSED.\n";
        }

        // Phase 6 C-05: A-11, F-05, F-02, A-12, A-13, A-14, CORR-05, A-41..A-44
        {
            std::cout << "[TEST] Phase 6 C-05: Correlator, severity & transition-suppression calibration...\n";
            const uint64_t qpc_freq = 10'000'000ULL;
            stuttometer::DriverSymbolResolver resolver;
            stuttometer::CorrelationEngine correlator(resolver);

            // 1. A-11: Quantized 60 Hz & 144 Hz DWM_GLITCH ratio tolerance
            {
                stuttometer::TriggerInfo t60{};
                t60.source = stuttometer::TriggerSource::DWM_GLITCH;
                t60.baseline_avg_ms = 16.6667;
                t60.duration_ms = 33.3333;
                t60.spike_ratio = 333333.0 / 166667.0; // ~1.999994 (< 2.0)
                STUTTO_ASSERT(stuttometer::classify_severity(t60, 16.6667) == stuttometer::MetricSeverity::WARNING);

                stuttometer::TriggerInfo t144{};
                t144.source = stuttometer::TriggerSource::DWM_GLITCH;
                t144.baseline_avg_ms = 6.9444;
                t144.duration_ms = 13.80;
                t144.spike_ratio = 13.80 / 6.9444; // ~1.987 (+0.05 >= 2.0)
                STUTTO_ASSERT(stuttometer::classify_severity(t144, 6.9444) == stuttometer::MetricSeverity::WARNING);
            }

            // 2. F-05: configured_warn_ratio for HIGH_REFRESH (1.4x) and CUSTOM (1.3x)
            {
                stuttometer::TriggerInfo t_hr{};
                t_hr.source = stuttometer::TriggerSource::DXGI_PRESENT_STUTTER;
                t_hr.baseline_avg_ms = 5.0; // 200 Hz native
                t_hr.duration_ms = 7.05;
                t_hr.spike_ratio = 1.41;
                STUTTO_ASSERT(stuttometer::classify_severity(t_hr, 5.0, 1.4) == stuttometer::MetricSeverity::WARNING);

                stuttometer::TriggerInfo t_custom{};
                t_custom.source = stuttometer::TriggerSource::DXGI_PRESENT_STUTTER;
                t_custom.baseline_avg_ms = 16.6667;
                t_custom.duration_ms = 22.0; // 1.32x
                t_custom.spike_ratio = 22.0 / 16.6667;
                STUTTO_ASSERT(stuttometer::classify_severity(t_custom, 16.6667, 1.3) == stuttometer::MetricSeverity::WARNING);
            }

            // 3. F-02 & DEC-6: standard-tier 24 FPS cutscene (no cswitch penalty) + A-12 Step 5 N < 6 non-suppression
            {
                stuttometer::TriggerInfo trig{};
                trig.source = stuttometer::TriggerSource::DXGI_PRESENT_STUTTER;
                trig.reason = stuttometer::TriggerReason::RELATIVE_SPIKE;
                trig.target_pid = 1234;
                trig.target_tid = 5678;
                trig.duration_ms = 200.0;
                trig.baseline_avg_ms = 16.67;
                trig.trigger_timestamp_qpc = 50'000'000ULL;

                stuttometer::CorrelateOptions opts{};
                opts.provider_tier = "standard";
                opts.enable_transition_salience = true;
                stuttometer::ProviderContext std_ctx{};
                std_ctx.kernel_dpc_active = true;
                std_ctx.kernel_cswitch_active = false; // intentionally off in standard tier
                std_ctx.kernel_disk_active = true;
                std_ctx.user_dwm_active = true;
                std_ctx.user_vram_paging_active = true;

                // 8 post frames at 41.67 ms (24 FPS cutscene, stable) -> regime step, full coverage (1.0)
                std::vector<stuttometer::EtwEventRecord> snap;
                uint64_t ts = trig.trigger_timestamp_qpc;
                for (int i = 0; i < 8; ++i) {
                    ts += stuttometer::ms_to_qpc_delta(41.67, qpc_freq);
                    stuttometer::EtwEventRecord dx{};
                    dx.category = static_cast<uint16_t>(stuttometer::EventCategory::DXGI);
                    dx.pid = trig.target_pid;
                    dx.tid = trig.target_tid;
                    dx.qpc_timestamp = ts;
                    dx.duration_us = 41670;
                    snap.push_back(dx);
                }
                auto rep_cutscene = correlator.correlate(snap, trig, qpc_freq, opts, std_ctx);
                STUTTO_ASSERT(rep_cutscene.event_context.classification == stuttometer::EventContextClass::STATE_TRANSITION);
                STUTTO_ASSERT(rep_cutscene.event_context.confidence >= stuttometer::transition_thresholds::POLICY_CONFIDENCE_GATE);
                STUTTO_ASSERT(rep_cutscene.event_context.policy_applied == true);

                // A-12: Step 5 with N = 5 (< REGIME_MIN_POST_SAMPLES = 6) + I/O burst must NOT classify as LOADING_SCREEN
                std::vector<stuttometer::EtwEventRecord> snap5;
                uint64_t ts5 = trig.trigger_timestamp_qpc;
                for (int i = 0; i < 5; ++i) {
                    ts5 += stuttometer::ms_to_qpc_delta(35.0, qpc_freq);
                    stuttometer::EtwEventRecord dx{};
                    dx.category = static_cast<uint16_t>(stuttometer::EventCategory::DXGI);
                    dx.pid = trig.target_pid;
                    dx.tid = trig.target_tid;
                    dx.qpc_timestamp = ts5;
                    dx.duration_us = 35000;
                    snap5.push_back(dx);
                }
                for (size_t i = 0; i < stuttometer::transition_thresholds::DISK_BURST_MIN_EVENTS; ++i) {
                    stuttometer::EtwEventRecord d{};
                    d.category = static_cast<uint16_t>(stuttometer::EventCategory::DISK);
                    d.pid = trig.target_pid;
                    d.auxiliary_data = 512ULL * 1024ULL;
                    d.duration_us = 5000;
                    d.qpc_timestamp = (i < 20)
                        ? (trig.trigger_timestamp_qpc + 1000ULL)
                        : (trig.trigger_timestamp_qpc - 1000ULL);
                    snap5.push_back(d);
                }
                auto rep5 = correlator.correlate(snap5, trig, qpc_freq, opts, std_ctx);
                STUTTO_ASSERT(rep5.event_context.classification != stuttometer::EventContextClass::LOADING_SCREEN);
            }

            // 4. A-14: Intra-process CSwitch attribution override to GAME_ENGINE
            {
                stuttometer::DiagnosticReport rep{};
                rep.trigger.target_pid = 4242;
                rep.target_process = "game.exe";
                stuttometer::Diagnosis d{};
                d.hypothesis = "context_switch_interference";
                d.confidence = 0.80;
                stuttometer::EvidenceItem ev{};
                ev.pid = 4242;
                ev.secondary_pid = 4242;
                ev.is_initiation = true;
                d.evidence.push_back(ev);
                rep.diagnoses.push_back(d);
                auto attr = stuttometer::compute_attribution(rep, 0);
                STUTTO_ASSERT(attr.tag == stuttometer::AttributionTag::GAME_ENGINE);
                STUTTO_ASSERT(attr.pid == 4242);
            }

            // 5. CORR-05: External-PID disk/pagefault/alloc/trim capped at 0.55 (loses to gpu_pipeline_stall)
            {
                stuttometer::TriggerInfo trig{};
                trig.source = stuttometer::TriggerSource::KERNEL_FRAME_STALL;
                trig.reason = stuttometer::TriggerReason::STATIC_THRESHOLD;
                trig.target_pid = 1000;
                trig.target_tid = 2000;
                trig.duration_ms = 80.0;
                trig.baseline_avg_ms = 16.67;
                trig.trigger_timestamp_qpc = 50'000'000ULL;

                stuttometer::EtwEventRecord ext_disk{};
                ext_disk.category = static_cast<uint16_t>(stuttometer::EventCategory::DISK);
                ext_disk.pid = 9999; // unrelated background browser/launcher
                ext_disk.duration_us = 100000;
                ext_disk.auxiliary_data = 1024 * 1024;
                ext_disk.qpc_timestamp = trig.trigger_timestamp_qpc - 10000ULL;

                stuttometer::ProviderContext ctx{};
                ctx.kernel_dpc_active = true;
                ctx.kernel_cswitch_active = true;
                ctx.kernel_disk_active = true;
                ctx.kernel_pagefault_active = true;
                ctx.kernel_memory_active = true;
                ctx.user_dwm_active = true;
                ctx.user_vram_paging_active = true;

                auto rep = correlator.correlate({ext_disk}, trig, qpc_freq, {}, ctx);
                STUTTO_ASSERT(!rep.diagnoses.empty());
                bool saw_disk = false;
                for (const auto& d : rep.diagnoses) {
                    if (d.hypothesis == "disk_io_stall") {
                        saw_disk = true;
                        STUTTO_ASSERT(d.confidence <= 0.550001);
                    }
                }
                STUTTO_ASSERT(saw_disk);
            }

            // 6. A-42: Provider gating suppresses VRAM/VirtualAlloc/WorkingSetTrim/PhysicalAlloc when flag is false
            {
                stuttometer::TriggerInfo trig{};
                trig.target_pid = 1000;
                trig.trigger_timestamp_qpc = 50'000'000ULL;
                stuttometer::EtwEventRecord vram{};
                vram.category = static_cast<uint16_t>(stuttometer::EventCategory::DXGKRNL_VRAM_PAGING);
                vram.pid = 1000;
                vram.flags = stuttometer::EventFlags::VRAM_DEMOTED_COMMITMENT;
                vram.auxiliary_data = 256ULL * 1024ULL * 1024ULL;
                vram.qpc_timestamp = trig.trigger_timestamp_qpc - 1000ULL;

                stuttometer::ProviderContext off_ctx{};
                off_ctx.user_vram_paging_active = false;
                auto rep = correlator.correlate({vram}, trig, qpc_freq, {}, off_ctx);
                for (const auto& d : rep.diagnoses) {
                    STUTTO_ASSERT(d.hypothesis != "vram_exhaustion_paging_stall");
                }
            }

            // 7. A-43 & A-44: FRAME_PACING_JUDDER MMIOFlip fallback + qpc_freq == 0 and 500
            {
                stuttometer::TriggerInfo jtrig{};
                jtrig.source = stuttometer::TriggerSource::FRAME_PACING_JUDDER;
                jtrig.reason = stuttometer::TriggerReason::CADENCE_JUDDER;
                jtrig.target_pid = 1000;
                jtrig.duration_ms = 50.0;
                jtrig.baseline_avg_ms = 16.67;
                jtrig.trigger_timestamp_qpc = 50'000'000ULL;

                stuttometer::EtwEventRecord mmio{};
                mmio.category = static_cast<uint16_t>(stuttometer::EventCategory::DXGKRNL_MMIOFLIP);
                mmio.pid = 1000;
                mmio.duration_us = 16667;
                mmio.qpc_timestamp = jtrig.trigger_timestamp_qpc;

                auto rep_q0 = correlator.correlate({mmio}, jtrig, 0);
                STUTTO_ASSERT(rep_q0.qpc_frequency > 0);
                STUTTO_ASSERT(!rep_q0.frame_timeline.empty());

                auto rep_q500 = correlator.correlate({mmio}, jtrig, 500);
                STUTTO_ASSERT(rep_q500.qpc_frequency == 500);
                STUTTO_ASSERT(!rep_q500.frame_timeline.empty());
            }

            // 8. A-13: > 10 DPC events where the 11th (in-gap, core-affine, dominant) triggers D4
            {
                stuttometer::TriggerInfo trig{};
                trig.source = stuttometer::TriggerSource::DXGI_PRESENT_STUTTER;
                trig.reason = stuttometer::TriggerReason::RELATIVE_SPIKE;
                trig.target_pid = 1000;
                trig.cpu_index = 2;
                trig.duration_ms = 200.0;
                trig.baseline_avg_ms = 16.67;
                trig.trigger_timestamp_qpc = 50'000'000ULL;

                std::vector<stuttometer::EtwEventRecord> snap;
                stuttometer::EtwEventRecord anchor_dx{};
                anchor_dx.category = static_cast<uint16_t>(stuttometer::EventCategory::DXGI);
                anchor_dx.pid = trig.target_pid;
                anchor_dx.duration_us = 200000;
                anchor_dx.qpc_timestamp = trig.trigger_timestamp_qpc;
                snap.push_back(anchor_dx);
                // 11 non-dominant or off-core higher-scoring DPCs first
                for (int i = 0; i < 11; ++i) {
                    stuttometer::EtwEventRecord dpc{};
                    dpc.category = static_cast<uint16_t>(stuttometer::EventCategory::DPC);
                    dpc.cpu_index = 0; // off-core
                    dpc.duration_us = 6000;
                    dpc.qpc_timestamp = trig.trigger_timestamp_qpc - 10000ULL * static_cast<uint64_t>(i + 1);
                    snap.push_back(dpc);
                }
                // Dominant in-gap core-affine DPC (lower offset rank? placed far back so sorted >= 10)
                stuttometer::EtwEventRecord dom{};
                dom.category = static_cast<uint16_t>(stuttometer::EventCategory::DPC);
                dom.cpu_index = 2;
                dom.duration_us = 5000;
                dom.qpc_timestamp = trig.trigger_timestamp_qpc - 2000000ULL; // -200 ms end? move in-gap:
                dom.qpc_timestamp = trig.trigger_timestamp_qpc - 100000ULL; // -10 ms end (in gap!)
                snap.push_back(dom);

                auto rep = correlator.correlate(snap, trig, qpc_freq);
                STUTTO_ASSERT(rep.event_context.stutter_evidence_dominant == true);
            }

            // 9. A-14: C2-6 preemptor PID propagation onto resumption record with prev_pid == 0
            {
                stuttometer::TriggerInfo trig{};
                trig.source = stuttometer::TriggerSource::DXGI_PRESENT_STUTTER;
                trig.reason = stuttometer::TriggerReason::RELATIVE_SPIKE;
                trig.target_pid = 1000;
                trig.target_tid = 2000;
                trig.duration_ms = 50.0;
                trig.baseline_avg_ms = 16.67;
                trig.trigger_timestamp_qpc = 50'000'000ULL;

                stuttometer::EtwEventRecord init_cs{};
                init_cs.category = static_cast<uint16_t>(stuttometer::EventCategory::CSWITCH);
                init_cs.pid = 7777; // preemptor
                init_cs.tid = 8888;
                init_cs.payload.cswitch.prev_pid = 1000;
                init_cs.payload.cswitch.prev_tid = 2000; // victim
                init_cs.qpc_timestamp = trig.trigger_timestamp_qpc - 200000ULL;

                stuttometer::EtwEventRecord res_cs{};
                res_cs.category = static_cast<uint16_t>(stuttometer::EventCategory::CSWITCH);
                res_cs.pid = 1000;
                res_cs.tid = 2000; // victim resumes
                res_cs.payload.cswitch.prev_pid = 0; // unresolved! should inherit 7777
                res_cs.payload.cswitch.prev_tid = 8888;
                res_cs.duration_us = 20000;
                res_cs.qpc_timestamp = trig.trigger_timestamp_qpc;

                auto rep = correlator.correlate({init_cs, res_cs}, trig, qpc_freq);
                bool found_propagated = false;
                for (const auto& d : rep.diagnoses) {
                    if (d.hypothesis == "context_switch_interference" && !d.evidence.empty()) {
                        found_propagated = (d.evidence[0].secondary_pid == 7777);
                    }
                }
                STUTTO_ASSERT(found_propagated);
            }

            std::cout << "  -> Phase 6 C-05 correlator & severity calibration tests PASSED.\n";
        }

        // Phase 9 (B-02 / FG-03): bimodal odd-N FG post-timeline burst collapse yields GAMEPLAY impulse
        {
            std::cout << "[TEST] Verifying Phase 9 FG odd-N post-timeline burst collapse (FG-03)...\n";
            stuttometer::DriverSymbolResolver resolver;
            stuttometer::CorrelationEngine correlator(resolver);
            const uint64_t qpc_freq = 10000000ULL;
            const uint64_t trig_qpc = 50000000ULL;
            const uint32_t pid = 4444;

            stuttometer::TriggerInfo trig{};
            trig.source = stuttometer::TriggerSource::DXGI_PRESENT_STUTTER;
            trig.reason = stuttometer::TriggerReason::RELATIVE_SPIKE;
            trig.trigger_timestamp_qpc = trig_qpc;
            trig.duration_ms = 65.0;
            trig.baseline_avg_ms = 10.27; // (0.4 + 0.4 + 30.0) / 3
            trig.target_pid = pid;

            std::vector<stuttometer::EtwEventRecord> recs;
            uint64_t ts = trig_qpc;
            stuttometer::EtwEventRecord anchor{};
            anchor.category = static_cast<uint16_t>(stuttometer::EventCategory::DXGI);
            anchor.qpc_timestamp = ts;
            anchor.pid = pid;
            anchor.duration_us = 65000;
            recs.push_back(anchor);
            // Post-window 3x MFG burst: 0.4, 0.4, 30.0 ms repeated
            for (int t = 0; t < 4; ++t) {
                for (uint32_t d_us : { 400U, 400U, 30000U }) {
                    ts += static_cast<uint64_t>(d_us) * 10ULL;
                    stuttometer::EtwEventRecord r{};
                    r.category = static_cast<uint16_t>(stuttometer::EventCategory::DXGI);
                    r.qpc_timestamp = ts;
                    r.pid = pid;
                    r.duration_us = d_us;
                    recs.push_back(r);
                }
            }
            stuttometer::CorrelateOptions opts{};
            opts.window_pre_ms = 100.0;
            opts.window_post_ms = 200.0;
            auto rep = correlator.correlate(recs, trig, qpc_freq, opts);
            STUTTO_ASSERT(rep.event_context.impulse_confirmed);
            STUTTO_ASSERT(rep.event_context.classification != stuttometer::EventContextClass::STATE_TRANSITION);
            std::cout << "  -> Phase 9 FG odd-N post-timeline burst collapse PASSED.\n";
        }

        // Phase R2 (#15): Case-insensitive provider_tier in transition_coverage()
        {
            std::cout << "[TEST] Phase R2 (#15): Case-insensitive provider_tier in transition_coverage()...\n";
            stuttometer::DriverSymbolResolver resolver;
            stuttometer::CorrelationEngine correlator(resolver);
            const uint64_t qpc_freq = 10000000ULL;
            const uint64_t base_qpc = 2000000000ULL;
            const uint32_t pid = 7790;
            const uint32_t tid = 9913;

            stuttometer::TriggerInfo trig{};
            trig.source = stuttometer::TriggerSource::DXGI_PRESENT_STUTTER;
            trig.reason = stuttometer::TriggerReason::RELATIVE_SPIKE;
            trig.trigger_timestamp_qpc = base_qpc;
            trig.duration_ms = 200.0;
            trig.baseline_avg_ms = 16.67;
            trig.target_pid = pid;
            trig.target_tid = tid;

            auto snap = make_synthetic_timeline(pid, tid, base_qpc, qpc_freq, 16.67, 200.0,
                {33.34, 33.34, 33.34, 33.34, 33.34, 33.34, 33.34, 33.34, 33.34, 33.34});

            stuttometer::ProviderContext p_ctx{};
            p_ctx.kernel_cswitch_active = false; // Disabled in standard tier

            stuttometer::CorrelateOptions opts_lower{};
            opts_lower.provider_tier = "standard";
            stuttometer::CorrelateOptions opts_upper{};
            opts_upper.provider_tier = "STANDARD";
            stuttometer::CorrelateOptions opts_mixed{};
            opts_mixed.provider_tier = "Standard";

            const auto rep_lower = correlator.correlate(snap, trig, qpc_freq, opts_lower, p_ctx);
            const auto rep_upper = correlator.correlate(snap, trig, qpc_freq, opts_upper, p_ctx);
            const auto rep_mixed = correlator.correlate(snap, trig, qpc_freq, opts_mixed, p_ctx);
            STUTTO_ASSERT(rep_lower.event_context.classification == stuttometer::EventContextClass::STATE_TRANSITION);
            STUTTO_ASSERT(std::abs(rep_lower.event_context.confidence - rep_upper.event_context.confidence) < 1e-9);
            STUTTO_ASSERT(std::abs(rep_lower.event_context.confidence - rep_mixed.event_context.confidence) < 1e-9);
            std::cout << "  -> Case-insensitive provider_tier in transition_coverage() PASSED.\n";
        }

        // Regression (Fix 2): Tier-aware software_coverage() for AUDIO_GLITCH SMI attribution
        {
            std::cout << "[TEST] Regression (Fix 2): standard vs full tier SMI confidence & attribution...\n";
            const uint64_t qpc_freq = stuttometer::get_qpc_frequency();
            stuttometer::DriverSymbolResolver resolver;
            stuttometer::CorrelationEngine correlator(resolver);
            stuttometer::TriggerInfo trig{};
            trig.source = stuttometer::TriggerSource::AUDIO_GLITCH;
            trig.trigger_timestamp_qpc = 10ULL * qpc_freq;
            trig.duration_ms = 0.0;
            trig.target_pid = 4000;
            trig.target_tid = 8000;

            std::vector<stuttometer::EtwEventRecord> snap;
            stuttometer::ProviderContext p_ctx{};
            p_ctx.kernel_dpc_active = true;
            p_ctx.kernel_disk_active = true;
            p_ctx.kernel_cswitch_active = false;
            p_ctx.user_dwm_active = true;
            p_ctx.user_vram_paging_active = true;

            // Standard tier (CSwitch intentionally disabled): 0.30 * 1.0 = 0.30 -> EXTERNAL_CONTENTION
            stuttometer::CorrelateOptions opts_std{};
            opts_std.provider_tier = "standard";
            auto rep_std = correlator.correlate(snap, trig, qpc_freq, opts_std, p_ctx);
            STUTTO_ASSERT(!rep_std.diagnoses.empty());
            STUTTO_ASSERT(rep_std.diagnoses[0].hypothesis == "unprofiled_hardware_or_smi_stall");
            STUTTO_ASSERT(std::abs(rep_std.diagnoses[0].confidence - 0.30) < 1e-6);
            STUTTO_ASSERT(rep_std.attribution == stuttometer::AttributionTag::EXTERNAL_CONTENTION);

            // Full tier (CSwitch requested but failed): 0.30 * (0.5 + 0.5 * 4/5) = 0.27 -> UNKNOWN
            stuttometer::CorrelateOptions opts_full{};
            opts_full.provider_tier = "full";
            auto rep_full = correlator.correlate(snap, trig, qpc_freq, opts_full, p_ctx);
            STUTTO_ASSERT(!rep_full.diagnoses.empty());
            STUTTO_ASSERT(rep_full.diagnoses[0].hypothesis == "unprofiled_hardware_or_smi_stall");
            STUTTO_ASSERT(std::abs(rep_full.diagnoses[0].confidence - 0.27) < 1e-6);
            STUTTO_ASSERT(rep_full.attribution == stuttometer::AttributionTag::UNKNOWN);
            std::cout << "  -> Tier-aware SMI confidence & attribution PASSED.\n";
        }

        // Regression (Fix 3): Stall-window CSwitch scoping, no cross-thread overlap double-count, no dead zone
        {
            std::cout << "[TEST] Regression (Fix 3): CSwitch windowing, overlap-free core & dead-zone fix...\n";
            const uint64_t qpc_freq = stuttometer::get_qpc_frequency();
            const uint64_t t0 = 10ULL * qpc_freq;
            stuttometer::DriverSymbolResolver resolver;
            stuttometer::CorrelationEngine correlator(resolver);
            stuttometer::ProviderContext p_full{};
            p_full.kernel_dpc_active = true;
            p_full.kernel_disk_active = true;
            p_full.kernel_cswitch_active = true;
            p_full.user_dwm_active = true;
            p_full.user_vram_paging_active = true;
            stuttometer::CorrelateOptions opts_full{};
            opts_full.provider_tier = "full";

            // Case A: Six 0.9ms preemptions spread across -230..-30ms (outside 60ms stall gap) must NOT veto gpu_pipeline_stall
            {
                stuttometer::TriggerInfo trig{};
                trig.source = stuttometer::TriggerSource::DXGI_PRESENT_STUTTER;
                trig.reason = stuttometer::TriggerReason::STATIC_THRESHOLD;
                trig.trigger_timestamp_qpc = t0;
                trig.duration_ms = 60.0;
                trig.target_pid = 4000;
                trig.target_tid = 8000;
                trig.cpu_index = 1;

                std::vector<stuttometer::EtwEventRecord> snap;
                for (int off_ms : {240, 210, 180, 150, 120, 90}) {
                    stuttometer::EtwEventRecord cs{};
                    cs.category = static_cast<uint16_t>(stuttometer::EventCategory::CSWITCH);
                    cs.qpc_timestamp = t0 - stuttometer::ms_to_qpc_delta(static_cast<double>(off_ms), qpc_freq);
                    cs.duration_us = 900;
                    cs.pid = 4000;
                    cs.tid = 8000;
                    cs.cpu_index = 1;
                    snap.push_back(cs);
                }
                auto rep = correlator.correlate(snap, trig, qpc_freq, opts_full, p_full);
                STUTTO_ASSERT(!rep.diagnoses.empty());
                STUTTO_ASSERT(rep.diagnoses[0].hypothesis == "gpu_pipeline_stall");
            }

            // Case B: Monitor-All AUDIO_GLITCH with 6 distinct threads overlapping 1.0ms waits must NOT double-count to veto SMI
            {
                stuttometer::TriggerInfo trig{};
                trig.source = stuttometer::TriggerSource::AUDIO_GLITCH;
                trig.trigger_timestamp_qpc = t0;
                trig.duration_ms = 0.0;
                trig.target_pid = 0;
                trig.target_tid = 0;
                trig.cpu_index = 2;

                std::vector<stuttometer::EtwEventRecord> snap;
                for (int i = 0; i < 6; ++i) {
                    stuttometer::EtwEventRecord cs{};
                    cs.category = static_cast<uint16_t>(stuttometer::EventCategory::CSWITCH);
                    cs.qpc_timestamp = t0 - stuttometer::ms_to_qpc_delta(5.0, qpc_freq);
                    cs.duration_us = 1000;
                    cs.tid = 3000 + i;
                    cs.cpu_index = 2;
                    snap.push_back(cs);
                }
                auto rep = correlator.correlate(snap, trig, qpc_freq, opts_full, p_full);
                STUTTO_ASSERT(!rep.diagnoses.empty());
                STUTTO_ASSERT(rep.diagnoses[0].hypothesis == "unprofiled_hardware_or_smi_stall");
            }

            // Case C: Single thread with six 1.2ms involuntary preemptions inside 50ms stall gap emits context_switch_interference
            {
                stuttometer::TriggerInfo trig{};
                trig.source = stuttometer::TriggerSource::DXGI_PRESENT_STUTTER;
                trig.reason = stuttometer::TriggerReason::STATIC_THRESHOLD;
                trig.trigger_timestamp_qpc = t0;
                trig.duration_ms = 50.0;
                trig.target_pid = 4000;
                trig.target_tid = 8000;
                trig.cpu_index = 3;

                std::vector<stuttometer::EtwEventRecord> snap;
                for (int off_ms : {40, 32, 24, 16, 8, 2}) {
                    stuttometer::EtwEventRecord cs{};
                    cs.category = static_cast<uint16_t>(stuttometer::EventCategory::CSWITCH);
                    cs.qpc_timestamp = t0 - stuttometer::ms_to_qpc_delta(static_cast<double>(off_ms), qpc_freq);
                    cs.duration_us = 1200;
                    cs.pid = 4000;
                    cs.tid = 8000;
                    cs.cpu_index = 3;
                    snap.push_back(cs);
                }
                auto rep = correlator.correlate(snap, trig, qpc_freq, opts_full, p_full);
                bool found_cswitch = false;
                for (const auto& d : rep.diagnoses) {
                    if (d.hypothesis == "context_switch_interference") found_cswitch = true;
                }
                STUTTO_ASSERT(found_cswitch);
                STUTTO_ASSERT(rep.diagnoses[0].hypothesis != "insufficient_evidence");
            }
            std::cout << "  -> CSwitch windowing, overlap-free core & dead-zone fix PASSED.\n";
        }

        // Regression (Fix 6): Dominant DPC / THERMAL_THROTTLE under enable_transition_salience + S4 strictly-post
        {
            std::cout << "[TEST] Regression (Fix 6): Transition salience vs DPC/thermal & S4 strictly-post...\n";
            const uint64_t qpc_freq = stuttometer::get_qpc_frequency();
            const uint64_t base_qpc = 20ULL * qpc_freq;
            constexpr uint32_t PID = 7100;
            constexpr uint32_t TID = 7200;
            stuttometer::DriverSymbolResolver resolver;
            stuttometer::CorrelationEngine correlator(resolver);
            stuttometer::CorrelateOptions opts{};
            opts.enable_transition_salience = true;
            opts.provider_tier = "standard";
            stuttometer::ProviderContext p_ctx{};
            p_ctx.kernel_dpc_active = true;
            p_ctx.kernel_disk_active = true;

            stuttometer::TriggerInfo trig{};
            trig.source = stuttometer::TriggerSource::DXGI_PRESENT_STUTTER;
            trig.reason = stuttometer::TriggerReason::RELATIVE_SPIKE;
            trig.trigger_timestamp_qpc = base_qpc;
            trig.duration_ms = 45.0;
            trig.baseline_avg_ms = 6.94; // 144 FPS
            trig.target_pid = PID;
            trig.target_tid = TID;
            trig.cpu_index = 4;

            std::vector<double> post_90fps(30, 11.11);
            // Sub-case A: Dominant core-affine 3.5ms DPC spike in-gap
            {
                auto snap = make_synthetic_timeline(PID, TID, base_qpc, qpc_freq, 6.94, 45.0, post_90fps);
                stuttometer::EtwEventRecord dpc{};
                dpc.category = static_cast<uint16_t>(stuttometer::EventCategory::DPC);
                dpc.cpu_index = 4;
                dpc.duration_us = 3500;
                dpc.qpc_timestamp = base_qpc - stuttometer::ms_to_qpc_delta(10.0, qpc_freq);
                snap.push_back(dpc);

                auto rep = correlator.correlate(snap, trig, qpc_freq, opts, p_ctx);
                STUTTO_ASSERT(rep.event_context.classification == stuttometer::EventContextClass::GAMEPLAY);
                STUTTO_ASSERT(rep.event_context.policy_applied == false);
            }

            // Sub-case B: THERMAL_THROTTLE in-window
            {
                auto snap = make_synthetic_timeline(PID, TID, base_qpc, qpc_freq, 6.94, 45.0, post_90fps);
                stuttometer::EtwEventRecord th{};
                th.category = static_cast<uint16_t>(stuttometer::EventCategory::THERMAL_THROTTLE);
                th.cpu_index = 4;
                th.auxiliary_data = 5;
                th.qpc_timestamp = base_qpc - stuttometer::ms_to_qpc_delta(10.0, qpc_freq);
                snap.push_back(th);

                auto rep = correlator.correlate(snap, trig, qpc_freq, opts, p_ctx);
                STUTTO_ASSERT(rep.event_context.classification == stuttometer::EventContextClass::GAMEPLAY);
                STUTTO_ASSERT(rep.event_context.policy_applied == false);
            }
            std::cout << "  -> Transition salience vs DPC/thermal & S4 strictly-post PASSED.\n";
        }

        std::cout << ">>> All Correlation Engine tests PASSED! <<<\n\n";
        return 0;
    } catch (const std::exception& e) {
        std::cerr << "\n[TEST FAILED] Exception: " << e.what() << "\n";
        return 1;
    }
}

