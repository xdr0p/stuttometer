#include "stuttometer/correlator.hpp"
#include "stuttometer/privilege_utils.hpp"
#include "stuttometer/internal/severity_scales.hpp"
#include "stuttometer/internal/judder_thresholds.hpp"
#include "stuttometer/internal/transition_thresholds.hpp"
#include "stuttometer/internal/audio_layout.hpp"
#include <algorithm>
#include <sstream>
#include <iomanip>
#include <chrono>
#include <cmath>
#include <ctime>
#include <array>
#include <iostream>
#include <atomic>
#include <unordered_map>

namespace stuttometer {

namespace detail {

[[nodiscard]] inline double resolve_dwm_record_vblank_ms(
    const EtwEventRecord& rec, double fallback_vblank_ms
) noexcept {
    if (rec.payload.dwm.vblank_us >= 500 && rec.payload.dwm.vblank_us <= 100'000) {
        return static_cast<double>(rec.payload.dwm.vblank_us) / 1000.0;
    }
    return (std::isfinite(fallback_vblank_ms) && fallback_vblank_ms > 0.0)
        ? fallback_vblank_ms
        : DEFAULT_60HZ_VBLANK_MS;
}

[[nodiscard]] inline uint32_t resolve_dwm_record_missed_vblanks(
    const EtwEventRecord& rec, double ref_vblank_ms
) noexcept {
    if (rec.payload.dwm.missed_vblanks > 0) {
        return rec.payload.dwm.missed_vblanks;
    }
    if (!std::isfinite(ref_vblank_ms) || ref_vblank_ms <= 0.0 || rec.duration_us == 0) {
        return 0;
    }
    const double ratio = (static_cast<double>(rec.duration_us) / 1000.0) / ref_vblank_ms;
    return saturating_double_to_u32(std::floor(ratio + 0.05));
}

// ── Scoring primitives: constexpr, zero-allocation, branch-free ──────────

/// Linear severity: value/scale clamped to [0, 1].
[[nodiscard]] constexpr double severity_linear(double value, double scale) noexcept {
    return (scale > 0.0) ? std::clamp(value / scale, 0.0, 1.0) : 0.0;
}

/// Temporal proximity: linear decay from 1.0 at offset=0 to 0.0 at |offset|=window.
[[nodiscard]] constexpr double proximity_decay(double offset_ms, double window_ms) noexcept {
    return (window_ms > 0.0) ? std::max(0.0, 1.0 - std::abs(offset_ms) / window_ms) : 0.0;
}

/// Target-PID affinity: 1.0 exact match, monitor_all_score for auto-detect, mismatch_score otherwise.
[[nodiscard]] constexpr double target_pid_affinity(
    uint32_t event_pid, uint32_t target_pid,
    double monitor_all_score, double mismatch_score = 0.0
) noexcept {
    if (target_pid != 0 && event_pid == target_pid) return 1.0;
    return (target_pid == 0) ? monitor_all_score : mismatch_score;
}

/// Core affinity: 1.0 exact match, mismatch_score otherwise.
[[nodiscard]] constexpr double core_affinity(
    uint8_t event_core, uint8_t trigger_core, double mismatch_score
) noexcept {
    return (event_core == trigger_core) ? 1.0 : mismatch_score;
}

/// Weighted confidence: base + Σ(wᵢ·fᵢ), clamped to [lo, hi].
/// Note: Defaulted factor pairs allow 1-pair (Thermal), 2-pair, 3-pair, 4-pair, or 5-pair calls without compile errors.
[[nodiscard]] constexpr double confidence_weighted(
    double base, double lo, double hi,
    double w0, double f0,
    double w1 = 0.0, double f1 = 0.0,
    double w2 = 0.0, double f2 = 0.0,
    double w3 = 0.0, double f3 = 0.0,
    double w4 = 0.0, double f4 = 0.0
) noexcept {
    return std::clamp(base + (w0 * f0) + (w1 * f1) + (w2 * f2) + (w3 * f3) + (w4 * f4), lo, hi);
}

// ── Ingestion threshold helpers: constexpr, unit-safe ───────────────────

[[nodiscard]] constexpr bool exceeds_duration_us(uint32_t duration_us, uint32_t threshold_ms) noexcept {
    return static_cast<uint64_t>(duration_us) >= static_cast<uint64_t>(threshold_ms) * 1000ull;
}

[[nodiscard]] constexpr bool exceeds_size_bytes(uint64_t bytes, uint32_t threshold_mb) noexcept {
    return bytes >= static_cast<uint64_t>(threshold_mb) * 1024u * 1024u;
}

template <typename Vec>
inline void try_emplace_candidate(Vec& vec, const EtwEventRecord& rec, double offset_ms, bool predicate) {
    if (predicate) {
        vec.push_back({ rec, offset_ms });
    }
}

} // namespace detail

static std::string format_hex_address(uint64_t addr) {
    std::stringstream ss;
    ss << "0x" << std::uppercase << std::hex << std::setfill('0') << std::setw(16) << addr;
    return ss.str();
}

static std::string get_current_utc_timestamp() {
    auto now = std::chrono::system_clock::now();
    auto tt = std::chrono::system_clock::to_time_t(now);
    std::tm tm_buf{};
    gmtime_s(&tm_buf, &tt);
    auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(now.time_since_epoch()) % 1000;

    std::stringstream ss;
    ss << std::put_time(&tm_buf, "%Y-%m-%dT%H:%M:%S")
       << "." << std::setfill('0') << std::setw(3) << ms.count() << "Z";
    return ss.str();
}

namespace {

struct HypothesisTagEntry {
    std::string_view name;
    AttributionTag   tag;
};

constexpr std::array<HypothesisTagEntry, 15> kHypothesisTagTable = {{
    // EXTERNAL_CONTENTION (8)
    {"dpc_isr_spike",                        AttributionTag::EXTERNAL_CONTENTION},
    {"disk_io_stall",                        AttributionTag::EXTERNAL_CONTENTION},
    {"context_switch_interference",          AttributionTag::EXTERNAL_CONTENTION},
    {"thermal_throttle",                     AttributionTag::EXTERNAL_CONTENTION},
    {"antimalware_interference",             AttributionTag::EXTERNAL_CONTENTION},
    {"low_memory_working_set_trim_stall",    AttributionTag::EXTERNAL_CONTENTION},
    {"physical_memory_allocation_latency",   AttributionTag::EXTERNAL_CONTENTION},
    {"unprofiled_hardware_or_smi_stall",     AttributionTag::EXTERNAL_CONTENTION},
    // GAME_ENGINE (6)
    {"gpu_pipeline_stall",                   AttributionTag::GAME_ENGINE},
    {"d3d12_shader_pso_compilation_stall",   AttributionTag::GAME_ENGINE},
    {"frame_pacing_judder",                  AttributionTag::GAME_ENGINE},
    {"page_fault_stall",                     AttributionTag::GAME_ENGINE},
    {"vram_exhaustion_paging_stall",         AttributionTag::GAME_ENGINE},
    {"virtual_memory_allocation_stall",      AttributionTag::GAME_ENGINE},
    // DWM_COMPOSITION (1)
    {"dwm_compositor_stall",                 AttributionTag::DWM_COMPOSITION},
}};

[[nodiscard]] inline EvidenceItem base_evidence(
    const EtwEventRecord& rec,
    double offset_ms,
    std::string_view event_type
) {
    EvidenceItem ev{};
    ev.event_type = event_type; // string_view -> string construction (EvidenceItem::event_type is std::string)
    ev.duration_us = rec.duration_us;
    ev.cpu_core = rec.cpu_index;
    ev.offset_from_trigger_ms = offset_ms;
    ev.pid = rec.pid;
    return ev;
}

// Tier-aware software provider coverage: omits kernel_cswitch_active from the
// denominator when intentionally disabled in "standard" or "minimal" tiers,
// while still penalizing real ETW drops or failed requested providers.
[[nodiscard]] inline double software_coverage(
    const ProviderContext& ctx,
    std::string_view provider_tier
) noexcept {
    if (ctx.etw_events_lost_delta > 0 || ctx.etw_buffers_lost_delta > 0) {
        return 0.0;
    }
    const bool omit_cswitch = is_standard_provider_tier(provider_tier) || is_minimal_provider_tier(provider_tier);
    int active = 0;
    int total  = 0;
    auto chk = [&](bool v) { total++; if (v) active++; };

    chk(ctx.kernel_dpc_active);
    if (!omit_cswitch) {
        chk(ctx.kernel_cswitch_active);
    }
    chk(ctx.kernel_disk_active);
    chk(ctx.user_dwm_active);
    chk(ctx.user_vram_paging_active);

    return (total > 0) ? (static_cast<double>(active) / total) : 0.0;
}

// Tier-aware coverage helper for transition salience (DEC-6):
// Omits kernel_cswitch_active from the denominator when intentionally disabled
// in "standard" or "minimal" provider tiers, while still penalizing real ETW drops.
[[nodiscard]] inline double transition_coverage(
    const ProviderContext& ctx,
    std::string_view provider_tier
) noexcept {
    if (ctx.etw_events_lost_delta > 0 || ctx.etw_buffers_lost_delta > 0) {
        return 0.0;
    }
    const bool omit_cswitch = is_standard_provider_tier(provider_tier) || is_minimal_provider_tier(provider_tier);
    int active = 0;
    int total  = 0;
    auto chk = [&](bool v) { total++; if (v) active++; };

    chk(ctx.kernel_dpc_active);
    if (!omit_cswitch) {
        chk(ctx.kernel_cswitch_active);
    }
    chk(ctx.kernel_disk_active);
    chk(ctx.user_dwm_active);
    chk(ctx.user_vram_paging_active);

    return (total > 0) ? (static_cast<double>(active) / total) : 0.0;
}

[[nodiscard]] inline std::string software_ruling_out_clause(const ProviderContext& ctx) {
    const bool dpc_ok     = ctx.kernel_dpc_active;
    const bool cswitch_ok = ctx.kernel_cswitch_active;
    const bool disk_ok    = ctx.kernel_disk_active;

    if (dpc_ok && cswitch_ok && disk_ok) {
        return "No software driver DPC/ISR, disk, or thread preemption freezes were observed.";
    }
    if (!dpc_ok && !cswitch_ok && !disk_ok) {
        return "No software-cause providers were active; software-side attribution is unavailable.";
    }
    std::string s = "No software-side freezes were observed among the active providers (";
    bool first = true;
    auto append = [&](const char* name, bool ok) {
        if (!first) s += ", ";
        s += name;
        s += (ok ? ": active" : ": INACTIVE");
        first = false;
    };
    append("DPC/ISR", dpc_ok);
    append("CSwitch", cswitch_ok);
    append("Disk", disk_ok);
    s += ").";
    return s;
}

} // anonymous namespace

AttributionTag attribution_tag_for_hypothesis(std::string_view hypothesis) noexcept {
    for (const auto& entry : kHypothesisTagTable) {
        if (hypothesis == entry.name) {
            return entry.tag;
        }
    }
    return AttributionTag::UNKNOWN;
}


MetricSeverity classify_severity(
    const TriggerInfo& trigger,
    double vblank_interval_ms,
    double configured_warn_ratio
) noexcept {
    // Invariant: TriggerEngine::on_audio_glitch rejects glitch_count == 0, so audio triggers are unconditionally DANGER.
    if (trigger.source == TriggerSource::AUDIO_GLITCH) {
        return MetricSeverity::DANGER;
    }

    // Hardware vblank interval reference: pinned to physical display timing.
    // Note: hardware_vblank_ms is currently a session-start snapshot from the primary monitor.
    const double vblank_ref = (std::isfinite(vblank_interval_ms) && vblank_interval_ms > 0.0)
        ? vblank_interval_ms : DEFAULT_60HZ_VBLANK_MS;

    if (trigger.reason == TriggerReason::CADENCE_JUDDER || trigger.source == TriggerSource::FRAME_PACING_JUDDER) {
        if (!std::isfinite(trigger.baseline_avg_ms) || trigger.baseline_avg_ms <= 0.0 ||
            trigger.judder_alternations < 1) {
            return MetricSeverity::NORMAL;
        }

        // Peak-to-peak delta between consecutive frames, maximized over the episode.
        // For symmetric alternation it equals 2x the per-frame deviation from mean.
        const double clamped_swing_ratio = std::min<uint16_t>(trigger.judder_max_swing_q100, 1000) / 100.0;
        const double swing_pp_ms = clamped_swing_ratio * trigger.baseline_avg_ms;

        if (!std::isfinite(swing_pp_ms) || (swing_pp_ms + 0.05) < 1.0 * vblank_ref) {
            return MetricSeverity::NORMAL;
        }
        if ((swing_pp_ms + 0.05) < 2.0 * vblank_ref) {
            return MetricSeverity::WARNING;
        }

        using namespace judder_thresholds;
        const bool duration_persistent =
            std::isfinite(trigger.duration_ms) && (trigger.duration_ms >= JUDDER_DANGER_MIN_DUR_MS);
        const bool persistent = (trigger.judder_alternations >= JUDDER_DANGER_MIN_ALT ||
                                 duration_persistent);
        return persistent ? MetricSeverity::DANGER : MetricSeverity::WARNING;
    }

    // Baseline availability predicate: baseline is available iff both spike_ratio and baseline_avg_ms are finite and positive.
    const bool has_baseline =
        std::isfinite(trigger.spike_ratio) && trigger.spike_ratio > 0.0 &&
        std::isfinite(trigger.baseline_avg_ms) && trigger.baseline_avg_ms > 0.0;

    if (has_baseline) {
        const bool is_dwm = (trigger.source == TriggerSource::DWM_GLITCH);
        double warn_ratio = is_dwm
            ? 2.0
            : compute_adaptive_pacing_params(trigger.baseline_avg_ms).spike_multiplier;
        double abs_warn_mult = 1.5;
        if (!is_dwm && std::isfinite(configured_warn_ratio) && configured_warn_ratio > 0.0) {
            const double clamped_cfg_ratio = std::max(1.2, configured_warn_ratio);
            warn_ratio = std::min(warn_ratio, clamped_cfg_ratio);
            abs_warn_mult = std::min(1.5, clamped_cfg_ratio);
        }
        // Apply +0.05 vblank-ratio tolerance for DWM_GLITCH, and 0.003 rounding epsilon
        // for non-DWM triggers to absorb 60.00 Hz / 144 Hz integer-QPC quantization (A-11).
        const double eff_ratio = is_dwm ? (trigger.spike_ratio + 0.05) : trigger.spike_ratio;
        const double ratio_eps = is_dwm ? 0.0 : 0.003;
        const MetricSeverity rel = (eff_ratio >= (3.0 - ratio_eps))        ? MetricSeverity::DANGER
                                 : (eff_ratio >= (warn_ratio - ratio_eps)) ? MetricSeverity::WARNING
                                                                           : MetricSeverity::NORMAL;
        if (!std::isfinite(trigger.duration_ms)) {
            return MetricSeverity::NORMAL;
        }
        // Absolute disturbance unmeasurable in incomplete test fixtures -> cap cannot be applied.
        // Defensive branch only; production baseline-bearing triggers always carry duration_ms.
        if (trigger.duration_ms <= 0.0) {
            return rel;
        }

        const double abs_ref_ms = is_dwm
            ? trigger.baseline_avg_ms
            : vblank_ref;
        const MetricSeverity abs = compute_duration_severity_fallback(trigger.duration_ms, abs_ref_ms, abs_warn_mult);
        // Safety property: std::min(rel, abs) is monotonically <= the legacy severity.
        // It suppresses sub-cadence micro-wobbles while preserving multi-frame stalls.
        return std::min(rel, abs);
    }

    // Fallback: only reached when baseline is pending or unavailable
    if (!std::isfinite(trigger.duration_ms)) {
        return MetricSeverity::NORMAL;
    }
    return compute_duration_severity_fallback(trigger.duration_ms, vblank_ref);
}

AttributionResult compute_attribution(const DiagnosticReport& report, uint32_t cached_dwm_pid) {
    try {
        if (report.diagnoses.empty() ||
            !std::isfinite(report.diagnoses[0].confidence) ||
            report.diagnoses[0].confidence < MIN_ATTRIBUTION_CONFIDENCE) {
            return AttributionResult{
                .tag = AttributionTag::UNKNOWN,
                .pid = 0,
                .process = "Unknown",
                .redacted = false
            };
        }

        const auto& top = report.diagnoses[0];
        const auto* ev0 = top.evidence.empty() ? nullptr : &top.evidence[0];
        uint32_t ev_pid = ev0 ? ev0->pid : 0;
        std::string ev_driver = ev0 ? ev0->driver_module : "";

        AttributionTag tag = attribution_tag_for_hypothesis(top.hypothesis);
        uint32_t pid = 0;
        std::string process;

        const std::string& h = top.hypothesis;
        if (h == "dpc_isr_spike") {
            pid = 4;
            process = (ev_driver.empty() || ev_driver == "unknown_kernel_address")
                ? "System (unresolved driver)" : (ev_driver + " (System)");
        } else if (h == "disk_io_stall") {
            pid = ev_pid ? ev_pid : 4;
            process = ev_pid ? get_process_name_by_pid(ev_pid) : "System Disk I/O";
            if (process.empty()) process = "System Disk I/O";
        } else if (h == "context_switch_interference") {
            if (ev0 && ev0->is_initiation) {
                // Initiation-only record: ev0->pid is the incoming preemptor, ev0->secondary_pid is the outgoing victim.
                pid = ev_pid;
            } else {
                // Resumption record: ev0->secondary_pid is the preemptor (never fall back to victim ev_pid).
                pid = ev0 ? ev0->secondary_pid : 0;
            }
            if (pid != 0 && report.trigger.target_pid != 0 && pid == report.trigger.target_pid) {
                // Intra-process preemption (e.g., game worker thread preempting render thread) (A-14)
                tag = AttributionTag::GAME_ENGINE;
                process = report.target_process.empty() ? get_process_name_by_pid(pid) : report.target_process;
                if (process.empty()) process = "Target Process";
            } else {
                process = pid ? get_process_name_by_pid(pid) : "Unknown (preempting thread PID unresolved)";
                if (process.empty()) process = "Unknown (preempting thread PID unresolved)";
            }
        } else if (h == "gpu_pipeline_stall" || h == "frame_pacing_judder") {
            pid = report.trigger.target_pid;
            process = report.target_process.empty() ? "Target Process" : report.target_process;
        } else if (h == "d3d12_shader_pso_compilation_stall") {
            if (ev_pid != 0 && report.trigger.target_pid != 0 && ev_pid != report.trigger.target_pid) {
                tag = AttributionTag::EXTERNAL_CONTENTION;
                pid = ev_pid;
                process = get_process_name_by_pid(ev_pid);
                if (process.empty()) process = "External D3D12 Process";
            } else {
                pid = report.trigger.target_pid;
                process = report.target_process.empty() ? "Target Process" : report.target_process;
            }
        } else if (h == "dwm_compositor_stall") {
            const uint32_t dwm_pid = (ev_pid != 0) ? ev_pid : cached_dwm_pid;
            pid = (dwm_pid != 0) ? dwm_pid : 4;
            process = (dwm_pid != 0) ? "dwm.exe" : "dwm.exe (unresolved, System)";
        } else if (h == "page_fault_stall" || h == "vram_exhaustion_paging_stall" || h == "virtual_memory_allocation_stall") {
            // NOTE: attribution_tag_for_hypothesis() returns GAME_ENGINE as the default for
            // these three hypotheses, but the actual attribution is PID-dependent at runtime.
            // The override below always reassigns the tag; the pure function's return is used
            // for these three only as documentation of the fallback case.
            if (ev_pid != 0 && ev_pid != report.trigger.target_pid) {
                tag = AttributionTag::EXTERNAL_CONTENTION;
                pid = ev_pid;
                process = get_process_name_by_pid(ev_pid);
                if (process.empty()) process = (h == "page_fault_stall") ? "Unknown Page Fault" : "External Allocator";
            } else if (ev_pid == 0) {
                tag = AttributionTag::EXTERNAL_CONTENTION;
                pid = 0;
                process = "System (unresolved PID)";
            } else {
                tag = AttributionTag::GAME_ENGINE;
                pid = report.trigger.target_pid;
                process = report.target_process.empty() ? "Target Process" : report.target_process;
            }
        } else if (h == "thermal_throttle") {
            pid = 0;
            process = "CPU Thermal Throttling (Hardware)";
        } else if (h == "antimalware_interference") {
            pid = ev_pid ? ev_pid : resolve_process_name_to_pid("MsMpEng.exe");
            process = "MsMpEng.exe";
        } else if (h == "low_memory_working_set_trim_stall" || h == "physical_memory_allocation_latency") {
            pid = 4;
            process = "NT Kernel (System Memory Manager)";
        } else if (h == "unprofiled_hardware_or_smi_stall") {
            pid = 0;
            process = "Hardware / BIOS SMI Execution";
        } else {
            pid = 0;
            process = "Unknown";
        }

        return AttributionResult{
            .tag = tag,
            .pid = pid,
            .process = process,
            .redacted = false
        };
    } catch (const std::exception& ex) {
        static std::atomic<bool> logged{false};
        bool expected = false;
        if (logged.compare_exchange_strong(expected, true)) {
            std::cerr << "[CORRELATOR] Warning: Attribution calculation failed: " << ex.what() << "\n";
        }
        return AttributionResult{
            .tag = AttributionTag::UNKNOWN,
            .pid = 0,
            .process = "Unknown",
            .redacted = false
        };
    }
}

CorrelationEngine::CorrelationEngine(
    const DriverSymbolResolver& driver_resolver,
    const CorrelatorThresholds& thresholds,
    const AntimalwarePathResolver* path_resolver
)
    : driver_resolver_(driver_resolver)
    , thresholds_(thresholds)
    , path_resolver_(path_resolver)
    , cached_dwm_pid_(resolve_process_name_to_pid("dwm.exe"))
{
}

DiagnosticReport CorrelationEngine::correlate(
    const std::vector<EtwEventRecord>& snapshot,
    const TriggerInfo& trigger,
    uint64_t qpc_freq,
    const ProviderContext& provider_ctx,
    uint64_t dropped_events,
    uint64_t unpaired_evictions,
    uint64_t insertion_failures,
    uint64_t producer_dropped_events
) const {
    CorrelateOptions default_opts{};
    return correlate(snapshot, trigger, qpc_freq, default_opts, provider_ctx,
                     dropped_events, unpaired_evictions, insertion_failures, producer_dropped_events);
}

DiagnosticReport CorrelationEngine::correlate(
    const std::vector<EtwEventRecord>& snapshot,
    const TriggerInfo& raw_trigger,
    uint64_t qpc_freq,
    const CorrelateOptions& options,
    const ProviderContext& provider_ctx,
    uint64_t dropped_events,
    uint64_t unpaired_evictions,
    uint64_t insertion_failures,
    uint64_t producer_dropped_events
) const {
    TriggerInfo trigger = raw_trigger;
    if (!std::isfinite(trigger.duration_ms) || trigger.duration_ms < 0.0) {
        trigger.duration_ms = 0.0;
    }
    if (!std::isfinite(trigger.baseline_avg_ms) || trigger.baseline_avg_ms < 0.0) {
        trigger.baseline_avg_ms = 0.0;
    }
    if (!std::isfinite(trigger.baseline_fps) || trigger.baseline_fps < 0.0) {
        trigger.baseline_fps = 0.0;
    }
    if (!std::isfinite(trigger.spike_ratio) || trigger.spike_ratio < 0.0) {
        trigger.spike_ratio = 0.0;
    }

    DiagnosticReport report;
    report.timestamp_utc = get_current_utc_timestamp();
    report.trigger = trigger;
    report.window_pre_ms = options.window_pre_ms;
    report.window_post_ms = options.window_post_ms;
    report.present_threshold_ms = options.present_threshold_ms;
    report.hardware_vblank_ms = (options.hardware_vblank_ms > 0.0) ? options.hardware_vblank_ms : options.present_threshold_ms;
    report.configured_warn_ratio = options.configured_warn_ratio;
    report.provider_tier = options.provider_tier;
    report.capture_mode = (options.capture_mode != CaptureMode::UNSPECIFIED)
        ? options.capture_mode
        : CaptureMode::MONITOR_ALL;
    report.redacted = options.redact;
    if (trigger.target_pid != 0) {
        report.target_process = get_process_name_by_pid(trigger.target_pid);
        if (report.target_process.empty()) {
            report.target_process = "Target Process (PID " + std::to_string(trigger.target_pid) + ")";
        }
    }
    report.total_events = snapshot.size();
    report.dropped_events = dropped_events;
    report.producer_dropped_events = producer_dropped_events;
    report.unpaired_evictions = unpaired_evictions;
    report.insertion_failures = insertion_failures;
    report.etw_events_lost = provider_ctx.etw_events_lost;
    report.etw_buffers_lost = provider_ctx.etw_buffers_lost;
    const uint64_t effective_qpc_freq = (qpc_freq > 0) ? qpc_freq : get_qpc_frequency();
    report.qpc_frequency = effective_qpc_freq;
    report.provider_context = provider_ctx;
    report.thresholds = thresholds_;

    // 1. Accumulate category counts & search for anomaly candidates (local thread-safe candidate buffers)
    std::vector<DpcCandidate> dpc_candidates; dpc_candidates.reserve(128);
    std::vector<DiskCandidate> disk_candidates; disk_candidates.reserve(128);
    std::vector<CSwitchCandidate> cswitch_candidates; cswitch_candidates.reserve(256);
    std::vector<DwmCandidate> dwm_candidates; dwm_candidates.reserve(64);
    std::vector<PageFaultCandidate> pagefault_candidates; pagefault_candidates.reserve(64);
    std::vector<AntimalwareCandidate> antimalware_candidates; antimalware_candidates.reserve(64);
    std::vector<D3D12PsoCandidate> d3d12_candidates; d3d12_candidates.reserve(64);
    std::vector<VramPagingCandidate> vram_candidates; vram_candidates.reserve(64);
    std::vector<MemVirtualAllocCandidate> mem_alloc_candidates; mem_alloc_candidates.reserve(64);
    std::vector<MemTrimCandidate> mem_trim_candidates; mem_trim_candidates.reserve(64);
    std::vector<MemPhysicalAllocCandidate> mem_physical_candidates; mem_physical_candidates.reserve(64);
    struct AudioCandidate { EtwEventRecord record; double offset_ms; };
    std::vector<AudioCandidate> audio_candidates; audio_candidates.reserve(16);

    struct ThermalState {
        bool     detected{false};
        uint32_t core{0};       // uint32_t ensures numeric streaming into std::stringstream
        uint32_t cap_seconds{0};
        double   worst_offset_ms{0.0};
        EtwEventRecord worst_record{};
    } thermal;

    uint64_t target_thread_preempt_us = 0;
    std::unordered_map<uint32_t, uint64_t> core_tid_preempt_us;
    // Track latest observed resumption QPC per TID across all CSWITCH records in snapshot (C2-6)
    std::unordered_map<uint32_t, uint64_t> max_resumption_qpc;

    const double corr_post_limit_ms = (options.correlation_post_ms >= 0.0)
        ? options.correlation_post_ms
        : options.window_post_ms;
    const double preempt_win_start_ms = (trigger.duration_ms > 0.0)
        ? (-trigger.duration_ms - 5.0)
        : -30.0;
    const double preempt_win_end_ms = (trigger.duration_ms > 0.0)
        ? 5.0
        : corr_post_limit_ms;

    for (const auto& rec : snapshot) {
        const double offset_ms = (rec.qpc_timestamp >= trigger.trigger_timestamp_qpc)
            ? qpc_delta_to_ms(rec.qpc_timestamp - trigger.trigger_timestamp_qpc, effective_qpc_freq)
            : -qpc_delta_to_ms(trigger.trigger_timestamp_qpc - rec.qpc_timestamp, effective_qpc_freq);
        const double start_offset_ms = offset_ms - (static_cast<double>(rec.duration_us) / 1000.0);
        const bool overlaps_corr_window = (start_offset_ms <= corr_post_limit_ms);

        switch (static_cast<EventCategory>(rec.category)) {
            case EventCategory::DXGI:
                ++report.event_counts.dxgi;
                break;
            case EventCategory::AUDIO: {
                ++report.event_counts.audio;
                const uint16_t ev_id = (rec.event_id != 0)
                    ? rec.event_id
                    : static_cast<uint16_t>(rec.auxiliary_data);
                const bool is_glitch_rec =
                    ((rec.flags & EventFlags::AUDIO_BUFFER_UNDERRUN) != 0) ||
                    (ev_id >= audio_layout::glitch_detection::EVENT_ID_MIN &&
                     ev_id <= audio_layout::glitch_detection::EVENT_ID_MAX);
                if (overlaps_corr_window && is_glitch_rec && audio_candidates.size() < 64) {
                    audio_candidates.push_back({ rec, offset_ms });
                }
                break;
            }
            case EventCategory::DXGKRNL_MMIOFLIP:
                ++report.event_counts.dxgkrnl_mmioflip;
                break;
            case EventCategory::DXGKRNL_PRESENT:
                ++report.event_counts.dxgkrnl_present;
                break;
            case EventCategory::DXGKRNL_VSYNCDPC:
                ++report.event_counts.dxgkrnl_vsyncdpc;
                break;
            case EventCategory::DWM_GLITCH: {
                ++report.event_counts.dwm_glitch;
                const double dwm_ref_vb_ms = detail::resolve_dwm_record_vblank_ms(rec, report.hardware_vblank_ms);
                const uint32_t dwm_missed = detail::resolve_dwm_record_missed_vblanks(rec, dwm_ref_vb_ms);
                // Tighter post-boundary gating for DWM_GLITCH only (do not alter global overlaps_corr_window for PSO overlap).
                const bool dwm_in_corr_window = (offset_ms <= corr_post_limit_ms + dwm_ref_vb_ms);
                if (dwm_in_corr_window && rec.duration_us > 0 &&
                    !(rec.flags & EventFlags::DWM_GLITCH_DEDUPLICATED) &&
                    dwm_missed >= thresholds_.dwm_min_missed_vblanks) {
                    dwm_candidates.push_back({ rec, offset_ms });
                }
                break;
            }
            case EventCategory::DPC:
                ++report.event_counts.dpc;
                if (overlaps_corr_window && rec.duration_us >= thresholds_.dpc_threshold_us) {
                    DpcCandidate cand;
                    cand.record = rec;
                    cand.offset_ms = offset_ms;
                    cand.driver_name = driver_resolver_.resolve_driver_name(rec.payload.routine_addr);
                    dpc_candidates.push_back(std::move(cand));
                }
                break;
            case EventCategory::ISR:
                ++report.event_counts.isr;
                if (overlaps_corr_window && rec.duration_us >= thresholds_.isr_threshold_us) {
                    DpcCandidate cand;
                    cand.record = rec;
                    cand.offset_ms = offset_ms;
                    cand.driver_name = driver_resolver_.resolve_driver_name(rec.payload.routine_addr);
                    dpc_candidates.push_back(std::move(cand));
                }
                break;
            case EventCategory::DISK:
                ++report.event_counts.disk;
                if (overlaps_corr_window) {
                    detail::try_emplace_candidate(disk_candidates, rec, offset_ms,
                        detail::exceeds_duration_us(rec.duration_us, thresholds_.disk_threshold_ms));
                }
                break;
            case EventCategory::CSWITCH: {
                ++report.event_counts.cswitch;
                auto& max_ts = max_resumption_qpc[rec.tid];
                if (rec.qpc_timestamp > max_ts) {
                    max_ts = rec.qpc_timestamp;
                }
                if (overlaps_corr_window && !(rec.flags & EventFlags::CSWITCH_VOLUNTARY)) {
                    const double clipped_start = std::max(start_offset_ms, preempt_win_start_ms);
                    const double clipped_end   = std::min(offset_ms, preempt_win_end_ms);
                    const uint64_t overlap_us  = (clipped_end > clipped_start)
                        ? saturating_double_to_u64((clipped_end - clipped_start) * 1000.0)
                        : 0ULL;
                    if (overlap_us > 0) {
                        if (trigger.target_tid != 0 && rec.tid == trigger.target_tid) {
                            target_thread_preempt_us += overlap_us;
                        } else if (trigger.target_tid == 0 &&
                                   rec.cpu_index == trigger.cpu_index &&
                                   (trigger.target_pid == 0 || rec.pid == trigger.target_pid)) {
                            core_tid_preempt_us[rec.tid] += overlap_us;
                        }
                    }
                }
                if (overlaps_corr_window) {
                    if (trigger.target_tid != 0) {
                        if (rec.tid == trigger.target_tid && !(rec.flags & EventFlags::CSWITCH_VOLUNTARY)) {
                            if (detail::exceeds_duration_us(rec.duration_us, thresholds_.cswitch_preempt_ms)) {
                                cswitch_candidates.push_back({ rec, offset_ms, true });
                            }
                        } else if (offset_ms <= corr_post_limit_ms && rec.payload.cswitch.prev_tid == trigger.target_tid) {
                            // Switch-out event marks preemption initiation ONLY if outgoing departure was involuntary
                            if (!(rec.flags & EventFlags::CSWITCH_OUT_VOLUNTARY)) {
                                EtwEventRecord switch_out_rec = rec;
                                switch_out_rec.duration_us = 0;
                                cswitch_candidates.push_back({ switch_out_rec, offset_ms, false });
                            }
                        }
                    } else if (trigger.target_pid != 0) {
                        const bool is_target_in = (rec.pid == trigger.target_pid);
                        const bool is_target_out = (rec.payload.cswitch.prev_pid == trigger.target_pid);
                        if (is_target_in && !(rec.flags & EventFlags::CSWITCH_VOLUNTARY)) {
                            if (detail::exceeds_duration_us(rec.duration_us, thresholds_.cswitch_preempt_ms)) {
                                cswitch_candidates.push_back({ rec, offset_ms, true });
                            }
                        }
                        if (offset_ms <= corr_post_limit_ms && is_target_out && !(rec.flags & EventFlags::CSWITCH_OUT_VOLUNTARY)) {
                            EtwEventRecord switch_out_rec = rec;
                            switch_out_rec.duration_us = 0;
                            cswitch_candidates.push_back({ switch_out_rec, offset_ms, false });
                        }
                    } else {
                        // Auto-detect mode (monitor-all): collect severe involuntary preemptions across any thread
                        if (detail::exceeds_duration_us(rec.duration_us, thresholds_.cswitch_preempt_ms) && !(rec.flags & EventFlags::CSWITCH_VOLUNTARY)) {
                            cswitch_candidates.push_back({ rec, offset_ms, true });
                        }
                    }
                }
                break;
            }
            case EventCategory::PROFILE:
                ++report.event_counts.profile;
                break;
            case EventCategory::PAGE_FAULT:
                ++report.event_counts.page_fault;
                if (overlaps_corr_window) {
                    detail::try_emplace_candidate(pagefault_candidates, rec, offset_ms,
                        detail::exceeds_duration_us(rec.duration_us, thresholds_.pagefault_threshold_ms));
                }
                break;
            case EventCategory::THERMAL_THROTTLE:
                ++report.event_counts.thermal_throttle;
                if (overlaps_corr_window && (!thermal.detected || rec.auxiliary_data > thermal.cap_seconds)) {
                    thermal.detected = true;
                    thermal.core = rec.cpu_index;
                    thermal.cap_seconds = static_cast<uint32_t>(rec.auxiliary_data);
                    thermal.worst_offset_ms = offset_ms;
                    thermal.worst_record = rec;
                }
                break;
            case EventCategory::ANTIMALWARE_SCAN:
                ++report.event_counts.antimalware_scan;
                if (overlaps_corr_window) {
                    detail::try_emplace_candidate(antimalware_candidates, rec, offset_ms,
                        detail::exceeds_duration_us(rec.duration_us, thresholds_.antimalware_threshold_ms));
                }
                break;
            case EventCategory::D3D12_PSO_CREATE:
                ++report.event_counts.d3d12_pso_create;
                if (overlaps_corr_window && (trigger.target_pid == 0 || rec.pid == trigger.target_pid)) {
                    detail::try_emplace_candidate(d3d12_candidates, rec, offset_ms,
                        detail::exceeds_duration_us(rec.duration_us, thresholds_.d3d12_pso_threshold_ms));
                }
                break;
            case EventCategory::DXGKRNL_VRAM_PAGING:
                ++report.event_counts.dxgkrnl_vram_paging;
                if (provider_ctx.user_vram_paging_active && overlaps_corr_window) {
                    detail::try_emplace_candidate(vram_candidates, rec, offset_ms,
                        detail::exceeds_size_bytes(rec.auxiliary_data, thresholds_.vram_demoted_threshold_mb) &&
                        (rec.flags & EventFlags::VRAM_DEMOTED_COMMITMENT));
                }
                break;
            case EventCategory::MEM_VIRTUAL_ALLOC:
                ++report.event_counts.mem_virtual_alloc;
                if (provider_ctx.kernel_pagefault_active && overlaps_corr_window) {
                    detail::try_emplace_candidate(mem_alloc_candidates, rec, offset_ms,
                        detail::exceeds_size_bytes(rec.auxiliary_data, thresholds_.mem_alloc_threshold_mb));
                }
                break;
            case EventCategory::MEM_WORKING_SET_TRIM:
                ++report.event_counts.mem_working_set_trim;
                if (provider_ctx.kernel_memory_active && overlaps_corr_window) {
                    detail::try_emplace_candidate(mem_trim_candidates, rec, offset_ms,
                        detail::exceeds_size_bytes(rec.auxiliary_data, thresholds_.mem_trim_threshold_mb));
                }
                break;
            case EventCategory::MEM_PHYSICAL_ALLOC:
                ++report.event_counts.mem_physical_alloc;
                if (provider_ctx.kernel_memory_active && overlaps_corr_window) {
                    detail::try_emplace_candidate(mem_physical_candidates, rec, offset_ms,
                        rec.duration_us >= thresholds_.mem_physical_latency_us);
                }
                break;
            case EventCategory::PROCESS:
                break;
            default:
                break;
        }
    }

    std::vector<Diagnosis> hypotheses;
    constexpr size_t MAX_EVIDENCE_ITEMS = 10;

    uint64_t max_core_thread_preempt_us = 0;
    uint32_t worst_core_tid = 0;
    if (trigger.target_tid == 0) {
        for (const auto& [tid, us] : core_tid_preempt_us) {
            if (us > max_core_thread_preempt_us) {
                max_core_thread_preempt_us = us;
                worst_core_tid = tid;
            }
        }
    }
    const uint64_t in_gap_preempt_us = (trigger.target_tid != 0)
        ? target_thread_preempt_us
        : max_core_thread_preempt_us;
    const uint64_t preempt_thresh_us = static_cast<uint64_t>(thresholds_.cswitch_preempt_ms) * 1000ULL;
    const bool no_cumulative_preemption =
        !provider_ctx.kernel_cswitch_active ||
        (static_cast<double>(in_gap_preempt_us) <
         (detail::severity::gpu_stall::VETO_DOMINANCE_FACTOR * static_cast<double>(preempt_thresh_us)));

    // 2. Evaluate DPC / ISR Anomaly Hypothesis
    if (!dpc_candidates.empty()) {
        auto dpc_score = [&](const DpcCandidate& c) noexcept {
            return detail::confidence_weighted(
                0.40, 0.0, 1.0,
                0.35, detail::severity_linear(c.record.duration_us, detail::severity::DPC_ISR_SCALE_US),
                0.15, detail::proximity_decay(c.offset_ms, detail::severity::proximity::DPC_ISR_WINDOW_MS),
                0.08, detail::core_affinity(c.record.cpu_index, trigger.cpu_index, 0.5));
        };
        std::sort(dpc_candidates.begin(), dpc_candidates.end(), [&](const DpcCandidate& a, const DpcCandidate& b) {
            const double sa = dpc_score(a);
            const double sb = dpc_score(b);
            if (sa != sb) return sa > sb;
            const bool ca = (a.record.cpu_index == trigger.cpu_index);
            const bool cb = (b.record.cpu_index == trigger.cpu_index);
            if (ca != cb) return ca;
            if (a.record.duration_us != b.record.duration_us) return a.record.duration_us > b.record.duration_us;
            return std::abs(a.offset_ms) < std::abs(b.offset_ms);
        });

        const auto& worst = dpc_candidates.front();
        const double duration_severity = detail::severity_linear(worst.record.duration_us, detail::severity::DPC_ISR_SCALE_US);
        const double temporal_proximity = detail::proximity_decay(worst.offset_ms, detail::severity::proximity::DPC_ISR_WINDOW_MS);
        const double core_match = detail::core_affinity(worst.record.cpu_index, trigger.cpu_index, 0.5);

        // Weights sum to 0.98 max (0.40 base + 0.35 duration + 0.15 temporal + 0.08 core)
        const double confidence = detail::confidence_weighted(0.40, 0.0, 1.0, 0.35, duration_severity, 0.15, temporal_proximity, 0.08, core_match);

        Diagnosis diag;
        diag.hypothesis = "dpc_isr_spike";
        diag.confidence = confidence;
        diag.factors = { duration_severity, core_match, temporal_proximity };

        std::stringstream ss;
        ss << "Driver " << worst.driver_name << " executed a single " 
           << category_to_string(static_cast<EventCategory>(worst.record.category))
           << " routine for " << std::fixed << std::setprecision(2) << (worst.record.duration_us / 1000.0)
           << "ms on Core " << static_cast<int>(worst.record.cpu_index)
           << ", stalling thread execution during the performance window.";
        diag.summary = ss.str();

        for (size_t i = 0; i < std::min(dpc_candidates.size(), MAX_EVIDENCE_ITEMS); ++i) {
            const auto& cand = dpc_candidates[i];
            auto ev = base_evidence(cand.record, cand.offset_ms, category_to_string(static_cast<EventCategory>(cand.record.category)));
            ev.driver_module = cand.driver_name;
            ev.routine_address = format_hex_address(cand.record.payload.routine_addr);
            diag.evidence.push_back(std::move(ev));
        }

        hypotheses.push_back(std::move(diag));
    }

    // 3. Evaluate Disk I/O Stall Hypothesis
    if (!disk_candidates.empty()) {
        auto disk_score = [&](const DiskCandidate& c) noexcept {
            const double lat = c.record.duration_us / 1000.0;
            return detail::confidence_weighted(
                0.40, 0.0, 0.95,
                0.35, detail::severity_linear(lat, detail::severity::DISK_IO_SCALE_MS),
                0.15, detail::target_pid_affinity(c.record.pid, trigger.target_pid, 0.5, 0.0),
                0.10, detail::proximity_decay(c.offset_ms, detail::severity::proximity::GENERAL_WINDOW_MS));
        };
        std::sort(disk_candidates.begin(), disk_candidates.end(), [&](const DiskCandidate& a, const DiskCandidate& b) {
            const double sa = disk_score(a);
            const double sb = disk_score(b);
            if (sa != sb) return sa > sb;
            const bool pa = (trigger.target_pid != 0 && a.record.pid == trigger.target_pid);
            const bool pb = (trigger.target_pid != 0 && b.record.pid == trigger.target_pid);
            if (pa != pb) return pa;
            if (a.record.duration_us != b.record.duration_us) return a.record.duration_us > b.record.duration_us;
            return std::abs(a.offset_ms) < std::abs(b.offset_ms);
        });

        const auto& worst = disk_candidates.front();
        const double lat_ms = worst.record.duration_us / 1000.0;
        const double duration_severity = detail::severity_linear(lat_ms, detail::severity::DISK_IO_SCALE_MS);
        const double is_target_proc = detail::target_pid_affinity(worst.record.pid, trigger.target_pid, 0.5, 0.0);
        const double temporal_proximity = detail::proximity_decay(worst.offset_ms, detail::severity::proximity::GENERAL_WINDOW_MS);

        double confidence = detail::confidence_weighted(0.40, 0.0, 0.95, 0.35, duration_severity, 0.15, is_target_proc, 0.10, temporal_proximity);
        if (trigger.target_pid != 0 && worst.record.pid != trigger.target_pid && worst.record.pid != 0) {
            confidence = std::min(confidence, detail::severity::EXTERNAL_PID_SECONDARY_CONFIDENCE_CAP);
        }

        Diagnosis diag;
        diag.hypothesis = "disk_io_stall";
        diag.confidence = confidence;
        diag.factors = { duration_severity, is_target_proc, temporal_proximity };

        std::stringstream ss;
        ss << "Synchronous disk I/O operation stalled for " << std::fixed << std::setprecision(1)
           << lat_ms << "ms (" << ((worst.record.flags & EventFlags::DISK_IS_WRITE) ? "Write" : "Read")
           << " of " << worst.record.auxiliary_data << " bytes) during the trigger window.";
        diag.summary = ss.str();

        for (size_t i = 0; i < std::min(disk_candidates.size(), MAX_EVIDENCE_ITEMS); ++i) {
            const auto& cand = disk_candidates[i];
            auto ev = base_evidence(cand.record, cand.offset_ms, "DISK");
            ev.driver_module = "storport.sys / disk.sys";
            ev.routine_address = format_hex_address(cand.record.payload.file_key);
            ev.extra_info = std::to_string(cand.record.auxiliary_data) + " bytes";
            diag.evidence.push_back(std::move(ev));
        }

        hypotheses.push_back(std::move(diag));
    }

    // 4. Evaluate Context Switch Preemption Hypothesis
    // Propagate closest preceding involuntary initiation's preemptor PID onto resumption records
    // whose prev_pid == 0 before C2-6 prunes initiation candidates (A-14).
    if (!cswitch_candidates.empty()) {
        for (auto& res_cand : cswitch_candidates) {
            if (!res_cand.is_resumption || res_cand.record.payload.cswitch.prev_pid != 0) {
                continue;
            }
            uint64_t best_init_qpc = 0;
            uint32_t best_preemptor_pid = 0;
            for (const auto& init_cand : cswitch_candidates) {
                if (init_cand.is_resumption) {
                    continue;
                }
                if (init_cand.record.payload.cswitch.prev_tid == res_cand.record.tid &&
                    init_cand.record.qpc_timestamp <= res_cand.record.qpc_timestamp &&
                    init_cand.record.pid != 0 &&
                    init_cand.record.qpc_timestamp >= best_init_qpc) {
                    best_init_qpc = init_cand.record.qpc_timestamp;
                    best_preemptor_pid = init_cand.record.pid;
                }
            }
            if (best_preemptor_pid != 0) {
                res_cand.record.payload.cswitch.prev_pid = best_preemptor_pid;
            }
        }
    }

    // Prune initiation candidates whose victim thread resumed later in the snapshot (C2-6)
    if (!cswitch_candidates.empty()) {
        cswitch_candidates.erase(
            std::remove_if(cswitch_candidates.begin(), cswitch_candidates.end(),
                [&](const CSwitchCandidate& cand) {
                    if (cand.is_resumption) {
                        return false;
                    }
                    const uint32_t victim_tid = cand.record.payload.cswitch.prev_tid;
                    const auto it = max_resumption_qpc.find(victim_tid);
                    return (it != max_resumption_qpc.end() && it->second > cand.record.qpc_timestamp);
                }),
            cswitch_candidates.end());
    }

    if (!cswitch_candidates.empty()) {
        auto cswitch_score = [&](const CSwitchCandidate& c) noexcept {
            const double pm = c.record.duration_us / 1000.0;
            double conf = detail::confidence_weighted(
                trigger.target_tid != 0 ? 0.40 : 0.35, 0.0, 1.0,
                0.30, detail::severity_linear(pm, detail::severity::CSWITCH_SCALE_MS),
                0.10, detail::proximity_decay(c.offset_ms, detail::severity::proximity::CSWITCH_WINDOW_MS),
                0.05, detail::core_affinity(c.record.cpu_index, trigger.cpu_index, (trigger.target_tid != 0 ? 0.5 : 0.4)));
            if (c.record.duration_us == 0) {
                conf = std::min(conf, detail::severity::CSWITCH_INITIATION_CAP);
            }
            return conf;
        };
        std::sort(cswitch_candidates.begin(), cswitch_candidates.end(), [&](const CSwitchCandidate& a, const CSwitchCandidate& b) {
            const double sa = cswitch_score(a);
            const double sb = cswitch_score(b);
            if (sa != sb) return sa > sb;
            const bool ca = (a.record.cpu_index == trigger.cpu_index);
            const bool cb = (b.record.cpu_index == trigger.cpu_index);
            if (ca != cb) return ca;
            if (a.record.duration_us != b.record.duration_us) {
                return a.record.duration_us > b.record.duration_us;
            }
            return std::abs(a.offset_ms) < std::abs(b.offset_ms);
        });

        const auto& worst = cswitch_candidates.front();
        const double preempt_ms = worst.record.duration_us / 1000.0;
        const double duration_severity = detail::severity_linear(preempt_ms, detail::severity::CSWITCH_SCALE_MS);
        const double temporal_proximity = detail::proximity_decay(worst.offset_ms, detail::severity::proximity::CSWITCH_WINDOW_MS);
        const double core_match = detail::core_affinity(worst.record.cpu_index, trigger.cpu_index, (trigger.target_tid != 0 ? 0.5 : 0.4));
        double confidence = detail::confidence_weighted(trigger.target_tid != 0 ? 0.40 : 0.35, 0.0, 1.0, 0.30, duration_severity, 0.10, temporal_proximity, 0.05, core_match);
        if (worst.record.duration_us == 0) {
            confidence = std::min(confidence, detail::severity::CSWITCH_INITIATION_CAP);
        }

        Diagnosis diag;
        diag.hypothesis = "context_switch_interference";
        diag.confidence = confidence;
        diag.factors = { duration_severity, core_match, temporal_proximity };

        std::stringstream ss;
        if (trigger.target_tid != 0) {
            if (preempt_ms > 0.0) {
                ss << "Critical thread " << trigger.target_tid << " was involuntarily preempted for "
                   << std::fixed << std::setprecision(1) << preempt_ms << "ms (switched for TID "
                   << (worst.is_resumption ? worst.record.payload.cswitch.prev_tid : worst.record.tid) << ").";
            } else {
                ss << "Critical thread " << trigger.target_tid << " preemption was initiated near the performance anomaly "
                   << "(resumption occurred outside analysis window, switched for TID " << worst.record.tid << ").";
            }
        } else {
            if (preempt_ms > 0.0) {
                ss << "Involuntary thread preemption occurred for "
                   << std::fixed << std::setprecision(1) << preempt_ms << "ms on TID "
                   << worst.record.tid << " (switched from TID " << worst.record.payload.cswitch.prev_tid << ").";
            } else {
                ss << "Involuntary thread preemption initiated near trigger on TID "
                   << worst.record.payload.cswitch.prev_tid << " (switched for TID " << worst.record.tid << ").";
            }
        }
        diag.summary = ss.str();

        for (size_t i = 0; i < std::min(cswitch_candidates.size(), MAX_EVIDENCE_ITEMS); ++i) {
            const auto& cand = cswitch_candidates[i];
            auto ev = base_evidence(cand.record, cand.offset_ms, "CSWITCH");
            ev.driver_module = "ntoskrnl.exe";
            ev.routine_address = "0x0000000000000000";
            ev.secondary_tid = cand.record.payload.cswitch.prev_tid;
            ev.secondary_pid = cand.record.payload.cswitch.prev_pid;
            ev.is_initiation = !cand.is_resumption;
            if (cand.is_resumption) {
                std::stringstream ev_ss;
                ev_ss << "Resumed TID " << cand.record.tid << " after " << std::fixed << std::setprecision(1) 
                      << (cand.record.duration_us / 1000.0) << "ms (prev TID " << cand.record.payload.cswitch.prev_tid;
                if (cand.record.payload.cswitch.prev_pid != 0) {
                    ev_ss << ", PID " << cand.record.payload.cswitch.prev_pid;
                }
                ev_ss << ")";
                ev.extra_info = ev_ss.str();
            } else {
                std::stringstream ev_ss;
                ev_ss << "Preempted TID " << cand.record.payload.cswitch.prev_tid << " for TID " << cand.record.tid;
                if (cand.record.payload.cswitch.prev_pid != 0) {
                    ev_ss << " (prev PID " << cand.record.payload.cswitch.prev_pid << ")";
                }
                ev.extra_info = ev_ss.str();
            }
            diag.evidence.push_back(std::move(ev));
        }

        hypotheses.push_back(std::move(diag));
    } else if (provider_ctx.kernel_cswitch_active && in_gap_preempt_us >= preempt_thresh_us) {
        std::vector<CSwitchCandidate> filtered_ev;
        const uint32_t match_tid = (trigger.target_tid != 0) ? trigger.target_tid : worst_core_tid;
        for (const auto& rec : snapshot) {
            if (static_cast<EventCategory>(rec.category) != EventCategory::CSWITCH) continue;
            if (rec.flags & EventFlags::CSWITCH_VOLUNTARY) continue;
            if (match_tid != 0 && rec.tid != match_tid) continue;
            if (trigger.target_tid == 0 &&
                (rec.cpu_index != trigger.cpu_index ||
                 (trigger.target_pid != 0 && rec.pid != trigger.target_pid))) {
                continue;
            }
            const double offset_ms = (rec.qpc_timestamp >= trigger.trigger_timestamp_qpc)
                ? qpc_delta_to_ms(rec.qpc_timestamp - trigger.trigger_timestamp_qpc, effective_qpc_freq)
                : -qpc_delta_to_ms(trigger.trigger_timestamp_qpc - rec.qpc_timestamp, effective_qpc_freq);
            const double start_offset_ms = offset_ms - (static_cast<double>(rec.duration_us) / 1000.0);
            if (start_offset_ms > corr_post_limit_ms) continue;
            const double clipped_start = std::max(start_offset_ms, preempt_win_start_ms);
            const double clipped_end   = std::min(offset_ms, preempt_win_end_ms);
            if (clipped_end > clipped_start) {
                filtered_ev.push_back({ rec, offset_ms, true });
            }
        }
        std::sort(filtered_ev.begin(), filtered_ev.end(),
            [](const CSwitchCandidate& a, const CSwitchCandidate& b) {
                if (a.record.duration_us != b.record.duration_us) {
                    return a.record.duration_us > b.record.duration_us;
                }
                return std::abs(a.offset_ms) < std::abs(b.offset_ms);
            });

        const double preempt_ms = static_cast<double>(in_gap_preempt_us) / 1000.0;
        const double duration_severity = detail::severity_linear(preempt_ms, detail::severity::CSWITCH_SCALE_MS);
        const double temporal_proximity = filtered_ev.empty()
            ? 0.5
            : detail::proximity_decay(filtered_ev.front().offset_ms, detail::severity::proximity::CSWITCH_WINDOW_MS);
        const double core_match = filtered_ev.empty()
            ? 0.5
            : detail::core_affinity(filtered_ev.front().record.cpu_index, trigger.cpu_index, (trigger.target_tid != 0 ? 0.5 : 0.4));
        const double confidence = detail::confidence_weighted(
            trigger.target_tid != 0 ? 0.40 : 0.35, 0.0, 1.0,
            0.30, duration_severity,
            0.10, temporal_proximity,
            0.05, core_match);

        Diagnosis diag;
        diag.hypothesis = "context_switch_interference";
        diag.confidence = confidence;
        diag.factors = { duration_severity, core_match, temporal_proximity };

        std::stringstream ss;
        if (trigger.target_tid != 0) {
            ss << "Critical thread " << trigger.target_tid
               << " accumulated " << std::fixed << std::setprecision(1) << preempt_ms
               << "ms of involuntary preemption during the stall gap (" << filtered_ev.size()
               << " switch events).";
        } else {
            ss << "Thread TID " << worst_core_tid
               << " accumulated " << std::fixed << std::setprecision(1) << preempt_ms
               << "ms of involuntary preemption on CPU " << static_cast<uint32_t>(trigger.cpu_index)
               << " during the stall gap (" << filtered_ev.size() << " switch events).";
        }
        diag.summary = ss.str();

        for (size_t i = 0; i < std::min(filtered_ev.size(), MAX_EVIDENCE_ITEMS); ++i) {
            const auto& cand = filtered_ev[i];
            auto ev = base_evidence(cand.record, cand.offset_ms, "CSWITCH");
            ev.driver_module = "ntoskrnl.exe";
            ev.routine_address = "0x0000000000000000";
            ev.secondary_tid = cand.record.payload.cswitch.prev_tid;
            ev.secondary_pid = cand.record.payload.cswitch.prev_pid;
            ev.is_initiation = false;
            std::stringstream ev_ss;
            ev_ss << "Resumed TID " << cand.record.tid << " after " << std::fixed << std::setprecision(1)
                  << (cand.record.duration_us / 1000.0) << "ms (prev TID " << cand.record.payload.cswitch.prev_tid;
            if (cand.record.payload.cswitch.prev_pid != 0) {
                ev_ss << ", PID " << cand.record.payload.cswitch.prev_pid;
            }
            ev_ss << ")";
            ev.extra_info = ev_ss.str();
            diag.evidence.push_back(std::move(ev));
        }

        hypotheses.push_back(std::move(diag));
    }

    // 5. GPU-Side Pipeline Stall Hypothesis (evaluates KERNEL flips and DXGI static ceiling / relative spikes when software queues are idle)
    const bool is_gpu_candidate = (trigger.source == TriggerSource::KERNEL_FRAME_STALL) ||
                                  (trigger.source == TriggerSource::DXGI_PRESENT_STUTTER && 
                                   (trigger.reason == TriggerReason::STATIC_THRESHOLD ||
                                    trigger.reason == TriggerReason::RELATIVE_SPIKE));

    constexpr double k = detail::severity::gpu_stall::VETO_DOMINANCE_FACTOR;

    auto dur_dominant_us = [](uint32_t dur_us, uint32_t thresh_us) noexcept {
        return static_cast<double>(dur_us) >= (k * static_cast<double>(thresh_us));
    };
    auto dur_dominant_ms = [](uint32_t dur_us, uint32_t thresh_ms) noexcept {
        return static_cast<double>(dur_us) >= (k * static_cast<double>(thresh_ms) * 1000.0);
    };
    auto size_dominant = [](uint64_t bytes, uint32_t thresh_mb) noexcept {
        return bytes >= static_cast<uint64_t>(k * thresh_mb) * 1024ULL * 1024ULL;
    };

    auto is_target_pid_relevant = [&](uint32_t ev_pid) noexcept {
        return (trigger.target_pid == 0 || ev_pid == trigger.target_pid);
    };

    const bool any_dominant =
        std::any_of(dpc_candidates.begin(), dpc_candidates.end(),
            [&](const DpcCandidate& c) {
                const uint32_t thresh_us =
                    (c.record.category == static_cast<uint16_t>(EventCategory::ISR))
                        ? thresholds_.isr_threshold_us
                        : thresholds_.dpc_threshold_us;
                return dur_dominant_us(c.record.duration_us, thresh_us);
            })
        || std::any_of(mem_physical_candidates.begin(), mem_physical_candidates.end(),
            [&](const MemPhysicalAllocCandidate& c){ return dur_dominant_us(c.record.duration_us, thresholds_.mem_physical_latency_us); })
        || std::any_of(disk_candidates.begin(), disk_candidates.end(),
            [&](const DiskCandidate& c){ return is_target_pid_relevant(c.record.pid) && dur_dominant_ms(c.record.duration_us, thresholds_.disk_threshold_ms); })
        || std::any_of(cswitch_candidates.begin(), cswitch_candidates.end(),
            [&](const CSwitchCandidate& c){ return dur_dominant_ms(c.record.duration_us, thresholds_.cswitch_preempt_ms); })
        || std::any_of(pagefault_candidates.begin(), pagefault_candidates.end(),
            [&](const PageFaultCandidate& c){ return is_target_pid_relevant(c.record.pid) && dur_dominant_ms(c.record.duration_us, thresholds_.pagefault_threshold_ms); })
        || std::any_of(antimalware_candidates.begin(), antimalware_candidates.end(),
            [&](const AntimalwareCandidate& c){ return dur_dominant_ms(c.record.duration_us, thresholds_.antimalware_threshold_ms); })
        || std::any_of(d3d12_candidates.begin(), d3d12_candidates.end(),
            [&](const D3D12PsoCandidate& c){ return is_target_pid_relevant(c.record.pid) && dur_dominant_ms(c.record.duration_us, thresholds_.d3d12_pso_threshold_ms); })
        || std::any_of(vram_candidates.begin(), vram_candidates.end(),
            [&](const VramPagingCandidate& c){ return is_target_pid_relevant(c.record.pid) && size_dominant(c.record.auxiliary_data, thresholds_.vram_demoted_threshold_mb); })
        || std::any_of(mem_alloc_candidates.begin(), mem_alloc_candidates.end(),
            [&](const MemVirtualAllocCandidate& c){ return is_target_pid_relevant(c.record.pid) && size_dominant(c.record.auxiliary_data, thresholds_.mem_alloc_threshold_mb); })
        || std::any_of(mem_trim_candidates.begin(), mem_trim_candidates.end(),
            [&](const MemTrimCandidate& c){ return is_target_pid_relevant(c.record.pid) && size_dominant(c.record.auxiliary_data, thresholds_.mem_trim_threshold_mb); })
        || std::any_of(dwm_candidates.begin(), dwm_candidates.end(),
            [&](const DwmCandidate& c) {
                const double ref_vb_ms = detail::resolve_dwm_record_vblank_ms(c.record, report.hardware_vblank_ms);
                const uint32_t missed = detail::resolve_dwm_record_missed_vblanks(c.record, ref_vb_ms);
                const double dur_ms = static_cast<double>(c.record.duration_us) / 1000.0;
                const bool dominant = (missed >= 2) || (dur_ms >= k * ref_vb_ms);
                const bool adjacent = (c.offset_ms >= -(trigger.duration_ms + ref_vb_ms)) && (c.offset_ms <= ref_vb_ms);
                return dominant && adjacent;
            })
        || thermal.detected;

    if (is_gpu_candidate && 
        provider_ctx.kernel_dpc_active &&
        no_cumulative_preemption &&
        !any_dominant) {
        Diagnosis diag;
        diag.hypothesis = "gpu_pipeline_stall";

        const double raw_conf = detail::severity::gpu_stall::CONFIDENCE_BASE + 
            std::min(trigger.duration_ms / detail::severity::gpu_stall::DURATION_DIVISOR_MS, detail::severity::gpu_stall::CONFIDENCE_BONUS_CAP);
        const bool is_dxgi_relative_spike =
            (trigger.source == TriggerSource::DXGI_PRESENT_STUTTER &&
             trigger.reason == TriggerReason::RELATIVE_SPIKE);
        const double base_conf = is_dxgi_relative_spike
            ? (raw_conf * detail::severity::gpu_stall::DXGI_RELATIVE_PENALTY)
            : raw_conf;
        const double coverage = software_coverage(provider_ctx, report.provider_tier);
        diag.confidence = std::clamp(
            base_conf * (0.5 + 0.5 * coverage),
            detail::severity::gpu_stall::MIN_CONFIDENCE,
            detail::severity::gpu_stall::MAX_CONFIDENCE);
        diag.factors = { std::min(trigger.duration_ms / detail::severity::gpu_stall::FACTOR_DURATION_DIVISOR_MS, 1.0), 0.5, 1.0 };

        std::stringstream ss;
        ss << "Display frame delivery stall detected via ";
        if (trigger.source == TriggerSource::KERNEL_FRAME_STALL) {
            ss << "kernel DxgKrnl Flip delta (" << std::fixed << std::setprecision(1) << trigger.duration_ms << "ms";
            if (trigger.reason == TriggerReason::RELATIVE_SPIKE && trigger.spike_ratio > 0.0) {
                ss << ", " << std::setprecision(1) << trigger.spike_ratio << "x spike";
            }
        } else if (trigger.reason == TriggerReason::RELATIVE_SPIKE) {
            ss << "DXGI Present relative spike (" << std::fixed << std::setprecision(1) << trigger.duration_ms << "ms, "
               << std::setprecision(1) << trigger.spike_ratio << "x spike";
        } else {
            ss << "DXGI Present execution latency (" << std::fixed << std::setprecision(1) << trigger.duration_ms << "ms";
        }

        if (trigger.baseline_fps > 0.0 && trigger.reason != TriggerReason::RELATIVE_SPIKE) {
            ss << ", " << std::setprecision(1) << trigger.spike_ratio << "x spike from "
               << trigger.baseline_fps << " FPS / " << trigger.baseline_avg_ms << "ms baseline";
        } else if (trigger.baseline_fps > 0.0 && trigger.reason == TriggerReason::RELATIVE_SPIKE) {
            ss << " from " << trigger.baseline_fps << " FPS / " << trigger.baseline_avg_ms << "ms baseline";
        }
        ss << "). " << software_ruling_out_clause(provider_ctx) << " "
           << "Suspected GPU-side pipeline stall or benign pacing gap (shader compilation, rasterization bottleneck, frame-mode transition, or idle/event-driven presentation; in games using it, DirectStorage decompression can also contend).";
        diag.summary = ss.str();

        EvidenceItem ev;
        ev.event_type = "GPU_PIPELINE_STALL";
        ev.duration_us = saturating_double_to_u32(trigger.duration_ms * 1000.0);
        ev.cpu_core = trigger.cpu_index;
        ev.offset_from_trigger_ms = 0.0;
        ev.pid = trigger.target_pid;
        ev.extra_info = "Common non-fault causes include idle/event-driven presentation, window focus/mode transitions, or shader compilation. Only if this target is a game that ships GPU DirectStorage (dstorage.dll / dstoragecore.dll), compute decompression shaders can share execution queues with rendering; if permitted by the game build/anti-cheat, temporarily renaming those DLLs can isolate it.";
        diag.evidence.push_back(std::move(ev));

        hypotheses.push_back(std::move(diag));
    }

    // 6. DWM Compositor Stall Hypothesis (when triggered via DWM_GLITCH or when DWM glitch events present)
    if (trigger.source == TriggerSource::DWM_GLITCH || !dwm_candidates.empty()) {
        const double fallback_vb_ms = (report.hardware_vblank_ms > 0.0) ? report.hardware_vblank_ms : DEFAULT_60HZ_VBLANK_MS;
        auto dwm_score = [&](const DwmCandidate& c) noexcept {
            const double vb_ms = detail::resolve_dwm_record_vblank_ms(c.record, fallback_vb_ms);
            const double dur_sev = detail::severity_linear(c.record.duration_us / 1000.0, detail::severity::DWM_REF_VBLANK_MULTIPLIER * vb_ms);
            const double prox = detail::proximity_decay(c.offset_ms, detail::severity::proximity::GENERAL_WINDOW_MS);
            return std::clamp(0.35 + 0.25 * dur_sev + 0.15 * prox, 0.35, 0.75);
        };
        std::sort(dwm_candidates.begin(), dwm_candidates.end(), [&](const DwmCandidate& a, const DwmCandidate& b) {
            const double sa = dwm_score(a);
            const double sb = dwm_score(b);
            if (sa != sb) return sa > sb;
            if (a.record.duration_us != b.record.duration_us) return a.record.duration_us > b.record.duration_us;
            return std::abs(a.offset_ms) < std::abs(b.offset_ms);
        });

        double effective_dur_ms = trigger.duration_ms;
        double ref_vblank_ms = (report.hardware_vblank_ms > 0.0) ? report.hardware_vblank_ms : DEFAULT_60HZ_VBLANK_MS;
        double dwm_offset_ms = 0.0;
        if (trigger.source == TriggerSource::DWM_GLITCH) {
            // Prefer the triggering event's own display vblank (set by on_dwm_glitch from qpcPeriod/qpcFrequency)
            // so mixed-refresh multi-monitor glitches are never scored against another display's vblank.
            if (std::isfinite(trigger.baseline_avg_ms) &&
                trigger.baseline_avg_ms >= 0.5 && trigger.baseline_avg_ms <= 100.0) {
                ref_vblank_ms = trigger.baseline_avg_ms;
            } else if (!dwm_candidates.empty()) {
                ref_vblank_ms = detail::resolve_dwm_record_vblank_ms(dwm_candidates.front().record, ref_vblank_ms);
            }
        } else if (!dwm_candidates.empty()) {
            const auto& worst = dwm_candidates.front();
            effective_dur_ms = worst.record.duration_us / 1000.0;
            dwm_offset_ms = worst.offset_ms;
            ref_vblank_ms = detail::resolve_dwm_record_vblank_ms(worst.record, ref_vblank_ms);
        }

        const double duration_severity = detail::severity_linear(effective_dur_ms, detail::severity::DWM_REF_VBLANK_MULTIPLIER * ref_vblank_ms);
        const double temporal_proximity = detail::proximity_decay(dwm_offset_ms, detail::severity::proximity::GENERAL_WINDOW_MS);
        // Evaluates to the exact calibrated 0.50 + 0.25 * duration_severity at offset_ms == 0.0.
        const double confidence = std::clamp(0.35 + 0.25 * duration_severity + 0.15 * temporal_proximity, 0.35, 0.75);

        Diagnosis diag;
        diag.hypothesis = "dwm_compositor_stall";
        diag.confidence = confidence;
        diag.factors = { duration_severity, 0.0, temporal_proximity };

        std::stringstream ss;
        ss << "Desktop Window Manager (DWM) compositor frame drop detected ("
           << std::fixed << std::setprecision(1) << effective_dur_ms << "ms). ";
        if (trigger.source == TriggerSource::DWM_GLITCH && trigger.glitch_count > 0) {
            ss << "Compositor missed " << trigger.glitch_count << " vertical sync interval(s).";
        } else if (!dwm_candidates.empty()) {
            ss << "Compositor recorded " << dwm_candidates.size() << " composition glitch event(s) during the analysis window.";
        } else {
            ss << "Composition scheduling hitch occurred on the desktop window manager.";
        }
        diag.summary = ss.str();

        for (size_t i = 0; i < std::min(dwm_candidates.size(), MAX_EVIDENCE_ITEMS); ++i) {
            const auto& cand = dwm_candidates[i];
            auto ev = base_evidence(cand.record, cand.offset_ms, "DWM_GLITCH");
            ev.driver_module = "dwm.exe / dwmcore.dll";
            ev.routine_address = "0x0000000000000000";
            const double cand_ref_vb_ms = detail::resolve_dwm_record_vblank_ms(cand.record, report.hardware_vblank_ms);
            const uint32_t mv = detail::resolve_dwm_record_missed_vblanks(cand.record, cand_ref_vb_ms);
            ev.extra_info = "Missed vblanks: " + std::to_string(mv);
            diag.evidence.push_back(std::move(ev));
        }

        hypotheses.push_back(std::move(diag));
    }

    // 7. Page Fault Stall Hypothesis
    if (!pagefault_candidates.empty()) {
        auto pf_score = [&](const PageFaultCandidate& c) noexcept {
            const double lat = c.record.duration_us / 1000.0;
            return detail::confidence_weighted(
                0.40, 0.0, 0.90,
                0.30, detail::severity_linear(lat, detail::severity::PAGE_FAULT_SCALE_MS),
                0.20, detail::target_pid_affinity(c.record.pid, trigger.target_pid, 0.5, 0.0),
                0.10, detail::proximity_decay(c.offset_ms, detail::severity::proximity::GENERAL_WINDOW_MS));
        };
        std::sort(pagefault_candidates.begin(), pagefault_candidates.end(),
            [&](const PageFaultCandidate& a, const PageFaultCandidate& b) {
                const double sa = pf_score(a);
                const double sb = pf_score(b);
                if (sa != sb) return sa > sb;
                const bool pa = (trigger.target_pid != 0 && a.record.pid == trigger.target_pid);
                const bool pb = (trigger.target_pid != 0 && b.record.pid == trigger.target_pid);
                if (pa != pb) return pa;
                if (a.record.duration_us != b.record.duration_us) return a.record.duration_us > b.record.duration_us;
                return std::abs(a.offset_ms) < std::abs(b.offset_ms);
            });

        const auto& worst = pagefault_candidates.front();
        const double lat_ms = worst.record.duration_us / 1000.0;
        const double duration_severity = detail::severity_linear(lat_ms, detail::severity::PAGE_FAULT_SCALE_MS);
        const double is_target_proc = detail::target_pid_affinity(worst.record.pid, trigger.target_pid, 0.5, 0.0);
        const double temporal_proximity = detail::proximity_decay(worst.offset_ms, detail::severity::proximity::GENERAL_WINDOW_MS);

        double confidence = detail::confidence_weighted(0.40, 0.0, 0.90, 0.30, duration_severity, 0.20, is_target_proc, 0.10, temporal_proximity);
        if (trigger.target_pid != 0 && worst.record.pid != trigger.target_pid && worst.record.pid != 0) {
            confidence = std::min(confidence, detail::severity::EXTERNAL_PID_SECONDARY_CONFIDENCE_CAP);
        }

        Diagnosis diag;
        diag.hypothesis = "page_fault_stall";
        diag.confidence = confidence;
        diag.factors = { duration_severity, is_target_proc, temporal_proximity };

        std::stringstream ss;
        ss << "Hard page fault stalled thread " << worst.record.tid << " for "
           << std::fixed << std::setprecision(1) << lat_ms << "ms reading "
           << worst.record.auxiliary_data << " bytes from disk. "
           << "Working set pressure or memory-mapped file I/O forced a synchronous disk read.";
        diag.summary = ss.str();

        for (size_t i = 0; i < std::min(pagefault_candidates.size(), MAX_EVIDENCE_ITEMS); ++i) {
            const auto& cand = pagefault_candidates[i];
            auto ev = base_evidence(cand.record, cand.offset_ms, "PAGE_FAULT");
            ev.driver_module = "ntoskrnl.exe / mm";
            ev.routine_address = format_hex_address(cand.record.payload.file_key);
            ev.extra_info = std::to_string(cand.record.auxiliary_data) + " bytes (hard fault)";
            diag.evidence.push_back(std::move(ev));
        }
        hypotheses.push_back(std::move(diag));
    }

    // 8. Thermal Throttle Hypothesis
    if (thermal.detected) {
        const double cap_severity = detail::severity_linear(static_cast<double>(thermal.cap_seconds), detail::severity::THERMAL_THROTTLE_SCALE_S);
        const double temporal_proximity = detail::proximity_decay(thermal.worst_offset_ms, detail::severity::proximity::GENERAL_WINDOW_MS);
        const double confidence = detail::confidence_weighted(0.30, 0.30, 0.80, 0.25, cap_severity, 0.20, temporal_proximity);
        Diagnosis diag;
        diag.hypothesis = "thermal_throttle";
        diag.confidence = confidence;
        diag.factors = { cap_severity, 0.0, temporal_proximity };

        std::stringstream ss;
        ss << "CPU core " << thermal.core << " was firmware-throttled for "
           << thermal.cap_seconds << " seconds during the capture window. "
           << "Thermal or power budget constraints reduced processor speed, causing increased frame times.";
        diag.summary = ss.str();

        auto ev = base_evidence(thermal.worst_record, thermal.worst_offset_ms, "THERMAL_THROTTLE");
        ev.driver_module = "ntoskrnl.exe";
        ev.routine_address = "0x0000000000000000";
        ev.extra_info = "Core " + std::to_string(thermal.core) + " throttled for " + std::to_string(thermal.cap_seconds) + "s";
        diag.evidence.push_back(std::move(ev));

        hypotheses.push_back(std::move(diag));
    }

    // 9. Antimalware Interference Hypothesis
    if (!antimalware_candidates.empty()) {
        const double scan_count_factor = detail::severity_linear(static_cast<double>(antimalware_candidates.size()), detail::severity::DEFENDER_SCAN_COUNT);
        auto am_score = [&](const AntimalwareCandidate& c) noexcept {
            const double lat = c.record.duration_us / 1000.0;
            return detail::confidence_weighted(
                0.35, 0.0, 0.85,
                0.25, detail::severity_linear(lat, detail::severity::DEFENDER_DURATION_MS),
                0.15, scan_count_factor,
                0.10, detail::proximity_decay(c.offset_ms, detail::severity::proximity::GENERAL_WINDOW_MS));
        };
        std::sort(antimalware_candidates.begin(), antimalware_candidates.end(),
            [&](const AntimalwareCandidate& a, const AntimalwareCandidate& b) {
                const double sa = am_score(a);
                const double sb = am_score(b);
                if (sa != sb) return sa > sb;
                if (a.record.duration_us != b.record.duration_us) return a.record.duration_us > b.record.duration_us;
                return std::abs(a.offset_ms) < std::abs(b.offset_ms);
            });

        const auto& worst = antimalware_candidates.front();
        const double lat_ms = worst.record.duration_us / 1000.0;
        const double duration_severity = detail::severity_linear(lat_ms, detail::severity::DEFENDER_DURATION_MS);
        const double temporal_proximity = detail::proximity_decay(worst.offset_ms, detail::severity::proximity::GENERAL_WINDOW_MS);

        const double confidence = detail::confidence_weighted(0.35, 0.0, 0.85, 0.25, duration_severity, 0.15, scan_count_factor, 0.10, temporal_proximity);

        Diagnosis diag;
        diag.hypothesis = "antimalware_interference";
        diag.confidence = confidence;
        diag.factors = { duration_severity, scan_count_factor, temporal_proximity };

        std::stringstream ss;
        ss << "Windows Defender real-time protection performed "
           << antimalware_candidates.size() << " scan(s) during the trigger window (longest: "
           << std::fixed << std::setprecision(1) << lat_ms << "ms). "
           << "Minifilter interception may have blocked game file I/O. "
           << "Consider adding game directory to Defender exclusions.";
        diag.summary = ss.str();

        for (size_t i = 0; i < std::min(antimalware_candidates.size(), MAX_EVIDENCE_ITEMS); ++i) {
            const auto& cand = antimalware_candidates[i];
            auto ev = base_evidence(cand.record, cand.offset_ms, "ANTIMALWARE_SCAN");
            ev.driver_module = "MsMpEng.exe / WdFilter.sys";
            ev.routine_address = "0x0000000000000000";
            ev.extra_info = "Real-time scan (" + std::to_string(cand.record.duration_us / 1000) + "ms)";
            if (path_resolver_ != nullptr && cand.record.payload.payload_u64 != 0) {
                wchar_t path_buf[260]{};
                if (path_resolver_->resolve(cand.record.payload.payload_u64, cand.record.qpc_timestamp, path_buf)) {
                    const std::string utf8_path = utf16_to_utf8(path_buf);
                    if (!utf8_path.empty()) {
                        ev.extra_info += " - \"";
                        ev.extra_info += utf8_path;
                        ev.extra_info += "\"";
                    }
                }
            }
            diag.evidence.push_back(std::move(ev));
        }
        hypotheses.push_back(std::move(diag));
    }

    // 10. Direct3D 12 Pipeline State Object (PSO) & Shader Compilation Stall Hypothesis
    if (!d3d12_candidates.empty()) {
        auto pso_score = [&](const D3D12PsoCandidate& c) noexcept {
            const double lat = c.record.duration_us / 1000.0;
            const double thr_aff = (trigger.target_tid != 0 && trigger.target_tid == c.record.tid) ? 1.0
                                 : (trigger.target_pid != 0 && trigger.target_pid == c.record.pid ? 0.8 : (trigger.target_pid == 0 ? 0.5 : 0.1));
            return detail::confidence_weighted(
                0.40, 0.0, 0.95,
                0.35, detail::severity_linear(lat, detail::severity::PSO_STALL_SCALE_MS),
                0.15, thr_aff,
                0.10, detail::proximity_decay(c.offset_ms, detail::severity::proximity::GENERAL_WINDOW_MS));
        };
        std::sort(d3d12_candidates.begin(), d3d12_candidates.end(),
            [&](const D3D12PsoCandidate& a, const D3D12PsoCandidate& b) {
                const double sa = pso_score(a);
                const double sb = pso_score(b);
                if (sa != sb) return sa > sb;
                const bool pa = (trigger.target_pid != 0 && a.record.pid == trigger.target_pid);
                const bool pb = (trigger.target_pid != 0 && b.record.pid == trigger.target_pid);
                if (pa != pb) return pa;
                if (a.record.duration_us != b.record.duration_us) return a.record.duration_us > b.record.duration_us;
                return std::abs(a.offset_ms) < std::abs(b.offset_ms);
            });

        const auto& worst = d3d12_candidates.front();
        const double lat_ms = worst.record.duration_us / 1000.0;
        const double duration_severity = detail::severity_linear(lat_ms, detail::severity::PSO_STALL_SCALE_MS);
        const double is_target_thread = (trigger.target_tid != 0 && trigger.target_tid == worst.record.tid) ? 1.0
                                      : (trigger.target_pid != 0 && trigger.target_pid == worst.record.pid ? 0.8 : (trigger.target_pid == 0 ? 0.5 : 0.1));
        const double temporal_proximity = detail::proximity_decay(worst.offset_ms, detail::severity::proximity::GENERAL_WINDOW_MS);

        const double confidence = detail::confidence_weighted(0.40, 0.0, 0.95, 0.35, duration_severity, 0.15, is_target_thread, 0.10, temporal_proximity);

        Diagnosis diag;
        diag.hypothesis = "d3d12_shader_pso_compilation_stall";
        diag.confidence = confidence;
        diag.factors = { duration_severity, is_target_thread, temporal_proximity };

        std::stringstream ss;
        ss << "Direct3D 12 Pipeline State Object (PSO) or shader compilation stall detected taking "
           << std::fixed << std::setprecision(1) << lat_ms << "ms on TID " << worst.record.tid
           << " (offset: " << std::showpos << worst.offset_ms << "ms).";
        diag.summary = ss.str();

        for (size_t i = 0; i < std::min(d3d12_candidates.size(), MAX_EVIDENCE_ITEMS); ++i) {
            const auto& cand = d3d12_candidates[i];
            auto ev = base_evidence(cand.record, cand.offset_ms, "D3D12_PSO");
            ev.driver_module = "d3d12.dll";
            ev.routine_address = format_hex_address(cand.record.auxiliary_data);
            ev.extra_info = ((cand.record.flags & EventFlags::D3D12_COMPUTE_PSO) ? "Compute/DXR State Object (" : "Graphics PSO (") +
                            std::to_string(cand.record.duration_us / 1000) + "ms)";
            diag.evidence.push_back(std::move(ev));
        }
        hypotheses.push_back(std::move(diag));
    }

    // 11. Evaluate GPU VRAM Exhaustion & PCIe Paging Stall Hypothesis
    if (provider_ctx.user_vram_paging_active && !vram_candidates.empty()) {
        auto vram_score = [&](const VramPagingCandidate& c) noexcept {
            const double demoted_mb = c.record.auxiliary_data / (1024.0 * 1024.0);
            return detail::confidence_weighted(
                detail::severity::VRAM_BASE_CONFIDENCE, 0.0, 0.95,
                0.35, detail::severity_linear(demoted_mb, detail::severity::VRAM_OVERCOMMIT_SCALE_MB),
                0.35, detail::target_pid_affinity(c.record.pid, trigger.target_pid, 0.6, 0.0),
                0.15, detail::proximity_decay(c.offset_ms, detail::severity::proximity::VRAM_WINDOW_MS));
        };
        std::sort(vram_candidates.begin(), vram_candidates.end(), [&](const VramPagingCandidate& a, const VramPagingCandidate& b) {
            const double sa = vram_score(a);
            const double sb = vram_score(b);
            if (sa != sb) return sa > sb;
            const bool pa = (trigger.target_pid != 0 && a.record.pid == trigger.target_pid);
            const bool pb = (trigger.target_pid != 0 && b.record.pid == trigger.target_pid);
            if (pa != pb) return pa;
            if (a.record.auxiliary_data != b.record.auxiliary_data) return a.record.auxiliary_data > b.record.auxiliary_data;
            return std::abs(a.offset_ms) < std::abs(b.offset_ms);
        });

        const auto& worst = vram_candidates.front();
        const double max_demoted_mb = worst.record.auxiliary_data / (1024.0 * 1024.0);
        const double duration_severity = detail::severity_linear(max_demoted_mb, detail::severity::VRAM_OVERCOMMIT_SCALE_MB);
        const double is_target_proc = detail::target_pid_affinity(worst.record.pid, trigger.target_pid, 0.6, 0.0);
        const double temporal_proximity = detail::proximity_decay(worst.offset_ms, detail::severity::proximity::VRAM_WINDOW_MS);

        // Base score is 0.15; reaches >= 0.30 only with meaningful target attribution or severe demotion
        const double confidence = detail::confidence_weighted(detail::severity::VRAM_BASE_CONFIDENCE, 0.0, 0.95, 0.35, duration_severity, 0.35, is_target_proc, 0.15, temporal_proximity);

        Diagnosis diag;
        diag.hypothesis = "vram_exhaustion_paging_stall";
        diag.confidence = confidence;
        diag.factors = { duration_severity, is_target_proc, temporal_proximity };

        std::stringstream ss;
        ss << "GPU VRAM exhaustion and PCIe paging thrashing detected for PID " << worst.record.pid
           << " (demoted/evicted commitment: " << std::fixed << std::setprecision(1) << max_demoted_mb << " MB). "
           << "Local video memory budget exceeded, forcing driver to page allocations over PCIe bus during frame delivery.";
        diag.summary = ss.str();

        for (size_t i = 0; i < std::min(vram_candidates.size(), MAX_EVIDENCE_ITEMS); ++i) {
            const auto& cand = vram_candidates[i];
            auto ev = base_evidence(cand.record, cand.offset_ms, "VRAM_PAGING");
            ev.driver_module = "dxgkrnl.sys / dxgmms2.sys";
            ev.routine_address = "0x0000000000000000";

            const double mb = cand.record.auxiliary_data / (1024.0 * 1024.0);
            std::stringstream ev_ss;
            if (cand.record.flags & EventFlags::VRAM_DEMOTED_COMMITMENT) {
                ev_ss << "Demoted to System RAM: " << std::fixed << std::setprecision(1) << mb << " MB";
            } else if (cand.record.flags & EventFlags::VRAM_USAGE_OVER_BUDGET) {
                ev_ss << "Non-Local Aperture Usage: " << std::fixed << std::setprecision(1) << mb << " MB";
            } else {
                ev_ss << "PCIe Paging Transfer: " << std::fixed << std::setprecision(1) << mb << " MB";
            }
            ev.extra_info = ev_ss.str();
            diag.evidence.push_back(std::move(ev));
        }
        hypotheses.push_back(std::move(diag));
    }

    // 12. Evaluate VirtualAlloc Allocation Stall Hypothesis
    if (provider_ctx.kernel_pagefault_active && !mem_alloc_candidates.empty()) {
        auto alloc_score = [&](const MemVirtualAllocCandidate& c) noexcept {
            const double mb = c.record.auxiliary_data / (1024.0 * 1024.0);
            return detail::confidence_weighted(
                0.45, 0.0, 0.95,
                0.30, detail::severity_linear(mb, detail::severity::VIRTUAL_ALLOC_SCALE_MB),
                0.15, detail::target_pid_affinity(c.record.pid, trigger.target_pid, 0.6, 0.0),
                0.10, detail::proximity_decay(c.offset_ms, detail::severity::proximity::GENERAL_WINDOW_MS));
        };
        std::sort(mem_alloc_candidates.begin(), mem_alloc_candidates.end(), [&](const MemVirtualAllocCandidate& a, const MemVirtualAllocCandidate& b) {
            const double sa = alloc_score(a);
            const double sb = alloc_score(b);
            if (sa != sb) return sa > sb;
            const bool pa = (trigger.target_pid != 0 && a.record.pid == trigger.target_pid);
            const bool pb = (trigger.target_pid != 0 && b.record.pid == trigger.target_pid);
            if (pa != pb) return pa;
            if (a.record.auxiliary_data != b.record.auxiliary_data) return a.record.auxiliary_data > b.record.auxiliary_data;
            return std::abs(a.offset_ms) < std::abs(b.offset_ms);
        });

        const auto& worst = mem_alloc_candidates.front();
        const double alloc_mb = worst.record.auxiliary_data / (1024.0 * 1024.0);
        const double size_severity = detail::severity_linear(alloc_mb, detail::severity::VIRTUAL_ALLOC_SCALE_MB);
        const double is_target_proc = detail::target_pid_affinity(worst.record.pid, trigger.target_pid, 0.6, 0.0);
        const double temporal_proximity = detail::proximity_decay(worst.offset_ms, detail::severity::proximity::GENERAL_WINDOW_MS);

        double confidence = detail::confidence_weighted(0.45, 0.0, 0.95, 0.30, size_severity, 0.15, is_target_proc, 0.10, temporal_proximity);
        if (trigger.target_pid != 0 && worst.record.pid != trigger.target_pid && worst.record.pid != 0) {
            confidence = std::min(confidence, detail::severity::EXTERNAL_PID_SECONDARY_CONFIDENCE_CAP);
        }

        Diagnosis diag;
        diag.hypothesis = "virtual_memory_allocation_stall";
        diag.confidence = confidence;
        diag.factors = { size_severity, is_target_proc, temporal_proximity };

        std::stringstream ss;
        ss << "Synchronous virtual memory allocation stall detected for PID " << worst.record.pid
           << " committing " << std::fixed << std::setprecision(1) << alloc_mb << " MB of virtual address space "
           << "near frame delivery (offset: " << std::showpos << worst.offset_ms << "ms).";
        diag.summary = ss.str();

        for (size_t i = 0; i < std::min(mem_alloc_candidates.size(), MAX_EVIDENCE_ITEMS); ++i) {
            const auto& cand = mem_alloc_candidates[i];
            auto ev = base_evidence(cand.record, cand.offset_ms, "MEM_VIRTUAL_ALLOC");
            ev.driver_module = "ntoskrnl.exe";
            ev.routine_address = format_hex_address(cand.record.payload.routine_addr);
            const double mb = cand.record.auxiliary_data / (1024.0 * 1024.0);
            ev.extra_info = "Committed " + std::to_string(static_cast<uint64_t>(mb)) + " MB (Base " + format_hex_address(cand.record.payload.routine_addr) + ")";
            diag.evidence.push_back(std::move(ev));
        }
        hypotheses.push_back(std::move(diag));
    }

    // 13. Evaluate OS Working Set Low-Memory Trim Stall Hypothesis
    if (provider_ctx.kernel_memory_active && !mem_trim_candidates.empty()) {
        auto trim_score = [&](const MemTrimCandidate& c) noexcept {
            const double mb = c.record.auxiliary_data / (1024.0 * 1024.0);
            const double dur_f = (c.record.duration_us > 0) ? detail::severity_linear(c.record.duration_us, detail::severity::PHYS_MEM_DURATION_US) : 0.5;
            return detail::confidence_weighted(
                0.40, 0.0, 0.95,
                0.25, detail::severity_linear(mb, detail::severity::WORKING_SET_TRIM_SCALE_MB),
                0.15, dur_f,
                0.10, detail::target_pid_affinity(c.record.pid, trigger.target_pid, 0.6, 0.0),
                0.10, detail::proximity_decay(c.offset_ms, detail::severity::proximity::GENERAL_WINDOW_MS));
        };
        std::sort(mem_trim_candidates.begin(), mem_trim_candidates.end(), [&](const MemTrimCandidate& a, const MemTrimCandidate& b) {
            const double sa = trim_score(a);
            const double sb = trim_score(b);
            if (sa != sb) return sa > sb;
            const bool pa = (trigger.target_pid != 0 && a.record.pid == trigger.target_pid);
            const bool pb = (trigger.target_pid != 0 && b.record.pid == trigger.target_pid);
            if (pa != pb) return pa;
            if (a.record.auxiliary_data != b.record.auxiliary_data) return a.record.auxiliary_data > b.record.auxiliary_data;
            return std::abs(a.offset_ms) < std::abs(b.offset_ms);
        });

        const auto& worst = mem_trim_candidates.front();
        const double trim_mb = worst.record.auxiliary_data / (1024.0 * 1024.0);
        const double trim_severity = detail::severity_linear(trim_mb, detail::severity::WORKING_SET_TRIM_SCALE_MB);
        const double duration_factor = (worst.record.duration_us > 0) ? detail::severity_linear(worst.record.duration_us, detail::severity::PHYS_MEM_DURATION_US) : 0.5;
        const double is_target_proc = detail::target_pid_affinity(worst.record.pid, trigger.target_pid, 0.6, 0.0);
        const double temporal_proximity = detail::proximity_decay(worst.offset_ms, detail::severity::proximity::GENERAL_WINDOW_MS);

        double confidence = detail::confidence_weighted(0.40, 0.0, 0.95, 0.25, trim_severity, 0.15, duration_factor, 0.10, is_target_proc, 0.10, temporal_proximity);
        if (trigger.target_pid != 0 && worst.record.pid != trigger.target_pid && worst.record.pid != 0) {
            confidence = std::min(confidence, detail::severity::EXTERNAL_PID_SECONDARY_CONFIDENCE_CAP);
        }

        Diagnosis diag;
        diag.hypothesis = "low_memory_working_set_trim_stall";
        diag.confidence = confidence;
        diag.factors = { trim_severity, is_target_proc, temporal_proximity };

        std::stringstream ss;
        ss << "OS working set trim and memory out-swap detected under system memory pressure for PID " << worst.record.pid
           << " (trimmed " << std::fixed << std::setprecision(1) << trim_mb << " MB";
        if (worst.record.duration_us > 0) {
            ss << " taking " << (worst.record.duration_us / 1000.0) << "ms";
        }
        ss << "). Subsequent page touches will cause hard page fault stalls.";
        diag.summary = ss.str();

        for (size_t i = 0; i < std::min(mem_trim_candidates.size(), MAX_EVIDENCE_ITEMS); ++i) {
            const auto& cand = mem_trim_candidates[i];
            auto ev = base_evidence(cand.record, cand.offset_ms, "MEM_WORKING_SET_TRIM");
            ev.driver_module = "ntoskrnl.exe";
            ev.routine_address = "0x0000000000000000";
            const double mb = cand.record.auxiliary_data / (1024.0 * 1024.0);
            std::stringstream ev_ss;
            ev_ss << "Trimmed " << std::fixed << std::setprecision(1) << mb << " MB";
            if (cand.record.duration_us > 0) {
                ev_ss << " (" << (cand.record.duration_us / 1000.0) << "ms)";
            }
            ev.extra_info = ev_ss.str();
            diag.evidence.push_back(std::move(ev));
        }
        hypotheses.push_back(std::move(diag));
    }

    // 14. Evaluate Contiguous Physical Memory & MDL Driver Allocation Latency Hypothesis
    if (provider_ctx.kernel_memory_active && !mem_physical_candidates.empty()) {
        auto phys_score = [&](const MemPhysicalAllocCandidate& c) noexcept {
            const double mb = c.record.auxiliary_data / (1024.0 * 1024.0);
            return detail::confidence_weighted(
                0.40, 0.0, 0.95,
                0.35, detail::severity_linear(c.record.duration_us, detail::severity::PHYS_MEM_DURATION_US),
                0.15, detail::severity_linear(mb, detail::severity::PHYS_MEM_SIZE_MB),
                0.10, detail::proximity_decay(c.offset_ms, detail::severity::proximity::GENERAL_WINDOW_MS));
        };
        std::sort(mem_physical_candidates.begin(), mem_physical_candidates.end(), [&](const MemPhysicalAllocCandidate& a, const MemPhysicalAllocCandidate& b) {
            const double sa = phys_score(a);
            const double sb = phys_score(b);
            if (sa != sb) return sa > sb;
            if (a.record.duration_us != b.record.duration_us) return a.record.duration_us > b.record.duration_us;
            return std::abs(a.offset_ms) < std::abs(b.offset_ms);
        });

        const auto& worst = mem_physical_candidates.front();
        const double lat_ms = worst.record.duration_us / 1000.0;
        const double alloc_mb = worst.record.auxiliary_data / (1024.0 * 1024.0);
        const double latency_severity = detail::severity_linear(worst.record.duration_us, detail::severity::PHYS_MEM_DURATION_US);
        const double size_factor = detail::severity_linear(alloc_mb, detail::severity::PHYS_MEM_SIZE_MB);
        const double temporal_proximity = detail::proximity_decay(worst.offset_ms, detail::severity::proximity::GENERAL_WINDOW_MS);

        const double confidence = detail::confidence_weighted(0.40, 0.0, 0.95, 0.35, latency_severity, 0.15, size_factor, 0.10, temporal_proximity);

        Diagnosis diag;
        diag.hypothesis = "physical_memory_allocation_latency";
        diag.confidence = confidence;
        diag.factors = { latency_severity, size_factor, temporal_proximity };

        std::stringstream ss;
        ss << "Kernel contiguous physical memory or MDL allocation stalled execution for "
           << std::fixed << std::setprecision(2) << lat_ms << "ms (allocated "
           << std::setprecision(1) << alloc_mb << " MB).";
        diag.summary = ss.str();

        for (size_t i = 0; i < std::min(mem_physical_candidates.size(), MAX_EVIDENCE_ITEMS); ++i) {
            const auto& cand = mem_physical_candidates[i];
            auto ev = base_evidence(cand.record, cand.offset_ms, "MEM_PHYSICAL_ALLOC");
            ev.driver_module = "ntoskrnl.exe";
            ev.routine_address = "0x0000000000000000";
            const double mb = cand.record.auxiliary_data / (1024.0 * 1024.0);
            ev.extra_info = "Physical alloc: " + std::to_string(cand.record.duration_us / 1000) + "ms (" + std::to_string(static_cast<uint64_t>(mb)) + " MB)";
            diag.evidence.push_back(std::move(ev));
        }
        hypotheses.push_back(std::move(diag));
    }

    // 15. Evaluate Presentation Frame Pacing Judder Hypothesis
    if (trigger.source == TriggerSource::FRAME_PACING_JUDDER || trigger.reason == TriggerReason::CADENCE_JUDDER) {
        Diagnosis diag;
        diag.hypothesis = "frame_pacing_judder";
        diag.confidence = 0.80;
        diag.factors = { 0.80, 0.5, 1.0 };
        std::stringstream ss;
        const int swing_pct = static_cast<int>(std::lround(
            std::max(0.01, options.judder_swing_ratio) * 100.0));

        ss << "Severe presentation cadence judder detected (alternating frame "
           << "delivery swing \u2265 " << swing_pct << "%";
        if (trigger.judder_max_swing_q100 > 0) {
            ss << ", observed peak " << static_cast<int>(trigger.judder_max_swing_q100) << "%";
        }
        ss << ", " << trigger.judder_alternations << " alternations";
        if (trigger.baseline_fps > 0.0) {
            ss << " around " << std::fixed << std::setprecision(1)
               << trigger.baseline_fps << " FPS / " << trigger.baseline_avg_ms
               << "ms baseline). ";
        } else {
            ss << " around stream baseline). ";
        }
        ss << "Presentation queue or compositor timing is de-synced with the display "
           << "refresh rate.";
        diag.summary = ss.str();
        hypotheses.push_back(std::move(diag));
    }

    // 16. Constrained SMI / Unprofiled Hardware Gap Check
    const double ref_smi_cadence_ms = (trigger.baseline_avg_ms > 0.0)
        ? trigger.baseline_avg_ms
        : ((report.hardware_vblank_ms > 0.0) ? report.hardware_vblank_ms : DEFAULT_60HZ_VBLANK_MS);
    const double effective_smi_threshold = (thresholds_.auto_scale_smi)
        ? std::max(detail::severity::smi::AUTO_SCALE_FLOOR_MS, 2.0 * ref_smi_cadence_ms)
        : thresholds_.smi_severity_threshold_ms;

    const bool is_severe = (trigger.source == TriggerSource::AUDIO_GLITCH) || 
                           (trigger.source == TriggerSource::KERNEL_FRAME_STALL) || 
                           (trigger.duration_ms >= effective_smi_threshold);

    auto attach_audio_fallback_evidence = [&](Diagnosis& diag) {
        if (trigger.source != TriggerSource::AUDIO_GLITCH || !diag.evidence.empty() || audio_candidates.empty()) {
            return;
        }
        for (size_t i = 0; i < std::min(audio_candidates.size(), MAX_EVIDENCE_ITEMS); ++i) {
            const auto& cand = audio_candidates[i];
            auto ev = base_evidence(cand.record, cand.offset_ms, "AUDIO_GLITCH");
            const uint16_t ev_id = (cand.record.event_id != 0)
                ? cand.record.event_id
                : static_cast<uint16_t>(cand.record.auxiliary_data);
            ev.driver_module = (cand.record.pid != 0 && cand.record.pid == trigger.target_pid && !report.target_process.empty())
                ? report.target_process
                : "audiodg.exe";
            ev.routine_address = "0x0000000000000000";
            ev.extra_info = "Event " + std::to_string(ev_id) + ": "
                + std::string(audio_layout::glitch_detection::glitch_event_description(ev_id));
            diag.evidence.push_back(std::move(ev));
        }
    };

    if (hypotheses.empty() && 
        dwm_candidates.empty() &&
        provider_ctx.kernel_dpc_active && 
        is_severe && 
        no_cumulative_preemption) {
        Diagnosis diag;
        diag.hypothesis = "unprofiled_hardware_or_smi_stall";
        const double base_cap = provider_ctx.kernel_cswitch_active
            ? detail::severity::SMI_CAP_WITH_CSWITCH
            : detail::severity::SMI_CAP_WITHOUT_CSWITCH;
        diag.confidence = base_cap * (0.5 + 0.5 * software_coverage(provider_ctx, report.provider_tier));
        diag.factors = { detail::severity::SMI_CAP_WITH_CSWITCH, 0.0, 1.0 };
        diag.summary = (trigger.source == TriggerSource::AUDIO_GLITCH)
            ? "Audio buffer underrun occurred. "
              + software_ruling_out_clause(provider_ctx)
              + " Unprofiled hardware interrupt or BIOS SMI is suspected."
            : "Severe frame delay occurred. "
              + software_ruling_out_clause(provider_ctx)
              + " Unprofiled hardware interrupt, BIOS SMI, or GPU pipeline wait is suspected.";
        attach_audio_fallback_evidence(diag);
        hypotheses.push_back(std::move(diag));
    }

    // 17. Insufficient Evidence Fallback
    if (hypotheses.empty()) {
        Diagnosis diag;
        diag.hypothesis = "insufficient_evidence";
        diag.confidence = 0.15;
        diag.factors = { 0.0, 0.0, 0.0 };

        const bool k_dpc   = provider_ctx.kernel_dpc_active;
        const bool k_disk  = provider_ctx.kernel_disk_active;
        const bool k_cs    = provider_ctx.kernel_cswitch_active;
        const bool k_pf    = provider_ctx.kernel_pagefault_active;

        if (k_dpc && k_disk && k_cs && k_pf) {
            diag.summary = "No decisive kernel-level driver DPC, disk stall, or thread preemption anomalies were detected in this window.";
        } else if (is_kernel_etw_degraded(provider_ctx, options.provider_tier)) {
            if (is_standard_provider_tier(options.provider_tier)) {
                diag.summary = "Kernel ETW session inactive (DPC/ISR, Disk I/O, and Page Fault providers unavailable); kernel-level root-cause analysis could not be performed for this window.";
            } else {
                diag.summary = "Kernel ETW session inactive (DPC/ISR, Disk I/O, Context Switch, and Page Fault providers unavailable); kernel-level root-cause analysis could not be performed for this window.";
            }
        } else if (!k_dpc && !k_disk && !k_cs && !k_pf && is_minimal_provider_tier(options.provider_tier)) {
            diag.summary = "Minimal provider tier active (kernel DPC/ISR, Disk I/O, Context Switch, and Page Fault providers disabled); only presentation timing was captured.";
        } else if (is_standard_provider_tier(options.provider_tier) && k_dpc && k_disk && !k_cs && k_pf) {
            diag.summary = "No decisive anomalies were detected among the active kernel providers (DPC/ISR, Disk I/O, Page Fault). Inactive: Context Switch (not enabled in standard tier).";
        } else {
            auto append_name = [](std::string& dst, const char* label) {
                if (!dst.empty()) {
                    dst += ", ";
                }
                dst += label;
            };
            std::string active_list;
            std::string inactive_list;
            if (k_dpc)  append_name(active_list, "DPC/ISR");        else append_name(inactive_list, "DPC/ISR");
            if (k_disk) append_name(active_list, "Disk I/O");       else append_name(inactive_list, "Disk I/O");
            if (k_cs)   append_name(active_list, "Context Switch"); else append_name(inactive_list, "Context Switch");
            if (k_pf)   append_name(active_list, "Page Fault");     else append_name(inactive_list, "Page Fault");

            diag.summary = "No decisive anomalies were detected among the active kernel providers ("
                + active_list + "). Inactive: " + inactive_list + ".";
        }

        attach_audio_fallback_evidence(diag);
        hypotheses.push_back(std::move(diag));
    }

    // Sanitize any non-finite confidence values before stable sorting (M-11)
    for (auto& d : hypotheses) {
        if (!std::isfinite(d.confidence)) {
            d.confidence = 0.0;
        }
    }

    // Stable sort hypotheses descending by confidence and assign ranks
    std::stable_sort(hypotheses.begin(), hypotheses.end(), [](const Diagnosis& a, const Diagnosis& b) {
        return a.confidence > b.confidence;
    });

    for (size_t i = 0; i < hypotheses.size(); ++i) {
        hypotheses[i].rank = static_cast<uint32_t>(i + 1);
    }

    if (trigger.source == TriggerSource::AUDIO_GLITCH &&
        trigger.target_pid != 0 &&
        trigger.audio_origin_pid != 0 &&
        trigger.audio_origin_pid != trigger.target_pid &&
        !hypotheses.empty()) {
        hypotheses[0].summary += " Audio engine glitch originated in PID "
            + std::to_string(trigger.audio_origin_pid)
            + " (audio service); attribution to the target process is correlational, not causal.";
    }

    report.diagnoses = std::move(hypotheses);

    // 18. Frame Timeline Population
    const bool is_frame_trigger = (trigger.source == TriggerSource::DXGI_PRESENT_STUTTER ||
                                   trigger.source == TriggerSource::FRAME_PACING_JUDDER ||
                                   trigger.source == TriggerSource::KERNEL_FRAME_STALL);
    if (is_frame_trigger && trigger.target_pid != 0) {
        std::vector<EtwEventRecord> present_stops;
        present_stops.reserve(1024);
        for (const auto& rec : snapshot) {
            if (static_cast<EventCategory>(rec.category) == EventCategory::DXGI &&
                rec.pid == trigger.target_pid &&
                rec.duration_us > 0 &&
                rec.duration_us < PAUSE_CEILING_US &&
                !(rec.flags & EventFlags::DXGI_DUPLICATE_PRESENT_PATH)) {
                present_stops.push_back(rec);
            }
        }

        // Fallback: If DXGI present stops are empty (or for KERNEL_FRAME_STALL, lack an anchor within
        // 1 ms tolerance), scan kernel MMIO flip records for the target PID (M-12).
        // Note: DXGKRNL_PRESENT is excluded per plan.
        const uint64_t tolerance_ticks = std::max<uint64_t>(1, effective_qpc_freq / 1000);
        auto has_anchor_within_tol = [&](const std::vector<EtwEventRecord>& recs) noexcept -> bool {
            for (const auto& r : recs) {
                const uint64_t diff = (r.qpc_timestamp >= trigger.trigger_timestamp_qpc)
                    ? (r.qpc_timestamp - trigger.trigger_timestamp_qpc)
                    : (trigger.trigger_timestamp_qpc - r.qpc_timestamp);
                if (diff <= tolerance_ticks) {
                    return true;
                }
            }
            return false;
        };
        auto has_post_sample = [&](const std::vector<EtwEventRecord>& recs) noexcept -> bool {
            for (const auto& r : recs) {
                if (r.qpc_timestamp >= trigger.trigger_timestamp_qpc) {
                    return true;
                }
            }
            return false;
        };

        const bool prefer_mmio = (trigger.source == TriggerSource::KERNEL_FRAME_STALL);
        const bool dxgi_missing_anchor =
            (trigger.source == TriggerSource::KERNEL_FRAME_STALL ||
             trigger.source == TriggerSource::FRAME_PACING_JUDDER) &&
            !has_anchor_within_tol(present_stops);
        if (present_stops.empty() || dxgi_missing_anchor || prefer_mmio) {
            std::vector<EtwEventRecord> mmio_stops;
            mmio_stops.reserve(present_stops.empty() ? 1024 : 256);
            for (const auto& rec : snapshot) {
                if (static_cast<EventCategory>(rec.category) == EventCategory::DXGKRNL_MMIOFLIP &&
                    rec.pid == trigger.target_pid &&
                    rec.duration_us > 0 &&
                    rec.duration_us < PAUSE_CEILING_US) {
                    mmio_stops.push_back(rec);
                }
            }
            if (present_stops.empty()) {
                present_stops = std::move(mmio_stops);
            } else if (!mmio_stops.empty() &&
                       (has_anchor_within_tol(mmio_stops) ||
                        (!prefer_mmio && has_post_sample(mmio_stops) && !has_post_sample(present_stops)) ||
                        (prefer_mmio && dxgi_missing_anchor && has_post_sample(mmio_stops) && !has_post_sample(present_stops)))) {
                present_stops = std::move(mmio_stops);
            }
        }

        if (!present_stops.empty()) {
            std::sort(present_stops.begin(), present_stops.end(), [](const EtwEventRecord& a, const EtwEventRecord& b) {
                return a.qpc_timestamp < b.qpc_timestamp;
            });

            // Find anchor frame: closest to trigger_timestamp_qpc within 1 ms tolerance, or closest preceding
            size_t anchor_idx = 0;
            bool found_anchor = false;
            uint64_t min_diff = UINT64_MAX;

            for (size_t i = 0; i < present_stops.size(); ++i) {
                uint64_t diff = (present_stops[i].qpc_timestamp >= trigger.trigger_timestamp_qpc)
                    ? (present_stops[i].qpc_timestamp - trigger.trigger_timestamp_qpc)
                    : (trigger.trigger_timestamp_qpc - present_stops[i].qpc_timestamp);
                if (diff <= tolerance_ticks && diff < min_diff) {
                    min_diff = diff;
                    anchor_idx = i;
                    found_anchor = true;
                }
            }

            bool found_prec = false;
            if (!found_anchor) {
                // Fallback: pick closest preceding record
                size_t best_prec = 0;
                for (size_t i = 0; i < present_stops.size(); ++i) {
                    if (present_stops[i].qpc_timestamp <= trigger.trigger_timestamp_qpc) {
                        best_prec = i;
                        found_prec = true;
                    }
                }
                anchor_idx = found_prec ? best_prec : 0;
            }
            const bool anchor_lost = (!found_anchor && !found_prec);

            // Balanced 512/512 capping around anchor frame with asymmetric expansion
            const size_t total_avail = present_stops.size();
            size_t start_idx = 0;
            size_t end_idx = total_avail;

            if (total_avail > DiagnosticReport::MAX_TIMELINE_POINTS) {
                const size_t avail_pre = anchor_idx;
                const size_t avail_post = total_avail - anchor_idx;

                size_t take_pre = 0;
                size_t take_post = 0;

                constexpr size_t half_timeline = DiagnosticReport::MAX_TIMELINE_POINTS / 2;
                if (avail_pre < half_timeline) {
                    take_pre = avail_pre;
                    take_post = std::min(avail_post, DiagnosticReport::MAX_TIMELINE_POINTS - avail_pre);
                } else if (avail_post < half_timeline) {
                    take_post = avail_post;
                    take_pre = std::min(avail_pre, DiagnosticReport::MAX_TIMELINE_POINTS - avail_post);
                } else {
                    take_pre = half_timeline;
                    take_post = half_timeline;
                }

                start_idx = anchor_idx - take_pre;
                end_idx = anchor_idx + take_post;
            }

            report.frame_timeline.reserve(end_idx - start_idx);
            const bool has_baseline = (trigger.baseline_avg_ms > 0.0);
            const double baseline_thresh_ms = has_baseline
                ? trigger.baseline_avg_ms + std::max(0.5, trigger.baseline_avg_ms * 0.05)
                : 0.0;
            const double display_thresh_ms = report.present_threshold_ms
                + std::max(0.5, report.present_threshold_ms * 0.05);

            for (size_t i = start_idx; i < end_idx; ++i) {
                const auto& rec = present_stops[i];
                FrameTimelinePoint pt;
                pt.frame_index = static_cast<uint32_t>(i - start_idx);
                pt.relative_index = anchor_lost
                    ? (static_cast<int32_t>(i - start_idx) + 1)
                    : (static_cast<int32_t>(i) - static_cast<int32_t>(anchor_idx));
                pt.qpc_timestamp = rec.qpc_timestamp;
                pt.duration_ms = rec.duration_us / 1000.0;
                pt.offset_from_trigger_ms = (rec.qpc_timestamp >= trigger.trigger_timestamp_qpc)
                    ? qpc_delta_to_ms(rec.qpc_timestamp - trigger.trigger_timestamp_qpc, effective_qpc_freq)
                    : -qpc_delta_to_ms(trigger.trigger_timestamp_qpc - rec.qpc_timestamp, effective_qpc_freq);
                pt.is_trigger_frame = found_anchor && (i == anchor_idx);
                pt.is_pacing_stall = has_baseline && (pt.duration_ms >= baseline_thresh_ms);
                pt.is_relative_spike = (pt.duration_ms >= display_thresh_ms);
                report.frame_timeline.push_back(pt);
            }
        }
    }

    // 18.5 Event Context Classification
    report.event_context = classify_event_context(report, snapshot, options, provider_ctx);

    // 19. Compute Attribution
    const uint32_t effective_dwm_pid = (options.dwm_pid != 0) ? options.dwm_pid : cached_dwm_pid_;
    AttributionResult attr = compute_attribution(report, effective_dwm_pid);
    report.attribution = attr.tag;
    report.attribution_pid = attr.pid;
    report.attribution_process = std::move(attr.process);
    report.attribution_redacted = attr.redacted;

    return report;
}

EventContextInfo CorrelationEngine::classify_event_context(
    const DiagnosticReport& report,
    const std::vector<EtwEventRecord>& snapshot,
    const CorrelateOptions& options,
    const ProviderContext& provider_ctx
) const {
    EventContextInfo info;
    info.pre_baseline_ms = report.trigger.baseline_avg_ms;

    // 1. Eligibility gate (§2.2 + C1 split probe-tier gate)
    const auto src = report.trigger.source;
    const auto rsn = report.trigger.reason;
    const bool valid_src = (src == TriggerSource::DXGI_PRESENT_STUTTER || src == TriggerSource::KERNEL_FRAME_STALL);
    const bool valid_rsn = (rsn == TriggerReason::RELATIVE_SPIKE || rsn == TriggerReason::STATIC_THRESHOLD);
    if (!valid_src || !valid_rsn) {
        return info;
    }

    if (report.trigger.duration_ms < transition_thresholds::PROBE_MIN_DURATION_MS) {
        return info;
    }
    if (report.trigger.baseline_avg_ms > 0.0 &&
        report.trigger.duration_ms < (transition_thresholds::PROBE_MIN_BASELINE_MULT * report.trigger.baseline_avg_ms)) {
        return info;
    }
    if (report.trigger.target_pid == 0 || report.frame_timeline.empty()) {
        return info;
    }

    const bool full_ladder_eligible =
        (report.trigger.duration_ms >= transition_thresholds::MIN_DURATION_MS) &&
        (report.trigger.baseline_avg_ms <= 0.0 ||
         report.trigger.duration_ms >= (transition_thresholds::MIN_BASELINE_MULT * report.trigger.baseline_avg_ms));

    // 2. Signals extraction
    // S1: Post-frame samples from frame_timeline
    std::vector<double> post_durations;
    post_durations.reserve(report.frame_timeline.size());
    for (const auto& pt : report.frame_timeline) {
        if (pt.relative_index > 0) {
            post_durations.push_back(pt.duration_ms);
        }
    }

    // FG post-timeline burst-collapse (FG-03): when 1..3 burst-short frames are followed
    // by a closing long frame, replace the N-tuple with N copies of tuple_sum / N so odd-N
    // bimodal FG post-windows never yield MAD == 0.0 / false STATE_TRANSITION suppression.
    if (report.trigger.baseline_avg_ms > 0.0 && post_durations.size() >= 2) {
        const double fg_short_thresh = std::min(3.0, 0.30 * report.trigger.baseline_avg_ms);
        std::vector<double> collapsed;
        collapsed.reserve(post_durations.size());
        size_t i = 0;
        while (i < post_durations.size()) {
            if (post_durations[i] < fg_short_thresh) {
                size_t j = i;
                double short_sum = 0.0;
                while (j < post_durations.size() && (j - i) < 3 && post_durations[j] < fg_short_thresh) {
                    short_sum += post_durations[j];
                    ++j;
                }
                const size_t short_cnt = j - i;
                if (short_cnt >= 1 && j < post_durations.size()) {
                    const double avg_short = short_sum / static_cast<double>(short_cnt);
                    const double closing = post_durations[j];
                    if (closing >= 2.5 && closing >= 3.0 * avg_short) {
                        const size_t n_tuple = short_cnt + 1;
                        const double eff = (short_sum + closing) / static_cast<double>(n_tuple);
                        for (size_t k = 0; k < n_tuple; ++k) {
                            collapsed.push_back(eff);
                        }
                        i = j + 1;
                        continue;
                    }
                }
            }
            collapsed.push_back(post_durations[i]);
            ++i;
        }
        post_durations = std::move(collapsed);
    }

    info.post_frame_samples = static_cast<uint32_t>(post_durations.size());
    const size_t N = post_durations.size();

    auto compute_median = [](std::vector<double>& v) -> double {
        if (v.empty()) return 0.0;
        std::sort(v.begin(), v.end());
        const size_t sz = v.size();
        if (sz % 2 == 1) {
            return v[sz / 2];
        }
        return 0.5 * (v[sz / 2 - 1] + v[sz / 2]);
    };

    if (N > 0) {
        std::vector<double> sorted_durs = post_durations;
        info.post_median_ms = compute_median(sorted_durs);

        std::vector<double> deviations;
        deviations.reserve(N);
        for (double d : post_durations) {
            deviations.push_back(std::abs(d - info.post_median_ms));
        }
        const double mad = compute_median(deviations);
        info.post_dispersion = (info.post_median_ms > 0.0) ? (mad / info.post_median_ms) : 0.0;
    }

    // S1a: Impulse confirmation
    bool s1a_impulse = false;
    if (N >= transition_thresholds::IMPULSE_MIN_POST_SAMPLES && report.trigger.baseline_avg_ms > 0.0) {
        const double abs_tol = std::max(transition_thresholds::IMPULSE_ABS_TOLERANCE_MS,
                                        report.trigger.baseline_avg_ms * transition_thresholds::IMPULSE_REL_TOLERANCE);
        if (std::abs(info.post_median_ms - report.trigger.baseline_avg_ms) <= abs_tol) {
            s1a_impulse = true;
            info.impulse_confirmed = true;
        }
    }

    // S1b: Regime step
    bool s1b_regime = false;
    if (N >= transition_thresholds::REGIME_MIN_POST_SAMPLES && report.trigger.baseline_avg_ms > 0.0) {
        if (info.post_median_ms >= (transition_thresholds::REGIME_STEP_RATIO * report.trigger.baseline_avg_ms) &&
            info.post_dispersion <= transition_thresholds::REGIME_MAX_DISPERSION &&
            info.post_median_ms <= transition_thresholds::REGIME_SANITY_CEILING_MS) {
            s1b_regime = true;
        }
    }

    // S2: I/O burst (read-only for burst & heavy-IO evaluation; read+write totals retained in info.* for schema continuity)
    uint32_t disk_count = 0;
    uint64_t disk_bytes = 0;
    uint32_t disk_post_count = 0;
    uint64_t disk_post_bytes = 0;

    uint32_t read_count = 0;
    uint64_t read_bytes = 0;
    uint32_t read_post_count = 0;

    for (const auto& rec : snapshot) {
        if (static_cast<EventCategory>(rec.category) == EventCategory::DISK &&
            rec.pid == report.trigger.target_pid) {
            const bool is_post = (rec.qpc_timestamp >= report.trigger.trigger_timestamp_qpc);
            const bool is_read = ((rec.flags & EventFlags::DISK_IS_WRITE) == 0);

            disk_count++;
            disk_bytes += rec.auxiliary_data;
            if (is_post) {
                disk_post_count++;
                disk_post_bytes += rec.auxiliary_data;
            }

            if (is_read) {
                read_count++;
                read_bytes += rec.auxiliary_data;
                if (is_post) {
                    read_post_count++;
                }
            }
        }
    }
    info.disk_event_count = disk_count;
    info.disk_total_bytes = disk_bytes;
    info.disk_post_count = disk_post_count;
    info.disk_post_bytes = disk_post_bytes;

    const bool sustained_post = (read_count > 0) &&
        (static_cast<double>(read_post_count) / static_cast<double>(read_count) >= transition_thresholds::DISK_BURST_POST_FRACTION);

    const bool s2_io_burst = provider_ctx.kernel_disk_active &&
        (read_count >= transition_thresholds::DISK_BURST_MIN_EVENTS) &&
        (read_bytes >= transition_thresholds::DISK_BURST_MIN_BYTES) &&
        sustained_post;

    // S3: Voluntary dominance (target TID deschedule strictly during the stall gap)
    const uint64_t qpc_freq = (report.qpc_frequency > 0) ? report.qpc_frequency : get_qpc_frequency();
    const uint64_t gap_span_qpc = ms_to_qpc_delta(report.trigger.duration_ms, qpc_freq);
    const uint64_t gap_start_qpc = (report.trigger.trigger_timestamp_qpc > gap_span_qpc)
        ? (report.trigger.trigger_timestamp_qpc - gap_span_qpc) : 0;
    const uint64_t gap_end_qpc = report.trigger.trigger_timestamp_qpc;

    uint64_t total_cswitch_desched_us = 0;
    uint64_t voluntary_cswitch_desched_us = 0;
    for (const auto& rec : snapshot) {
        if (static_cast<EventCategory>(rec.category) == EventCategory::CSWITCH) {
            if (report.trigger.target_tid != 0 && rec.tid == report.trigger.target_tid) {
                if (rec.qpc_timestamp >= gap_start_qpc && rec.qpc_timestamp <= gap_end_qpc) {
                    total_cswitch_desched_us += rec.duration_us;
                    if (rec.flags & EventFlags::CSWITCH_VOLUNTARY) {
                        voluntary_cswitch_desched_us += rec.duration_us;
                    }
                }
            }
        }
    }
    info.voluntary_available = provider_ctx.kernel_cswitch_active && (total_cswitch_desched_us > 0);
    if (total_cswitch_desched_us > 0) {
        info.voluntary_wait_fraction = static_cast<double>(voluntary_cswitch_desched_us) / static_cast<double>(total_cswitch_desched_us);
    }
    const bool s3_voluntary = info.voluntary_available &&
                              (info.voluntary_wait_fraction >= transition_thresholds::VOLUNTARY_DOMINANCE_FRACTION);

    // S4: Present-mode change (SyncInterval / stable PresentFlags shift across trigger boundary)
    // Boundary convention: post = qpc_timestamp >= trigger_timestamp_qpc, pre = <
    // (matches S2 and catches mode changes landing on the trigger frame).
    // Filter strictly to EventCategory::DXGI (payload.dxgi_present aliases payload.dxgi used by DxgKrnl)
    // and exclude duplicate present path artifacts and sentinel (0xFFFFFFFF) records.
    constexpr uint32_t DXGI_SENTINEL = 0xFFFFFFFFU;
    constexpr uint32_t DXGI_PRESENT_TRANSIENT_MASK = 0x00000001U | 0x00000008U; // DXGI_PRESENT_TEST | DXGI_PRESENT_DO_NOT_WAIT

    bool has_pre_dxgi = false;
    uint64_t best_pre_qpc = 0;
    uint32_t pre_sync = 0;
    uint32_t pre_flags = 0;

    bool has_strict_post_dxgi = false;
    uint64_t best_strict_post_qpc = 0;
    uint32_t strict_post_sync = 0;
    uint32_t strict_post_flags = 0;

    bool has_eq_post_dxgi = false;
    uint32_t eq_post_sync = 0;
    uint32_t eq_post_flags = 0;

    for (const auto& rec : snapshot) {
        if (static_cast<EventCategory>(rec.category) != EventCategory::DXGI) continue;
        if (rec.pid != report.trigger.target_pid) continue;
        if (rec.flags & EventFlags::DXGI_DUPLICATE_PRESENT_PATH) continue;
        if (rec.payload.dxgi_present.sync_interval == DXGI_SENTINEL) continue;

        if (rec.qpc_timestamp < report.trigger.trigger_timestamp_qpc) {
            if (!has_pre_dxgi || rec.qpc_timestamp >= best_pre_qpc) {
                has_pre_dxgi = true;
                best_pre_qpc = rec.qpc_timestamp;
                pre_sync = rec.payload.dxgi_present.sync_interval;
                pre_flags = rec.payload.dxgi_present.present_flags & ~DXGI_PRESENT_TRANSIENT_MASK;
            }
        } else if (rec.qpc_timestamp > report.trigger.trigger_timestamp_qpc) {
            if (!has_strict_post_dxgi || rec.qpc_timestamp < best_strict_post_qpc) {
                has_strict_post_dxgi = true;
                best_strict_post_qpc = rec.qpc_timestamp;
                strict_post_sync = rec.payload.dxgi_present.sync_interval;
                strict_post_flags = rec.payload.dxgi_present.present_flags & ~DXGI_PRESENT_TRANSIENT_MASK;
            }
        } else {
            has_eq_post_dxgi = true;
            eq_post_sync = rec.payload.dxgi_present.sync_interval;
            eq_post_flags = rec.payload.dxgi_present.present_flags & ~DXGI_PRESENT_TRANSIENT_MASK;
        }
    }

    const bool has_post_dxgi = has_strict_post_dxgi || has_eq_post_dxgi;
    const uint32_t post_sync = has_strict_post_dxgi ? strict_post_sync : eq_post_sync;
    const uint32_t post_flags = has_strict_post_dxgi ? strict_post_flags : eq_post_flags;

    const bool s4_present_mode_changed = has_pre_dxgi && has_post_dxgi &&
        ((pre_sync != post_sync) || (pre_flags != post_flags));
    info.present_mode_changed = s4_present_mode_changed;

    // Check dominant in-gap, target-affine stutter evidence (D4)
    bool external_stutter_evidence_dominant = false;
    bool pso_evidence_dominant = false;
    constexpr double k = detail::severity::gpu_stall::VETO_DOMINANCE_FACTOR;
    const double gap_start_ms = -report.trigger.duration_ms - 5.0;
    const double gap_end_ms = 5.0;
    for (const auto& diag : report.diagnoses) {
        if (diag.hypothesis == "thermal_throttle") {
            external_stutter_evidence_dominant = true;
        } else if (diag.hypothesis == "d3d12_shader_pso_compilation_stall") {
            for (const auto& ev : diag.evidence) {
                const double ev_end_ms = ev.offset_from_trigger_ms;
                const double ev_start_ms = ev_end_ms - (static_cast<double>(ev.duration_us) / 1000.0);
                const bool in_gap = (ev_start_ms <= gap_end_ms && ev_end_ms >= gap_start_ms);
                const bool target_affine = (ev.pid == 0 || ev.pid == report.trigger.target_pid);
                if (in_gap && target_affine &&
                    static_cast<double>(ev.duration_us) >= (k * static_cast<double>(thresholds_.d3d12_pso_threshold_ms) * 1000.0)) {
                    pso_evidence_dominant = true;
                    break;
                }
            }
        } else if (diag.hypothesis == "dpc_isr_spike") {
            for (const auto& ev : diag.evidence) {
                const double ev_end_ms = ev.offset_from_trigger_ms;
                const double ev_start_ms = ev_end_ms - (static_cast<double>(ev.duration_us) / 1000.0);
                const bool in_gap = (ev_start_ms <= gap_end_ms && ev_end_ms >= gap_start_ms);
                const bool core_affine = (ev.cpu_core == report.trigger.cpu_index);
                const uint32_t thresh_us = (ev.event_type == "ISR")
                    ? thresholds_.isr_threshold_us
                    : thresholds_.dpc_threshold_us;
                if (in_gap && core_affine &&
                    static_cast<double>(ev.duration_us) >= (k * static_cast<double>(thresh_us))) {
                    external_stutter_evidence_dominant = true;
                    break;
                }
            }
        }
        if (external_stutter_evidence_dominant && pso_evidence_dominant) break;
    }

    // Also scan full snapshot for dominant D3D12 PSO / DPC / ISR events beyond MAX_EVIDENCE_ITEMS = 10 (A-13).
    // THERMAL_THROTTLE is already tracked as a single ThermalState bounded by overlaps_corr_window.
    if ((!external_stutter_evidence_dominant || !pso_evidence_dominant) && report.qpc_frequency > 0) {
        for (const auto& rec : snapshot) {
            const auto cat = static_cast<EventCategory>(rec.category);
            if (cat != EventCategory::D3D12_PSO_CREATE &&
                cat != EventCategory::DPC &&
                cat != EventCategory::ISR) {
                continue;
            }
            const double ev_end_ms = (rec.qpc_timestamp >= report.trigger.trigger_timestamp_qpc)
                ? qpc_delta_to_ms(rec.qpc_timestamp - report.trigger.trigger_timestamp_qpc, report.qpc_frequency)
                : -qpc_delta_to_ms(report.trigger.trigger_timestamp_qpc - rec.qpc_timestamp, report.qpc_frequency);
            const double ev_start_ms = ev_end_ms - (static_cast<double>(rec.duration_us) / 1000.0);
            if (!(ev_start_ms <= gap_end_ms && ev_end_ms >= gap_start_ms)) {
                continue;
            }
            if (cat == EventCategory::D3D12_PSO_CREATE) {
                const bool target_affine = (rec.pid == 0 || rec.pid == report.trigger.target_pid);
                if (target_affine &&
                    static_cast<double>(rec.duration_us) >= (k * static_cast<double>(thresholds_.d3d12_pso_threshold_ms) * 1000.0)) {
                    pso_evidence_dominant = true;
                }
            } else {
                const bool core_affine = (rec.cpu_index == report.trigger.cpu_index);
                const uint32_t thresh_us = (cat == EventCategory::ISR)
                    ? thresholds_.isr_threshold_us
                    : thresholds_.dpc_threshold_us;
                if (core_affine &&
                    static_cast<double>(rec.duration_us) >= (k * static_cast<double>(thresh_us))) {
                    external_stutter_evidence_dominant = true;
                }
            }
            if (external_stutter_evidence_dominant && pso_evidence_dominant) break;
        }
    }
    info.stutter_evidence_dominant = external_stutter_evidence_dominant || pso_evidence_dominant;

    // Check if post frames are uniformly elevated (all >= 1.5x baseline)
    bool all_post_elevated = (N > 0 && report.trigger.baseline_avg_ms > 0.0);
    if (all_post_elevated) {
        for (double d : post_durations) {
            if (d < (transition_thresholds::REGIME_STEP_RATIO * report.trigger.baseline_avg_ms)) {
                all_post_elevated = false;
                break;
            }
        }
    }

    // 3. Decision ladder (§2.4 + C1 probe-tier branch)
    auto compute_regime_confidence = [&](size_t post_samples, double post_disp, bool s4_changed) -> double {
        double conf = transition_thresholds::CONFIDENCE_REGIME_BASE;
        const size_t est = static_cast<size_t>(transition_thresholds::PROBE_WINDOW_MS / std::max(1.0, info.post_median_ms));
        const size_t est_m1 = (est > 0) ? (est - 1) : 0;
        const size_t eff_high_samples = std::min<size_t>(
            transition_thresholds::REGIME_HIGH_SAMPLES_THRESHOLD,
            std::max<size_t>(transition_thresholds::REGIME_MIN_POST_SAMPLES, est_m1));
        if (post_samples >= eff_high_samples) {
            conf += transition_thresholds::CONFIDENCE_REGIME_HIGH_SAMPLES_BONUS;
        }
        if (post_disp <= transition_thresholds::REGIME_LOW_DISPERSION_THRESHOLD) {
            conf += transition_thresholds::CONFIDENCE_REGIME_LOW_DISPERSION_BONUS;
        }
        if (s4_changed) {
            conf += transition_thresholds::CONFIDENCE_REGIME_S4_SYNC_BONUS;
        }
        return conf;
    };

    double raw_conf = 0.0;

    if (!full_ladder_eligible) {
        // Probe-tier ladder (sub-100 ms or sub-8x triggers meeting PROBE_MIN_*):
        //   - Impulse-confirmed or dominant external DPC/ISR/thermal -> GAMEPLAY (terminal)
        //   - Dominant PSO without present-mode change -> GAMEPLAY (terminal)
        //   - s1b_regime alone -> STATE_TRANSITION (same confidence formula, S4 as bonus)
        //   - Otherwise -> UNCLASSIFIED
        if (s1a_impulse || external_stutter_evidence_dominant ||
            (pso_evidence_dominant && !s4_present_mode_changed)) {
            info.classification = EventContextClass::GAMEPLAY;
            raw_conf = 0.85;
        } else if (s1b_regime) {
            info.classification = EventContextClass::STATE_TRANSITION;
            raw_conf = compute_regime_confidence(N, info.post_dispersion, s4_present_mode_changed);
        } else {
            info.classification = EventContextClass::UNCLASSIFIED;
            raw_conf = 0.0;
        }
    } else if (s1a_impulse || external_stutter_evidence_dominant) {
        // Step 2: Impulse return or dominant external DPC/ISR/thermal -> GAMEPLAY (terminal)
        info.classification = EventContextClass::GAMEPLAY;
        raw_conf = 0.85;
    } else if (pso_evidence_dominant && !s1b_regime) {
        // Step 3: Dominant PSO stutter evidence without regime step -> GAMEPLAY (terminal)
        info.classification = EventContextClass::GAMEPLAY;
        raw_conf = 0.85;
    } else if (s1b_regime) {
        // Step 4: Regime step confirmed
        if (s2_io_burst) {
            info.classification = EventContextClass::LOADING_SCREEN;
            double loading_conf = transition_thresholds::CONFIDENCE_LOADING_BASE;
            if (read_bytes >= transition_thresholds::DISK_BURST_HEAVY_BYTES) {
                loading_conf += transition_thresholds::CONFIDENCE_LOADING_HEAVY_IO_BONUS;
            }
            if (s3_voluntary) {
                loading_conf += transition_thresholds::CONFIDENCE_LOADING_VOLUNTARY_BONUS;
            }
            if (all_post_elevated) {
                loading_conf += transition_thresholds::CONFIDENCE_LOADING_ELEVATED_POST_BONUS;
            }
            if (s4_present_mode_changed) {
                loading_conf += transition_thresholds::CONFIDENCE_LOADING_S4_BONUS;
            }
            // Monotonicity floor: adding I/O burst evidence must never drop confidence
            // below STATE_TRANSITION (F-02).
            raw_conf = std::max(loading_conf, compute_regime_confidence(N, info.post_dispersion, s4_present_mode_changed));
        } else {
            info.classification = EventContextClass::STATE_TRANSITION;
            raw_conf = compute_regime_confidence(N, info.post_dispersion, s4_present_mode_changed);
        }
    } else if (s2_io_burst && all_post_elevated && N >= transition_thresholds::REGIME_MIN_POST_SAMPLES) {
        // Step 5: I/O burst + elevated post frames (>= REGIME_MIN_POST_SAMPLES) -> LOADING_SCREEN (A-12)
        info.classification = EventContextClass::LOADING_SCREEN;
        raw_conf = transition_thresholds::CONFIDENCE_LOADING_BASE;
        if (read_bytes >= transition_thresholds::DISK_BURST_HEAVY_BYTES) {
            raw_conf += transition_thresholds::CONFIDENCE_LOADING_HEAVY_IO_BONUS;
        }
        if (s3_voluntary) {
            raw_conf += transition_thresholds::CONFIDENCE_LOADING_VOLUNTARY_BONUS;
        }
        raw_conf += transition_thresholds::CONFIDENCE_LOADING_ELEVATED_POST_BONUS;
        if (s4_present_mode_changed) {
            raw_conf += transition_thresholds::CONFIDENCE_LOADING_S4_BONUS;
        }
    } else {
        // Step 7: UNCLASSIFIED
        info.classification = EventContextClass::UNCLASSIFIED;
        raw_conf = 0.0;
    }

    if (info.classification != EventContextClass::UNCLASSIFIED) {
        const double coverage = transition_coverage(provider_ctx, report.provider_tier);
        const double scaled_conf = raw_conf * (0.5 + 0.5 * coverage);
        info.confidence = std::clamp(scaled_conf, 0.0, transition_thresholds::CONFIDENCE_MAX);
    } else {
        info.confidence = 0.0;
    }

    const bool is_transition_class =
        (info.classification == EventContextClass::LOADING_SCREEN ||
         info.classification == EventContextClass::STATE_TRANSITION);
    info.policy_applied = options.enable_transition_salience &&
                          is_transition_class &&
                          (info.confidence >= transition_thresholds::POLICY_CONFIDENCE_GATE);

    return info;
}

} // namespace stuttometer
