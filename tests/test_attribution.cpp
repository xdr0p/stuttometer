#include "test_common.hpp"
#include "stuttometer/correlator.hpp"
#include "stuttometer/privilege_utils.hpp"
#include <iostream>

static void test_attribution_low_confidence() {
    stuttometer::DiagnosticReport report;
    report.target_process = "Game.exe";
    report.trigger.target_pid = 1234;

    // 1. Empty diagnoses
    auto res1 = stuttometer::compute_attribution(report, 999);
    STUTTO_ASSERT(res1.tag == stuttometer::AttributionTag::UNKNOWN);
    STUTTO_ASSERT(res1.pid == 0);
    STUTTO_ASSERT(res1.process == "Unknown");
    STUTTO_ASSERT(!res1.redacted);

    // 2. Low confidence (< 0.30)
    stuttometer::Diagnosis diag;
    diag.hypothesis = "dpc_isr_spike";
    diag.confidence = 0.25;
    report.diagnoses.push_back(diag);

    auto res2 = stuttometer::compute_attribution(report, 999);
    STUTTO_ASSERT(res2.tag == stuttometer::AttributionTag::UNKNOWN);
    STUTTO_ASSERT(res2.pid == 0);
    STUTTO_ASSERT(res2.process == "Unknown");
    STUTTO_ASSERT(!res2.redacted);

    std::cout << "[TEST] Low confidence & empty diagnoses PASSED.\n";
}

static void test_attribution_all_hypotheses() {
    uint32_t fake_dwm_pid = 8888;

    auto make_report = [](const std::string& hyp, double conf = 0.85) {
        stuttometer::DiagnosticReport r;
        r.target_process = "Game.exe";
        r.trigger.target_pid = 1234;
        stuttometer::Diagnosis diag;
        diag.hypothesis = hyp;
        diag.confidence = conf;
        r.diagnoses.push_back(diag);
        return r;
    };

    // 1. dpc_isr_spike (with driver)
    {
        auto r = make_report("dpc_isr_spike");
        stuttometer::EvidenceItem ev;
        ev.driver_module = "nvlddmkm.sys";
        r.diagnoses[0].evidence.push_back(ev);
        auto res = stuttometer::compute_attribution(r, fake_dwm_pid);
        STUTTO_ASSERT(res.tag == stuttometer::AttributionTag::EXTERNAL_CONTENTION);
        STUTTO_ASSERT(res.pid == 4);
        STUTTO_ASSERT(res.process == "nvlddmkm.sys (System)");
        STUTTO_ASSERT(!res.redacted);
    }
    // dpc_isr_spike (unresolved)
    {
        auto r = make_report("dpc_isr_spike");
        auto res = stuttometer::compute_attribution(r, fake_dwm_pid);
        STUTTO_ASSERT(res.tag == stuttometer::AttributionTag::EXTERNAL_CONTENTION);
        STUTTO_ASSERT(res.pid == 4);
        STUTTO_ASSERT(res.process == "System (unresolved driver)");
    }

    // 2. disk_io_stall
    {
        auto r = make_report("disk_io_stall");
        stuttometer::EvidenceItem ev;
        ev.pid = 4;
        r.diagnoses[0].evidence.push_back(ev);
        auto res = stuttometer::compute_attribution(r, fake_dwm_pid);
        STUTTO_ASSERT(res.tag == stuttometer::AttributionTag::EXTERNAL_CONTENTION);
        STUTTO_ASSERT(res.pid == 4);
        STUTTO_ASSERT(!res.process.empty());
    }

    // 3. context_switch_interference
    {
        auto r = make_report("context_switch_interference");
        stuttometer::EvidenceItem ev;
        ev.secondary_pid = 5678;
        r.diagnoses[0].evidence.push_back(ev);
        auto res = stuttometer::compute_attribution(r, fake_dwm_pid);
        STUTTO_ASSERT(res.tag == stuttometer::AttributionTag::EXTERNAL_CONTENTION);
        STUTTO_ASSERT(res.pid == 5678);
    }

    // 4. gpu_pipeline_stall
    {
        auto r = make_report("gpu_pipeline_stall");
        auto res = stuttometer::compute_attribution(r, fake_dwm_pid);
        STUTTO_ASSERT(res.tag == stuttometer::AttributionTag::GAME_ENGINE);
        STUTTO_ASSERT(res.pid == 1234);
        STUTTO_ASSERT(res.process == "Game.exe");
    }

    // 5. dwm_compositor_stall
    {
        auto r = make_report("dwm_compositor_stall");
        auto res = stuttometer::compute_attribution(r, fake_dwm_pid);
        STUTTO_ASSERT(res.tag == stuttometer::AttributionTag::DWM_COMPOSITION);
        STUTTO_ASSERT(res.pid == fake_dwm_pid);
        STUTTO_ASSERT(res.process == "dwm.exe");
    }
    {
        auto r = make_report("dwm_compositor_stall");
        auto res = stuttometer::compute_attribution(r, 0); // unresolved dwm
        STUTTO_ASSERT(res.tag == stuttometer::AttributionTag::DWM_COMPOSITION);
        STUTTO_ASSERT(res.pid == 4);
        STUTTO_ASSERT(res.process == "dwm.exe (unresolved, System)");
    }

    // 6. page_fault_stall (target vs external)
    {
        auto r = make_report("page_fault_stall");
        stuttometer::EvidenceItem ev;
        ev.pid = 1234; // target
        r.diagnoses[0].evidence.push_back(ev);
        auto res = stuttometer::compute_attribution(r, fake_dwm_pid);
        STUTTO_ASSERT(res.tag == stuttometer::AttributionTag::GAME_ENGINE);
        STUTTO_ASSERT(res.pid == 1234);
        STUTTO_ASSERT(res.process == "Game.exe");
    }
    {
        auto r = make_report("page_fault_stall");
        stuttometer::EvidenceItem ev;
        ev.pid = 9999; // external
        r.diagnoses[0].evidence.push_back(ev);
        auto res = stuttometer::compute_attribution(r, fake_dwm_pid);
        STUTTO_ASSERT(res.tag == stuttometer::AttributionTag::EXTERNAL_CONTENTION);
        STUTTO_ASSERT(res.pid == 9999);
    }

    // 7. thermal_throttle
    {
        auto r = make_report("thermal_throttle");
        auto res = stuttometer::compute_attribution(r, fake_dwm_pid);
        STUTTO_ASSERT(res.tag == stuttometer::AttributionTag::EXTERNAL_CONTENTION);
        STUTTO_ASSERT(res.pid == 0);
        STUTTO_ASSERT(res.process == "CPU Thermal Throttling (Hardware)");
    }

    // 8. antimalware_interference
    {
        auto r = make_report("antimalware_interference");
        stuttometer::EvidenceItem ev;
        ev.pid = 2222;
        r.diagnoses[0].evidence.push_back(ev);
        auto res = stuttometer::compute_attribution(r, fake_dwm_pid);
        STUTTO_ASSERT(res.tag == stuttometer::AttributionTag::EXTERNAL_CONTENTION);
        STUTTO_ASSERT(res.pid == 2222);
        STUTTO_ASSERT(res.process == "MsMpEng.exe");
    }

    // 9. d3d12_shader_pso_compilation_stall
    {
        auto r = make_report("d3d12_shader_pso_compilation_stall");
        auto res = stuttometer::compute_attribution(r, fake_dwm_pid);
        STUTTO_ASSERT(res.tag == stuttometer::AttributionTag::GAME_ENGINE);
        STUTTO_ASSERT(res.pid == 1234);
        STUTTO_ASSERT(res.process == "Game.exe");
    }

    // 10. vram_exhaustion_paging_stall (target vs external)
    {
        auto r = make_report("vram_exhaustion_paging_stall");
        stuttometer::EvidenceItem ev;
        ev.pid = 1234;
        r.diagnoses[0].evidence.push_back(ev);
        auto res = stuttometer::compute_attribution(r, fake_dwm_pid);
        STUTTO_ASSERT(res.tag == stuttometer::AttributionTag::GAME_ENGINE);
        STUTTO_ASSERT(res.pid == 1234);
    }
    {
        auto r = make_report("vram_exhaustion_paging_stall");
        stuttometer::EvidenceItem ev;
        ev.pid = 7777;
        r.diagnoses[0].evidence.push_back(ev);
        auto res = stuttometer::compute_attribution(r, fake_dwm_pid);
        STUTTO_ASSERT(res.tag == stuttometer::AttributionTag::EXTERNAL_CONTENTION);
        STUTTO_ASSERT(res.pid == 7777);
    }

    // 11. virtual_memory_allocation_stall (target vs external vs unresolved)
    {
        auto r = make_report("virtual_memory_allocation_stall");
        stuttometer::EvidenceItem ev;
        ev.pid = 1234;
        r.diagnoses[0].evidence.push_back(ev);
        auto res = stuttometer::compute_attribution(r, fake_dwm_pid);
        STUTTO_ASSERT(res.tag == stuttometer::AttributionTag::GAME_ENGINE);
        STUTTO_ASSERT(res.pid == 1234);
    }
    {
        auto r = make_report("virtual_memory_allocation_stall");
        stuttometer::EvidenceItem ev;
        ev.pid = 5555;
        r.diagnoses[0].evidence.push_back(ev);
        auto res = stuttometer::compute_attribution(r, fake_dwm_pid);
        STUTTO_ASSERT(res.tag == stuttometer::AttributionTag::EXTERNAL_CONTENTION);
        STUTTO_ASSERT(res.pid == 5555);
    }
    {
        auto r = make_report("virtual_memory_allocation_stall");
        stuttometer::EvidenceItem ev;
        ev.pid = 0; // unresolved PID
        r.diagnoses[0].evidence.push_back(ev);
        auto res = stuttometer::compute_attribution(r, fake_dwm_pid);
        STUTTO_ASSERT(res.tag == stuttometer::AttributionTag::EXTERNAL_CONTENTION);
        STUTTO_ASSERT(res.pid == 0);
        STUTTO_ASSERT(res.process == "System (unresolved PID)");
    }

    // 12. low_memory_working_set_trim_stall
    {
        auto r = make_report("low_memory_working_set_trim_stall");
        auto res = stuttometer::compute_attribution(r, fake_dwm_pid);
        STUTTO_ASSERT(res.tag == stuttometer::AttributionTag::EXTERNAL_CONTENTION);
        STUTTO_ASSERT(res.pid == 4);
        STUTTO_ASSERT(res.process == "NT Kernel (System Memory Manager)");
    }

    // 13. physical_memory_allocation_latency
    {
        auto r = make_report("physical_memory_allocation_latency");
        auto res = stuttometer::compute_attribution(r, fake_dwm_pid);
        STUTTO_ASSERT(res.tag == stuttometer::AttributionTag::EXTERNAL_CONTENTION);
        STUTTO_ASSERT(res.pid == 4);
        STUTTO_ASSERT(res.process == "NT Kernel (System Memory Manager)");
    }

    // 14. frame_pacing_judder
    {
        auto r = make_report("frame_pacing_judder");
        auto res = stuttometer::compute_attribution(r, fake_dwm_pid);
        STUTTO_ASSERT(res.tag == stuttometer::AttributionTag::GAME_ENGINE);
        STUTTO_ASSERT(res.pid == 1234);
        STUTTO_ASSERT(res.process == "Game.exe");
    }

    // 15. unprofiled_hardware_or_smi_stall
    {
        auto r = make_report("unprofiled_hardware_or_smi_stall");
        auto res = stuttometer::compute_attribution(r, fake_dwm_pid);
        STUTTO_ASSERT(res.tag == stuttometer::AttributionTag::EXTERNAL_CONTENTION);
        STUTTO_ASSERT(res.pid == 0);
        STUTTO_ASSERT(res.process == "Hardware / BIOS SMI Execution");
    }

    // 16. Unknown hypothesis
    {
        auto r = make_report("some_future_unhandled_hypothesis");
        auto res = stuttometer::compute_attribution(r, fake_dwm_pid);
        STUTTO_ASSERT(res.tag == stuttometer::AttributionTag::UNKNOWN);
        STUTTO_ASSERT(res.pid == 0);
        STUTTO_ASSERT(res.process == "Unknown");
    }

    std::cout << "[TEST] All 16 hypotheses verified successfully.\n";
}

static void test_attribution_redaction() {
    stuttometer::DiagnosticReport report;
    report.target_process = "SecretGame.exe";
    report.trigger.target_pid = 1234;
    report.redacted = true;

    stuttometer::Diagnosis diag;
    diag.hypothesis = "gpu_pipeline_stall";
    diag.confidence = 0.90;
    report.diagnoses.push_back(diag);

    auto res = stuttometer::compute_attribution(report, 8888);
    STUTTO_ASSERT(res.tag == stuttometer::AttributionTag::GAME_ENGINE);
    // In-memory attribution preserves real PID and process name; redaction is serialization-only.
    STUTTO_ASSERT(res.pid == 1234);
    STUTTO_ASSERT(res.process == "SecretGame.exe");
    STUTTO_ASSERT(!res.redacted);

    std::cout << "[TEST] Attribution redaction PASSED.\n";
}

static void test_hypothesis_attribution_mapping() {
    // NOTE: This test enumerates every hypothesis produced by correlator.cpp. If a new hypothesis is added to the correlator, update this test accordingly.
    using stuttometer::AttributionTag;
    using stuttometer::attribution_tag_for_hypothesis;

    // External contention (8 hypotheses)
    STUTTO_ASSERT(attribution_tag_for_hypothesis("dpc_isr_spike") == AttributionTag::EXTERNAL_CONTENTION);
    STUTTO_ASSERT(attribution_tag_for_hypothesis("disk_io_stall") == AttributionTag::EXTERNAL_CONTENTION);
    STUTTO_ASSERT(attribution_tag_for_hypothesis("context_switch_interference") == AttributionTag::EXTERNAL_CONTENTION);
    STUTTO_ASSERT(attribution_tag_for_hypothesis("thermal_throttle") == AttributionTag::EXTERNAL_CONTENTION);
    STUTTO_ASSERT(attribution_tag_for_hypothesis("antimalware_interference") == AttributionTag::EXTERNAL_CONTENTION);
    STUTTO_ASSERT(attribution_tag_for_hypothesis("low_memory_working_set_trim_stall") == AttributionTag::EXTERNAL_CONTENTION);
    STUTTO_ASSERT(attribution_tag_for_hypothesis("physical_memory_allocation_latency") == AttributionTag::EXTERNAL_CONTENTION);
    STUTTO_ASSERT(attribution_tag_for_hypothesis("unprofiled_hardware_or_smi_stall") == AttributionTag::EXTERNAL_CONTENTION);

    // Game engine (6 hypotheses including the three defaults)
    STUTTO_ASSERT(attribution_tag_for_hypothesis("gpu_pipeline_stall") == AttributionTag::GAME_ENGINE);
    STUTTO_ASSERT(attribution_tag_for_hypothesis("d3d12_shader_pso_compilation_stall") == AttributionTag::GAME_ENGINE);
    STUTTO_ASSERT(attribution_tag_for_hypothesis("frame_pacing_judder") == AttributionTag::GAME_ENGINE);
    STUTTO_ASSERT(attribution_tag_for_hypothesis("page_fault_stall") == AttributionTag::GAME_ENGINE);
    STUTTO_ASSERT(attribution_tag_for_hypothesis("vram_exhaustion_paging_stall") == AttributionTag::GAME_ENGINE);
    STUTTO_ASSERT(attribution_tag_for_hypothesis("virtual_memory_allocation_stall") == AttributionTag::GAME_ENGINE);

    // DWM composition (1 hypothesis)
    STUTTO_ASSERT(attribution_tag_for_hypothesis("dwm_compositor_stall") == AttributionTag::DWM_COMPOSITION);

    // Unknown / fallback (1 hypothesis + edge cases)
    STUTTO_ASSERT(attribution_tag_for_hypothesis("insufficient_evidence") == AttributionTag::UNKNOWN);
    STUTTO_ASSERT(attribution_tag_for_hypothesis("") == AttributionTag::UNKNOWN);
    STUTTO_ASSERT(attribution_tag_for_hypothesis("nonexistent_hypothesis") == AttributionTag::UNKNOWN);

    std::cout << "[TEST] Hypothesis attribution mapping PASSED.\n";
}

static void test_compute_attribution_pid_override() {
    using stuttometer::AttributionTag;

    auto test_override = [](const std::string& hyp) {
        // Case A: ev_pid != target_pid -> overrides to EXTERNAL_CONTENTION
        {
            stuttometer::DiagnosticReport r;
            r.target_process = "Game.exe";
            r.trigger.target_pid = 1234;
            stuttometer::Diagnosis diag;
            diag.hypothesis = hyp;
            diag.confidence = 0.85;
            stuttometer::EvidenceItem ev;
            ev.pid = 9999; // External process
            diag.evidence.push_back(ev);
            r.diagnoses.push_back(diag);

            auto res = stuttometer::compute_attribution(r, 8888);
            STUTTO_ASSERT(res.tag == AttributionTag::EXTERNAL_CONTENTION);
            STUTTO_ASSERT(res.pid == 9999);
        }
        // Case B: ev_pid == target_pid -> stays GAME_ENGINE
        {
            stuttometer::DiagnosticReport r;
            r.target_process = "Game.exe";
            r.trigger.target_pid = 1234;
            stuttometer::Diagnosis diag;
            diag.hypothesis = hyp;
            diag.confidence = 0.85;
            stuttometer::EvidenceItem ev;
            ev.pid = 1234; // Same as target
            diag.evidence.push_back(ev);
            r.diagnoses.push_back(diag);

            auto res = stuttometer::compute_attribution(r, 8888);
            STUTTO_ASSERT(res.tag == AttributionTag::GAME_ENGINE);
            STUTTO_ASSERT(res.pid == 1234);
            STUTTO_ASSERT(res.process == "Game.exe");
        }
        // Case C: ev_pid == 0 -> overrides to EXTERNAL_CONTENTION ("System (unresolved PID)")
        {
            stuttometer::DiagnosticReport r;
            r.target_process = "Game.exe";
            r.trigger.target_pid = 1234;
            stuttometer::Diagnosis diag;
            diag.hypothesis = hyp;
            diag.confidence = 0.85;
            r.diagnoses.push_back(diag);

            auto res = stuttometer::compute_attribution(r, 8888);
            STUTTO_ASSERT(res.tag == AttributionTag::EXTERNAL_CONTENTION);
            STUTTO_ASSERT(res.pid == 0);
            STUTTO_ASSERT(res.process == "System (unresolved PID)");
        }
        // Case D (Monitor-All): target_pid == 0, ev_pid == 0 -> EXTERNAL_CONTENTION ("System (unresolved PID)")
        {
            stuttometer::DiagnosticReport r;
            r.target_process = "";
            r.trigger.target_pid = 0;
            stuttometer::Diagnosis diag;
            diag.hypothesis = hyp;
            diag.confidence = 0.85;
            r.diagnoses.push_back(diag);

            auto res = stuttometer::compute_attribution(r, 8888);
            STUTTO_ASSERT(res.tag == AttributionTag::EXTERNAL_CONTENTION);
            STUTTO_ASSERT(res.pid == 0);
            STUTTO_ASSERT(res.process == "System (unresolved PID)");
        }
    };

    test_override("page_fault_stall");
    test_override("vram_exhaustion_paging_stall");
    test_override("virtual_memory_allocation_stall");

    std::cout << "[TEST] compute_attribution PID override PASSED.\n";
}

static void test_classify_severity() {
    using stuttometer::MetricSeverity;
    using stuttometer::TriggerInfo;
    using stuttometer::TriggerSource;
    using stuttometer::TriggerReason;

    // 1. Audio underrun -> unconditionally DANGER
    {
        TriggerInfo trig{};
        trig.source = TriggerSource::AUDIO_GLITCH;
        trig.glitch_count = 1;
        STUTTO_ASSERT(stuttometer::classify_severity(trig) == MetricSeverity::DANGER);

        trig.glitch_count = 5;
        STUTTO_ASSERT(stuttometer::classify_severity(trig) == MetricSeverity::DANGER);
    }

    // 2. High refresh: 240Hz, 4.16ms baseline, 25ms stall -> spike_ratio = 6.0 >= 3.0 -> DANGER
    // Evaluated against explicit 240Hz display reference interval (1000 / 240 = 4.1667ms).
    {
        TriggerInfo trig{};
        trig.source = TriggerSource::DXGI_PRESENT_STUTTER;
        trig.duration_ms = 25.0;
        trig.baseline_avg_ms = 4.16;
        trig.baseline_fps = 240.0;
        trig.spike_ratio = 6.0;
        const double ref_240hz = 1000.0 / 240.0;
        STUTTO_ASSERT(stuttometer::classify_severity(trig, ref_240hz) == MetricSeverity::DANGER);
    }

    // 3. Standard refresh: 60Hz, 16.66ms baseline, 35ms stall -> spike_ratio = 2.1 -> WARNING
    {
        TriggerInfo trig{};
        trig.source = TriggerSource::DXGI_PRESENT_STUTTER;
        trig.duration_ms = 35.0;
        trig.baseline_avg_ms = 16.66;
        trig.baseline_fps = 60.0;
        trig.spike_ratio = 2.1;
        STUTTO_ASSERT(stuttometer::classify_severity(trig) == MetricSeverity::WARNING);
    }

    // 4. Low refresh: 30Hz, 33.33ms baseline, 25ms frame -> spike_ratio = 0.75 -> NORMAL
    {
        TriggerInfo trig{};
        trig.source = TriggerSource::DXGI_PRESENT_STUTTER;
        trig.duration_ms = 25.0;
        trig.baseline_avg_ms = 33.33;
        trig.baseline_fps = 30.0;
        trig.spike_ratio = 0.75;
        STUTTO_ASSERT(stuttometer::classify_severity(trig) == MetricSeverity::NORMAL);
    }

    // 5. DWM glitch:
    // 0 vblanks -> duration 16.67, baseline 16.67, spike_ratio 1.0 -> NORMAL
    {
        TriggerInfo trig{};
        trig.source = TriggerSource::DWM_GLITCH;
        trig.duration_ms = 16.67;
        trig.baseline_avg_ms = 16.67;
        trig.baseline_fps = 60.0;
        trig.spike_ratio = 1.0;
        STUTTO_ASSERT(stuttometer::classify_severity(trig) == MetricSeverity::NORMAL);
    }
    // 1 vblank -> duration 16.67, baseline 16.67, spike_ratio 1.0 -> NORMAL
    {
        TriggerInfo trig{};
        trig.source = TriggerSource::DWM_GLITCH;
        trig.duration_ms = 16.67;
        trig.baseline_avg_ms = 16.67;
        trig.baseline_fps = 60.0;
        trig.spike_ratio = 1.0;
        STUTTO_ASSERT(stuttometer::classify_severity(trig) == MetricSeverity::NORMAL);
    }
    // 2 vblanks -> duration 33.34, baseline 16.67, spike_ratio 2.0 -> WARNING
    {
        TriggerInfo trig{};
        trig.source = TriggerSource::DWM_GLITCH;
        trig.duration_ms = 33.34;
        trig.baseline_avg_ms = 16.67;
        trig.baseline_fps = 60.0;
        trig.spike_ratio = 2.0;
        STUTTO_ASSERT(stuttometer::classify_severity(trig) == MetricSeverity::WARNING);
    }
    // 3 vblanks -> duration 50.01, baseline 16.67, spike_ratio 3.0 -> DANGER
    {
        TriggerInfo trig{};
        trig.source = TriggerSource::DWM_GLITCH;
        trig.duration_ms = 50.01;
        trig.baseline_avg_ms = 16.67;
        trig.baseline_fps = 60.0;
        trig.spike_ratio = 3.0;
        STUTTO_ASSERT(stuttometer::classify_severity(trig) == MetricSeverity::DANGER);
    }

    // 6. Judder perceptual magnitude classification:
    // Physical timing: 60Hz display (vblank_ref = 16.6667ms, baseline = 16.6667ms).
    // swing_pp_ms = (min(swing_q100, 1000) / 100.0) * baseline_avg_ms
    // 1.0x vblank = 16.6667ms; 2.0x vblank = 33.3333ms.
    const double ref_60hz = 1000.0 / 60.0;

    // 6a. Core defect regression: massive span & high alts with sub-vblank swing MUST be NORMAL
    // swing_q100 = 40 -> swing_pp = 0.40 * 16.6667 = 6.67ms < 1.0x vblank -> NORMAL
    {
        TriggerInfo trig{};
        trig.source = TriggerSource::FRAME_PACING_JUDDER;
        trig.reason = TriggerReason::CADENCE_JUDDER;
        trig.baseline_avg_ms = 16.6667;
        trig.duration_ms = 5000.0;
        trig.judder_alternations = 60;
        trig.judder_max_swing_q100 = 40;
        STUTTO_ASSERT(stuttometer::classify_severity(trig, ref_60hz) == MetricSeverity::NORMAL);
    }

    // 6b. Definitional floor: alternations < 1 yields NORMAL even with high swing
    {
        TriggerInfo trig{};
        trig.source = TriggerSource::FRAME_PACING_JUDDER;
        trig.reason = TriggerReason::CADENCE_JUDDER;
        trig.baseline_avg_ms = 16.6667;
        trig.duration_ms = 100.0;
        trig.judder_alternations = 0;
        trig.judder_max_swing_q100 = 200;
        STUTTO_ASSERT(stuttometer::classify_severity(trig, ref_60hz) == MetricSeverity::NORMAL);
    }

    // 6c. Amplitude unassessable: baseline <= 0 yields NORMAL
    {
        TriggerInfo trig{};
        trig.source = TriggerSource::FRAME_PACING_JUDDER;
        trig.reason = TriggerReason::CADENCE_JUDDER;
        trig.baseline_avg_ms = 0.0;
        trig.duration_ms = 500.0;
        trig.judder_alternations = 30;
        trig.judder_max_swing_q100 = 100;
        STUTTO_ASSERT(stuttometer::classify_severity(trig, ref_60hz) == MetricSeverity::NORMAL);
    }

    // 6d. Band boundary 1: just below 1.0x vblank -> NORMAL
    // swing_q100 = 95 -> swing_pp = 0.95 * 16.6667 = 15.83ms < 16.67ms -> NORMAL
    {
        TriggerInfo trig{};
        trig.source = TriggerSource::FRAME_PACING_JUDDER;
        trig.reason = TriggerReason::CADENCE_JUDDER;
        trig.baseline_avg_ms = 16.6667;
        trig.duration_ms = 200.0;
        trig.judder_alternations = 10;
        trig.judder_max_swing_q100 = 95;
        STUTTO_ASSERT(stuttometer::classify_severity(trig, ref_60hz) == MetricSeverity::NORMAL);
    }

    // 6e. Band boundary 2: at/above 1.0x vblank -> WARNING (mild cadence disruption)
    // swing_q100 = 105 -> swing_pp = 1.05 * 16.6667 = 17.50ms >= 16.67ms -> WARNING
    {
        TriggerInfo trig{};
        trig.source = TriggerSource::FRAME_PACING_JUDDER;
        trig.reason = TriggerReason::CADENCE_JUDDER;
        trig.baseline_avg_ms = 16.6667;
        trig.duration_ms = 100.0;
        trig.judder_alternations = 5;
        trig.judder_max_swing_q100 = 105;
        STUTTO_ASSERT(stuttometer::classify_severity(trig, ref_60hz) == MetricSeverity::WARNING);
    }

    // 6f. Band boundary 3: just below 2.0x vblank -> WARNING even with high persistence
    // swing_q100 = 195 -> swing_pp = 1.95 * 16.6667 = 32.50ms < 33.33ms -> WARNING (capped at WARNING)
    {
        TriggerInfo trig{};
        trig.source = TriggerSource::FRAME_PACING_JUDDER;
        trig.reason = TriggerReason::CADENCE_JUDDER;
        trig.baseline_avg_ms = 16.6667;
        trig.duration_ms = 1000.0;
        trig.judder_alternations = 40;
        trig.judder_max_swing_q100 = 195;
        STUTTO_ASSERT(stuttometer::classify_severity(trig, ref_60hz) == MetricSeverity::WARNING);
    }

    // 6g. Band boundary 4: at/above 2.0x vblank without persistence (alt < 30 && dur < 500ms) -> stays WARNING
    // swing_q100 = 210 -> swing_pp = 2.10 * 16.6667 = 35.00ms >= 33.33ms, alt=10, dur=200ms -> WARNING
    {
        TriggerInfo trig{};
        trig.source = TriggerSource::FRAME_PACING_JUDDER;
        trig.reason = TriggerReason::CADENCE_JUDDER;
        trig.baseline_avg_ms = 16.6667;
        trig.duration_ms = 200.0;
        trig.judder_alternations = 10;
        trig.judder_max_swing_q100 = 210;
        STUTTO_ASSERT(stuttometer::classify_severity(trig, ref_60hz) == MetricSeverity::WARNING);
    }

    // 6h. Boundary just below DANGER persistence: alt = 29 (< 30) and dur = 499.9ms (< 500ms) -> WARNING
    {
        TriggerInfo trig{};
        trig.source = TriggerSource::FRAME_PACING_JUDDER;
        trig.reason = TriggerReason::CADENCE_JUDDER;
        trig.baseline_avg_ms = 16.6667;
        trig.duration_ms = 499.9;
        trig.judder_alternations = 29;
        trig.judder_max_swing_q100 = 210;
        STUTTO_ASSERT(stuttometer::classify_severity(trig, ref_60hz) == MetricSeverity::WARNING);
    }

    // 6i. Severe sustained judder: swing >= 2.0x vblank with high alternations (alt >= 30) -> DANGER
    {
        TriggerInfo trig{};
        trig.source = TriggerSource::FRAME_PACING_JUDDER;
        trig.reason = TriggerReason::CADENCE_JUDDER;
        trig.baseline_avg_ms = 16.6667;
        trig.duration_ms = 200.0;
        trig.judder_alternations = 30;
        trig.judder_max_swing_q100 = 210;
        STUTTO_ASSERT(stuttometer::classify_severity(trig, ref_60hz) == MetricSeverity::DANGER);
    }

    // 6j. Severe sustained judder: swing >= 2.0x vblank with high duration (dur >= 500ms) -> DANGER
    {
        TriggerInfo trig{};
        trig.source = TriggerSource::FRAME_PACING_JUDDER;
        trig.reason = TriggerReason::CADENCE_JUDDER;
        trig.baseline_avg_ms = 16.6667;
        trig.duration_ms = 500.0;
        trig.judder_alternations = 10;
        trig.judder_max_swing_q100 = 210;
        STUTTO_ASSERT(stuttometer::classify_severity(trig, ref_60hz) == MetricSeverity::DANGER);
    }

    // 6k. Severe sustained judder: both high alternations and high duration -> DANGER
    {
        TriggerInfo trig{};
        trig.source = TriggerSource::FRAME_PACING_JUDDER;
        trig.reason = TriggerReason::CADENCE_JUDDER;
        trig.baseline_avg_ms = 16.6667;
        trig.duration_ms = 1000.0;
        trig.judder_alternations = 40;
        trig.judder_max_swing_q100 = 210;
        STUTTO_ASSERT(stuttometer::classify_severity(trig, ref_60hz) == MetricSeverity::DANGER);
    }

    // 6l. All dimensions zero -> NORMAL
    {
        TriggerInfo trig{};
        trig.source = TriggerSource::FRAME_PACING_JUDDER;
        trig.reason = TriggerReason::CADENCE_JUDDER;
        trig.duration_ms = 0.0;
        trig.judder_alternations = 0;
        trig.judder_max_swing_q100 = 0;
        STUTTO_ASSERT(stuttometer::classify_severity(trig, ref_60hz) == MetricSeverity::NORMAL);
    }

    // 7. Fallback without baseline (baseline_avg_ms == 0.0 or spike_ratio == 0.0)
    // 60 Hz baseline (default ref_ms = 16.67, thresholds ~50.01 and ~25.005)
    {
        TriggerInfo trig{};
        trig.source = TriggerSource::DXGI_PRESENT_STUTTER;
        trig.baseline_avg_ms = 0.0;
        trig.spike_ratio = 0.0;

        trig.duration_ms = 52.0;
        STUTTO_ASSERT(stuttometer::classify_severity(trig) == MetricSeverity::DANGER);

        trig.duration_ms = 48.0;
        STUTTO_ASSERT(stuttometer::classify_severity(trig) == MetricSeverity::WARNING);

        trig.duration_ms = 26.0;
        STUTTO_ASSERT(stuttometer::classify_severity(trig) == MetricSeverity::WARNING);

        trig.duration_ms = 24.0;
        STUTTO_ASSERT(stuttometer::classify_severity(trig) == MetricSeverity::NORMAL);

        trig.duration_ms = 0.0;
        STUTTO_ASSERT(stuttometer::classify_severity(trig) == MetricSeverity::NORMAL);
    }
    // Multi-refresh tests:
    // 240 Hz (ref_ms = 1000.0 / 240.0 = 4.1667, thresholds = 12.5 and 6.25)
    {
        TriggerInfo trig{};
        trig.source = TriggerSource::DXGI_PRESENT_STUTTER;
        trig.baseline_avg_ms = 0.0;
        trig.spike_ratio = 0.0;
        const double ref_240hz = 1000.0 / 240.0;

        trig.duration_ms = 13.5;
        STUTTO_ASSERT(stuttometer::classify_severity(trig, ref_240hz) == MetricSeverity::DANGER);

        trig.duration_ms = 11.5;
        STUTTO_ASSERT(stuttometer::classify_severity(trig, ref_240hz) == MetricSeverity::WARNING);

        trig.duration_ms = 7.0;
        STUTTO_ASSERT(stuttometer::classify_severity(trig, ref_240hz) == MetricSeverity::WARNING);

        trig.duration_ms = 5.5;
        STUTTO_ASSERT(stuttometer::classify_severity(trig, ref_240hz) == MetricSeverity::NORMAL);
    }
    // 30 Hz (ref_ms = 1000.0 / 30.0 = 33.333, thresholds = 100.0 and 50.0)
    {
        TriggerInfo trig{};
        trig.source = TriggerSource::DXGI_PRESENT_STUTTER;
        trig.baseline_avg_ms = 0.0;
        trig.spike_ratio = 0.0;
        const double ref_30hz = 1000.0 / 30.0;

        trig.duration_ms = 105.0;
        STUTTO_ASSERT(stuttometer::classify_severity(trig, ref_30hz) == MetricSeverity::DANGER);

        trig.duration_ms = 95.0;
        STUTTO_ASSERT(stuttometer::classify_severity(trig, ref_30hz) == MetricSeverity::WARNING);

        trig.duration_ms = 55.0;
        STUTTO_ASSERT(stuttometer::classify_severity(trig, ref_30hz) == MetricSeverity::WARNING);

        trig.duration_ms = 45.0;
        STUTTO_ASSERT(stuttometer::classify_severity(trig, ref_30hz) == MetricSeverity::NORMAL);
    }
    // Fallback without baseline for Judder: amplitude unassessable -> NORMAL
    {
        TriggerInfo trig{};
        trig.source = TriggerSource::FRAME_PACING_JUDDER;
        trig.duration_ms = 150.0;
        trig.baseline_avg_ms = 0.0;
        trig.spike_ratio = 0.0;
        STUTTO_ASSERT(stuttometer::classify_severity(trig) == MetricSeverity::NORMAL);
    }

    std::cout << "[TEST] classify_severity PASSED.\n";
}

static void test_vram_attribution_flag_filtering() {
    std::cout << "[TEST] Validating VRAM attribution flag filtering and fallback unblocking...\n";

    const uint64_t qpc_freq = stuttometer::get_qpc_frequency();
    const uint64_t base_qpc = stuttometer::get_current_qpc();

    stuttometer::DriverSymbolResolver driver_resolver;
    stuttometer::CorrelationEngine correlator(driver_resolver);

    const uint32_t target_pid = 1234;
    const uint32_t external_pid = 7777; // e.g. obs64.exe
    const uint32_t fake_dwm_pid = 8888;

    // Part A: Synthesize ETW record with VRAM_USAGE_OVER_BUDGET (17.8 MB) from external PID
    {
        stuttometer::TriggerInfo trigger{};
        trigger.source = stuttometer::TriggerSource::DXGI_PRESENT_STUTTER;
        trigger.reason = stuttometer::TriggerReason::RELATIVE_SPIKE;
        trigger.trigger_timestamp_qpc = base_qpc + stuttometer::ms_to_qpc_delta(250.0, qpc_freq);
        trigger.duration_ms = 45.0;
        trigger.target_pid = target_pid;
        trigger.target_tid = 5678;

        std::vector<stuttometer::EtwEventRecord> snapshot;
        stuttometer::EtwEventRecord vram{};
        vram.category = static_cast<uint16_t>(stuttometer::EventCategory::DXGKRNL_VRAM_PAGING);
        vram.qpc_timestamp = trigger.trigger_timestamp_qpc - stuttometer::ms_to_qpc_delta(10.0, qpc_freq);
        vram.pid = external_pid;
        vram.auxiliary_data = static_cast<uint64_t>(17.8 * 1024.0 * 1024.0);
        vram.flags = stuttometer::EventFlags::VRAM_USAGE_OVER_BUDGET; // NOT VRAM_DEMOTED_COMMITMENT
        snapshot.push_back(vram);

        stuttometer::ProviderContext p_ctx{};
        p_ctx.user_vram_paging_active = true;

        auto report = correlator.correlate(snapshot, trigger, qpc_freq, p_ctx);
        report.target_process = "Game.exe";

        // Event counted in summary
        STUTTO_ASSERT(report.event_counts.dxgkrnl_vram_paging == 1);

        // vram_candidates must be empty -> no vram_exhaustion_paging_stall diagnosis
        for (const auto& diag : report.diagnoses) {
            STUTTO_ASSERT(diag.hypothesis != "vram_exhaustion_paging_stall");
        }

        // Fallback diagnosis gpu_pipeline_stall must be unblocked and present
        STUTTO_ASSERT(!report.diagnoses.empty());
        STUTTO_ASSERT(report.diagnoses[0].hypothesis == "gpu_pipeline_stall");

        // Attribution must not blame external_pid
        auto attr = stuttometer::compute_attribution(report, fake_dwm_pid);
        STUTTO_ASSERT(attr.tag == stuttometer::AttributionTag::GAME_ENGINE);
        STUTTO_ASSERT(attr.pid == target_pid);
        STUTTO_ASSERT(attr.process == "Game.exe");
    }

    // Part B: Synthesize ETW record with VRAM_DEMOTED_COMMITMENT (17.8 MB) from target PID
    {
        stuttometer::TriggerInfo trigger{};
        trigger.source = stuttometer::TriggerSource::DXGI_PRESENT_STUTTER;
        trigger.reason = stuttometer::TriggerReason::RELATIVE_SPIKE;
        trigger.trigger_timestamp_qpc = base_qpc + stuttometer::ms_to_qpc_delta(250.0, qpc_freq);
        trigger.duration_ms = 45.0;
        trigger.target_pid = target_pid;
        trigger.target_tid = 5678;

        std::vector<stuttometer::EtwEventRecord> snapshot;
        stuttometer::EtwEventRecord vram{};
        vram.category = static_cast<uint16_t>(stuttometer::EventCategory::DXGKRNL_VRAM_PAGING);
        vram.qpc_timestamp = trigger.trigger_timestamp_qpc - stuttometer::ms_to_qpc_delta(5.0, qpc_freq);
        vram.pid = target_pid;
        vram.auxiliary_data = static_cast<uint64_t>(17.8 * 1024.0 * 1024.0);
        vram.flags = stuttometer::EventFlags::VRAM_DEMOTED_COMMITMENT;
        snapshot.push_back(vram);

        stuttometer::ProviderContext p_ctx{};
        p_ctx.user_vram_paging_active = true;

        auto report = correlator.correlate(snapshot, trigger, qpc_freq, p_ctx);
        report.target_process = "Game.exe";

        STUTTO_ASSERT(!report.diagnoses.empty());
        STUTTO_ASSERT(report.diagnoses[0].hypothesis == "vram_exhaustion_paging_stall");
        STUTTO_ASSERT(report.diagnoses[0].confidence >= 0.60);

        auto attr = stuttometer::compute_attribution(report, fake_dwm_pid);
        STUTTO_ASSERT(attr.tag == stuttometer::AttributionTag::GAME_ENGINE);
        STUTTO_ASSERT(attr.pid == target_pid);
    }

    // Part C: Verify external PID with distant/sub-threshold demotion does not attain attribution
    {
        stuttometer::TriggerInfo trigger{};
        trigger.source = stuttometer::TriggerSource::DXGI_PRESENT_STUTTER;
        trigger.reason = stuttometer::TriggerReason::RELATIVE_SPIKE;
        trigger.trigger_timestamp_qpc = base_qpc + stuttometer::ms_to_qpc_delta(250.0, qpc_freq);
        trigger.duration_ms = 45.0;
        trigger.target_pid = target_pid;
        trigger.target_tid = 5678;

        std::vector<stuttometer::EtwEventRecord> snapshot;
        stuttometer::EtwEventRecord vram{};
        vram.category = static_cast<uint16_t>(stuttometer::EventCategory::DXGKRNL_VRAM_PAGING);
        vram.qpc_timestamp = trigger.trigger_timestamp_qpc - stuttometer::ms_to_qpc_delta(90.0, qpc_freq);
        vram.pid = external_pid;
        vram.auxiliary_data = static_cast<uint64_t>(17.8 * 1024.0 * 1024.0);
        vram.flags = stuttometer::EventFlags::VRAM_DEMOTED_COMMITMENT;
        snapshot.push_back(vram);

        stuttometer::ProviderContext p_ctx{};
        p_ctx.user_vram_paging_active = true;

        auto report = correlator.correlate(snapshot, trigger, qpc_freq, p_ctx);
        report.target_process = "Game.exe";

        // Confidence without target PID and with low temporal proximity is < 0.30
        auto attr = stuttometer::compute_attribution(report, fake_dwm_pid);
        STUTTO_ASSERT(attr.tag != stuttometer::AttributionTag::EXTERNAL_CONTENTION || attr.pid != external_pid);
    }

    std::cout << "  -> test_vram_attribution_flag_filtering PASSED.\n";
}

static void test_cswitch_initiation_attribution_names_preemptor() {
    std::cout << "[TEST] Verifying CSwitch initiation-only attribution names preemptor, not victim...\n";
    stuttometer::DriverSymbolResolver resolver;
    stuttometer::CorrelatorThresholds thresh{};
    stuttometer::CorrelationEngine correlator(resolver, thresh);

    const uint64_t qpc_freq = 10000000ULL;
    const uint64_t base_qpc = 1000000000ULL;
    const uint32_t victim_pid = 4242;
    const uint32_t victim_tid = 4243;
    const uint32_t preemptor_pid = 8888;
    const uint32_t preemptor_tid = 8889;

    // Case A: Initiation-only switch-out with known incoming preemptor PID
    {
        stuttometer::TriggerInfo trigger{};
        trigger.source = stuttometer::TriggerSource::MANUAL;
        trigger.reason = stuttometer::TriggerReason::NONE;
        trigger.trigger_timestamp_qpc = base_qpc + stuttometer::ms_to_qpc_delta(250.0, qpc_freq);
        trigger.duration_ms = 40.0;
        trigger.target_pid = victim_pid;
        trigger.target_tid = victim_tid;

        std::vector<stuttometer::EtwEventRecord> snapshot;
        stuttometer::EtwEventRecord cs{};
        cs.category = static_cast<uint16_t>(stuttometer::EventCategory::CSWITCH);
        cs.qpc_timestamp = trigger.trigger_timestamp_qpc - stuttometer::ms_to_qpc_delta(5.0, qpc_freq);
        cs.pid = preemptor_pid;
        cs.tid = preemptor_tid;
        cs.payload.cswitch.prev_pid = victim_pid;
        cs.payload.cswitch.prev_tid = victim_tid;
        cs.flags = 0; // involuntary switch-out
        snapshot.push_back(cs);

        stuttometer::ProviderContext p_ctx{};
        auto report = correlator.correlate(snapshot, trigger, qpc_freq, p_ctx);
        report.target_process = "GameVictim.exe";

        STUTTO_ASSERT(!report.diagnoses.empty());
        STUTTO_ASSERT(report.diagnoses[0].hypothesis == "context_switch_interference");
        STUTTO_ASSERT(!report.diagnoses[0].evidence.empty());
        STUTTO_ASSERT(report.diagnoses[0].evidence[0].is_initiation == true);

        auto attr = stuttometer::compute_attribution(report, 0);
        STUTTO_ASSERT(attr.tag == stuttometer::AttributionTag::EXTERNAL_CONTENTION);
        STUTTO_ASSERT(attr.pid == preemptor_pid);
        STUTTO_ASSERT(attr.pid != victim_pid);
    }

    // Case B: Initiation-only switch-out with unresolved incoming PID (0) -> must fall back to Unknown, not victim
    {
        stuttometer::DiagnosticReport rep{};
        rep.target_process = "GameVictim.exe";
        rep.trigger.target_pid = victim_pid;
        stuttometer::Diagnosis diag{};
        diag.hypothesis = "context_switch_interference";
        diag.confidence = 0.55;
        stuttometer::EvidenceItem ev{};
        ev.event_type = "CSWITCH";
        ev.pid = 0;
        ev.secondary_pid = victim_pid;
        ev.is_initiation = true;
        diag.evidence.push_back(ev);
        rep.diagnoses.push_back(diag);

        auto attr = stuttometer::compute_attribution(rep, 0);
        STUTTO_ASSERT(attr.pid == 0);
        STUTTO_ASSERT(attr.process.find("Unknown") != std::string::npos);
    }

    std::cout << "  -> test_cswitch_initiation_attribution_names_preemptor PASSED.\n";
}

static void test_cswitch_resumption_unresolved_preemptor_does_not_blame_victim() {
    std::cout << "[TEST] Verifying CSwitch resumption with secondary_pid == 0 does not blame victim (C2-7)...\n";
    stuttometer::DiagnosticReport rep{};
    rep.target_process = "GameVictim.exe";
    rep.trigger.target_pid = 4242;

    stuttometer::Diagnosis diag{};
    diag.hypothesis = "context_switch_interference";
    diag.confidence = 0.75;
    stuttometer::EvidenceItem ev{};
    ev.event_type = "CSWITCH";
    ev.pid = 4242;
    ev.secondary_pid = 0;
    ev.is_initiation = false;
    diag.evidence.push_back(ev);
    rep.diagnoses.push_back(diag);

    const auto attr = stuttometer::compute_attribution(rep, 0);
    STUTTO_ASSERT(attr.tag == stuttometer::AttributionTag::EXTERNAL_CONTENTION);
    STUTTO_ASSERT(attr.pid == 0);
    STUTTO_ASSERT(attr.process == "Unknown (preempting thread PID unresolved)");
    std::cout << "  -> CSwitch resumption unresolved preemptor (C2-7) PASSED.\n";
}

static void test_classify_severity_non_finite_guards() {
    std::cout << "[TEST] Verifying classify_severity non-finite guards (C2-12)...\n";
    const double qnan = std::numeric_limits<double>::quiet_NaN();
    const double pinf = std::numeric_limits<double>::infinity();
    const double ninf = -std::numeric_limits<double>::infinity();

    // 1. Non-finite vblank_interval_ms falls back cleanly to 60 Hz reference
    {
        stuttometer::TriggerInfo t{};
        t.source = stuttometer::TriggerSource::DXGI_PRESENT_STUTTER;
        t.reason = stuttometer::TriggerReason::RELATIVE_SPIKE;
        t.duration_ms = 60.0;
        t.baseline_avg_ms = 16.67;
        t.spike_ratio = 3.6;
        STUTTO_ASSERT(stuttometer::classify_severity(t, qnan) == stuttometer::MetricSeverity::DANGER);
        STUTTO_ASSERT(stuttometer::classify_severity(t, pinf) == stuttometer::MetricSeverity::DANGER);
        STUTTO_ASSERT(stuttometer::classify_severity(t, ninf) == stuttometer::MetricSeverity::DANGER);
    }

    // 2. Judder: non-finite baseline_avg_ms -> NORMAL; non-finite duration_ms with swing >= 2x vblank & alt < 10 -> WARNING (not DANGER)
    {
        stuttometer::TriggerInfo t{};
        t.source = stuttometer::TriggerSource::DXGI_PRESENT_STUTTER;
        t.reason = stuttometer::TriggerReason::CADENCE_JUDDER;
        t.judder_alternations = 6;
        t.judder_max_swing_q100 = 250; // 2.5x baseline -> >= 2.0 * vblank_ref so line 229 duration_persistent is reached
        t.baseline_avg_ms = qnan;
        t.duration_ms = 100.0;
        STUTTO_ASSERT(stuttometer::classify_severity(t, 16.666) == stuttometer::MetricSeverity::NORMAL);

        t.baseline_avg_ms = 16.666;
        t.duration_ms = qnan;
        STUTTO_ASSERT(stuttometer::classify_severity(t, 16.666) == stuttometer::MetricSeverity::WARNING);
    }

    // 3. Baseline-bearing non-judder: non-finite duration_ms -> NORMAL; non-finite spike_ratio -> fallback
    {
        stuttometer::TriggerInfo t{};
        t.source = stuttometer::TriggerSource::DXGI_PRESENT_STUTTER;
        t.reason = stuttometer::TriggerReason::RELATIVE_SPIKE;
        t.baseline_avg_ms = 16.666;
        t.duration_ms = qnan;
        t.spike_ratio = 4.0;
        STUTTO_ASSERT(stuttometer::classify_severity(t, 16.666) == stuttometer::MetricSeverity::NORMAL);

        t.duration_ms = pinf;
        STUTTO_ASSERT(stuttometer::classify_severity(t, 16.666) == stuttometer::MetricSeverity::NORMAL);

        t.duration_ms = 60.0;
        t.spike_ratio = qnan;
        STUTTO_ASSERT(stuttometer::classify_severity(t, 16.666) == stuttometer::MetricSeverity::DANGER);
    }

    // 4. Fallback (no baseline): non-finite duration_ms -> NORMAL
    {
        stuttometer::TriggerInfo t{};
        t.source = stuttometer::TriggerSource::DXGI_PRESENT_STUTTER;
        t.reason = stuttometer::TriggerReason::STATIC_THRESHOLD;
        t.baseline_avg_ms = 0.0;
        t.duration_ms = qnan;
        STUTTO_ASSERT(stuttometer::classify_severity(t, 16.666) == stuttometer::MetricSeverity::NORMAL);
    }

    std::cout << "  -> classify_severity non-finite guards (C2-12) PASSED.\n";
}

static void test_dwm_mixed_refresh_severity_classification() {
    using stuttometer::MetricSeverity;
    using stuttometer::TriggerInfo;
    using stuttometer::TriggerReason;
    using stuttometer::TriggerSource;

    // 200 Hz glitch (5.0 ms vblank, 3 missed = 15.0 ms, 3.0x) on 60 Hz primary (16.67 ms) -> DANGER
    TriggerInfo t200{};
    t200.source = TriggerSource::DWM_GLITCH;
    t200.reason = TriggerReason::DWM_COMPOSITOR_GLITCH;
    t200.baseline_avg_ms = 5.0;
    t200.duration_ms = 15.0;
    t200.spike_ratio = 3.0;
    STUTTO_ASSERT(stuttometer::classify_severity(t200, 16.67) == MetricSeverity::DANGER);

    // 60 Hz 2-vblank glitch (16.67 ms vblank, 33.34 ms, 2.0x) on 200 Hz primary (5.0 ms) -> WARNING
    TriggerInfo t60{};
    t60.source = TriggerSource::DWM_GLITCH;
    t60.reason = TriggerReason::DWM_COMPOSITOR_GLITCH;
    t60.baseline_avg_ms = 16.67;
    t60.duration_ms = 33.34;
    t60.spike_ratio = 2.0;
    STUTTO_ASSERT(stuttometer::classify_severity(t60, 5.0) == MetricSeverity::WARNING);

    std::cout << "  -> classify_severity mixed-refresh DWM_GLITCH PASSED.\n";
}

static void test_classify_severity_judder_clamping() {
    using stuttometer::MetricSeverity;
    using stuttometer::TriggerInfo;
    using stuttometer::TriggerReason;
    using stuttometer::TriggerSource;

    std::cout << "[TEST] Validating classify_severity judder_max_swing_q100 clamping...\n";
    const double vblank = stuttometer::DEFAULT_60HZ_VBLANK_MS; // 16.6667 ms

    auto make_judder = [&](uint16_t max_swing_q100, uint16_t alts, double dur_ms, double baseline_ms) {
        TriggerInfo t{};
        t.source = TriggerSource::FRAME_PACING_JUDDER;
        t.reason = TriggerReason::CADENCE_JUDDER;
        t.judder_max_swing_q100 = max_swing_q100;
        t.judder_alternations = alts;
        t.duration_ms = dur_ms;
        t.baseline_avg_ms = baseline_ms;
        return t;
    };

    // Extreme values (1001, 65535) must clamp identically to 1000 without overflow/NaN
    STUTTO_ASSERT(stuttometer::classify_severity(make_judder(1000, 5, 100.0, vblank), vblank) == MetricSeverity::WARNING);
    STUTTO_ASSERT(stuttometer::classify_severity(make_judder(1001, 5, 100.0, vblank), vblank) == MetricSeverity::WARNING);
    STUTTO_ASSERT(stuttometer::classify_severity(make_judder(65535, 5, 100.0, vblank), vblank) == MetricSeverity::WARNING);
    STUTTO_ASSERT(stuttometer::classify_severity(make_judder(65535, 30, 100.0, vblank), vblank) == MetricSeverity::DANGER);
    STUTTO_ASSERT(stuttometer::classify_severity(make_judder(65535, 5, 500.0, vblank), vblank) == MetricSeverity::DANGER);

    // Exact +0.05 tolerance boundary check around 1.0x and 2.0x vblank
    STUTTO_ASSERT(stuttometer::classify_severity(make_judder(100, 5, 100.0, 16.6667), vblank) == MetricSeverity::WARNING);
    STUTTO_ASSERT(stuttometer::classify_severity(make_judder(99, 5, 100.0, 16.6667), vblank) == MetricSeverity::NORMAL);
    STUTTO_ASSERT(stuttometer::classify_severity(make_judder(199, 30, 100.0, 16.6667), vblank) == MetricSeverity::WARNING);
    STUTTO_ASSERT(stuttometer::classify_severity(make_judder(200, 30, 100.0, 16.6667), vblank) == MetricSeverity::DANGER);
    std::cout << "  -> classify_severity judder clamping PASSED.\n";
}

static void test_attribution_nan_confidence_and_pso_pid_guard() {
    std::cout << "[TEST] Testing compute_attribution NaN confidence & unrelated-PID PSO guard (H-7, M-11)...\n";

    stuttometer::DiagnosticReport rep{};
    rep.trigger.target_pid = 1000;
    rep.target_process = "Game.exe";

    stuttometer::Diagnosis nan_diag{};
    nan_diag.hypothesis = "disk_io_stall";
    nan_diag.confidence = std::numeric_limits<double>::quiet_NaN();
    rep.diagnoses.push_back(nan_diag);
    auto attr_nan = stuttometer::compute_attribution(rep, 0);
    STUTTO_ASSERT(attr_nan.tag == stuttometer::AttributionTag::UNKNOWN);

    rep.diagnoses.clear();
    stuttometer::Diagnosis pso_diag{};
    pso_diag.hypothesis = "d3d12_shader_pso_compilation_stall";
    pso_diag.confidence = 0.85;
    stuttometer::EvidenceItem ev{};
    ev.pid = 9999; // unrelated PID
    pso_diag.evidence.push_back(ev);
    rep.diagnoses.push_back(pso_diag);
    auto attr_pso = stuttometer::compute_attribution(rep, 0);
    STUTTO_ASSERT(attr_pso.tag == stuttometer::AttributionTag::EXTERNAL_CONTENTION);
    STUTTO_ASSERT(attr_pso.pid == 9999);

    std::cout << "  -> NaN confidence & unrelated-PID PSO guard PASSED.\n";
}

int main() {
    std::cout << "=== Stuttometer Attribution Unit Tests ===\n";
    try {
        test_attribution_low_confidence();
        test_attribution_all_hypotheses();
        test_attribution_redaction();
        test_hypothesis_attribution_mapping();
        test_compute_attribution_pid_override();
        test_classify_severity();
        test_vram_attribution_flag_filtering();
        test_cswitch_initiation_attribution_names_preemptor();
        test_cswitch_resumption_unresolved_preemptor_does_not_blame_victim();
        test_classify_severity_non_finite_guards();
        test_dwm_mixed_refresh_severity_classification();
        test_classify_severity_judder_clamping();
        test_attribution_nan_confidence_and_pso_pid_guard();
        std::cout << ">>> All Attribution tests PASSED! <<<\n\n";
        return 0;
    } catch (const std::exception& e) {
        std::cerr << "\n[TEST FAILED] Exception: " << e.what() << "\n";
        return 1;
    }
}
