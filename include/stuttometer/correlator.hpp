#pragma once

#include "event_types.hpp"
#include "trigger_engine.hpp"
#include "privilege_utils.hpp"
#include "version.hpp"
#include <vector>
#include <string>
#include <string_view>
#include <cstdint>

namespace stuttometer {

inline constexpr double MIN_ATTRIBUTION_CONFIDENCE = 0.30;

struct CorrelateOptions {
    double window_pre_ms{250.0};
    double window_post_ms{30.0};
    double present_threshold_ms{DEFAULT_60HZ_VBLANK_MS};
    double hardware_vblank_ms{0.0};
    std::string provider_tier{"standard"};
    bool redact{false};
    double judder_swing_ratio{0.50};
    bool enable_transition_salience{false};
    uint32_t dwm_pid{0};
    double correlation_post_ms{-1.0};
};

struct CorrelatorThresholds {
    uint32_t dpc_threshold_us{1000};       // 1.0 ms
    uint32_t isr_threshold_us{500};        // 0.5 ms
    uint32_t disk_threshold_ms{20};        // 20 ms
    uint32_t cswitch_preempt_ms{5};        // 5 ms
    double smi_severity_threshold_ms{33.3};// 33.3 ms (~2 frames at 60Hz)
    bool auto_scale_smi{true};             // Auto-scale SMI severity threshold to 2x cadence/vblank
    uint32_t pagefault_threshold_ms{1};    // 1 ms
    uint32_t antimalware_threshold_ms{5};  // 5 ms
    uint32_t d3d12_pso_threshold_ms{5};    // 5 ms
    uint32_t vram_demoted_threshold_mb{8}; // 8 MB
    uint32_t mem_alloc_threshold_mb{16};   // 16 MB
    uint32_t mem_trim_threshold_mb{4};     // 4 MB
    uint32_t mem_physical_latency_us{1000};// 1000 us (1 ms)
    uint32_t dwm_min_missed_vblanks{2};    // Minimum missed vblanks for DWM_GLITCH correlation
};

struct ProviderContext {
    bool kernel_dpc_active{true};
    bool kernel_disk_active{true};
    bool kernel_cswitch_active{true};
    bool user_dxgi_active{true};
    bool user_audio_active{true};
    bool user_dxgkrnl_active{true};
    bool user_dwm_active{true};
    bool kernel_pagefault_active{true};
    bool user_processor_power_active{true};
    bool user_antimalware_active{true};
    bool user_d3d12_active{true};
    bool user_vram_paging_active{true};
    bool kernel_memory_active{true};
    uint32_t etw_events_lost{0};
    uint32_t etw_buffers_lost{0};
    uint32_t etw_events_lost_delta{0};
    uint32_t etw_buffers_lost_delta{0};
};

namespace tier_detail {
[[nodiscard]] constexpr bool ascii_iequals(std::string_view a, std::string_view b) noexcept {
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); ++i) {
        const char ca = (a[i] >= 'A' && a[i] <= 'Z') ? static_cast<char>(a[i] + ('a' - 'A')) : a[i];
        const char cb = (b[i] >= 'A' && b[i] <= 'Z') ? static_cast<char>(b[i] + ('a' - 'A')) : b[i];
        if (ca != cb) return false;
    }
    return true;
}
} // namespace tier_detail

[[nodiscard]] constexpr bool is_minimal_provider_tier(std::string_view tier) noexcept {
    return tier_detail::ascii_iequals(tier, "minimal");
}

[[nodiscard]] constexpr bool is_standard_provider_tier(std::string_view tier) noexcept {
    return tier_detail::ascii_iequals(tier, "standard");
}

[[nodiscard]] constexpr bool is_full_provider_tier(std::string_view tier) noexcept {
    return tier_detail::ascii_iequals(tier, "full") || tier_detail::ascii_iequals(tier, "extended");
}

[[nodiscard]] constexpr bool is_kernel_etw_degraded(
    const ProviderContext& ctx, std::string_view tier
) noexcept {
    return !is_minimal_provider_tier(tier) &&
           !ctx.kernel_dpc_active &&
           !ctx.kernel_disk_active &&
           !ctx.kernel_cswitch_active &&
           !ctx.kernel_pagefault_active;
}

struct ConfidenceFactors {
    double duration_severity{0.0};
    double core_affinity_match{0.0};
    double temporal_proximity{0.0};
};

struct EvidenceItem {
    std::string event_type;
    std::string driver_module;
    std::string routine_address;
    uint32_t duration_us{0};
    uint8_t cpu_core{0};
    double offset_from_trigger_ms{0.0};
    std::string extra_info;
    uint32_t secondary_tid{0};
    uint32_t secondary_pid{0};
    uint32_t pid{0}; // Originating/culprit process ID
    bool is_initiation{false}; // In-memory only: true for CSwitch initiation records (pid = preemptor, secondary_pid = victim)
};

struct Diagnosis {
    uint32_t rank{1};
    std::string hypothesis;
    double confidence{0.0};
    std::string summary;
    ConfidenceFactors factors;
    std::vector<EvidenceItem> evidence;
};

struct EventCategoryCounts {
    uint64_t dxgi{0};
    uint64_t audio{0};
    uint64_t dpc{0};
    uint64_t isr{0};
    uint64_t disk{0};
    uint64_t cswitch{0};
    uint64_t profile{0};
    uint64_t dxgkrnl_mmioflip{0};
    uint64_t dxgkrnl_present{0};
    uint64_t dxgkrnl_vsyncdpc{0};
    uint64_t dwm_glitch{0};
    uint64_t page_fault{0};
    uint64_t thermal_throttle{0};
    uint64_t antimalware_scan{0};
    uint64_t d3d12_pso_create{0};
    uint64_t dxgkrnl_vram_paging{0};
    uint64_t mem_virtual_alloc{0};
    uint64_t mem_working_set_trim{0};
    uint64_t mem_physical_alloc{0};
};

struct FrameTimelinePoint {
    uint32_t frame_index{0};           // Sequential 0-based index [0, N-1] in retained window
    int32_t relative_index{0};         // Authoritative index relative to anchor frame (0 = anchor/trigger frame)
    uint64_t qpc_timestamp{0};         // Raw QPC timestamp of Present Stop
    double duration_ms{0.0};           // Effective frame duration in ms
    double offset_from_trigger_ms{0.0};// Signed offset from trigger QPC in ms
    bool is_trigger_frame{false};      // True specifically for the frame that tripped the trigger
    bool is_pacing_stall{false};       // True if duration_ms >= baseline pacing threshold (requires baseline_avg_ms > 0)
    bool is_relative_spike{false};     // True if duration_ms >= present_threshold_ms (relative/display spike)
};

enum class AttributionTag {
    GAME_ENGINE,          // Stall inside target game process / render thread / GPU pipeline
    DWM_COMPOSITION,      // DWM compositor dropped frame or flip stall
    EXTERNAL_CONTENTION,  // System / driver contention (DPC, Antimalware, Page Fault, CSwitch)
    UNKNOWN
};

enum class MetricSeverity : uint8_t { NORMAL = 0, WARNING = 1, DANGER = 2 };

[[nodiscard]] inline MetricSeverity compute_duration_severity_fallback(
    double duration_ms, double ref_ms = DEFAULT_60HZ_VBLANK_MS
) noexcept {
    const double ref = (ref_ms > 0.0) ? ref_ms : DEFAULT_60HZ_VBLANK_MS;
    // Allow 0.05ms tolerance for rounding of 60Hz interval (16.67 vs 16.6667ms)
    if (duration_ms + 0.05 >= (3.0 * ref)) return MetricSeverity::DANGER;
    if (duration_ms + 0.05 >= (1.5 * ref)) return MetricSeverity::WARNING;
    return MetricSeverity::NORMAL;
}

[[nodiscard]] constexpr inline bool meets_min_severity(
    MetricSeverity trigger_sev, ReportSeverity min_sev
) noexcept {
    switch (min_sev) {
        case ReportSeverity::ALL:     return true;
        case ReportSeverity::WARNING: return trigger_sev >= MetricSeverity::WARNING;
        case ReportSeverity::DANGER:  return trigger_sev >= MetricSeverity::DANGER;
    }
    return true;
}

[[nodiscard]] AttributionTag attribution_tag_for_hypothesis(std::string_view hypothesis) noexcept;
[[nodiscard]] MetricSeverity classify_severity(const TriggerInfo& trigger, double vblank_interval_ms = DEFAULT_60HZ_VBLANK_MS) noexcept;

constexpr std::string_view attribution_to_string(AttributionTag tag) noexcept {
    switch (tag) {
        case AttributionTag::GAME_ENGINE: return "GAME_ENGINE";
        case AttributionTag::DWM_COMPOSITION: return "DWM_COMPOSITION";
        case AttributionTag::EXTERNAL_CONTENTION: return "EXTERNAL_CONTENTION";
        case AttributionTag::UNKNOWN: return "UNKNOWN";
    }
    return "UNKNOWN";
}

inline std::string attribution_to_std_string(AttributionTag tag) {
    return std::string(attribution_to_string(tag));
}

struct AttributionResult {
    AttributionTag tag{AttributionTag::UNKNOWN};
    uint32_t pid{0};
    std::string process;
    bool redacted{false};
};

enum class EventContextClass : uint8_t {
    UNCLASSIFIED     = 0,
    GAMEPLAY         = 1,
    STATE_TRANSITION = 2,
    LOADING_SCREEN   = 3
};

constexpr std::string_view event_context_class_to_string(EventContextClass c) noexcept {
    switch (c) {
        case EventContextClass::GAMEPLAY:         return "GAMEPLAY";
        case EventContextClass::STATE_TRANSITION: return "STATE_TRANSITION";
        case EventContextClass::LOADING_SCREEN:   return "LOADING_SCREEN";
        case EventContextClass::UNCLASSIFIED:
        default:                                  return "UNCLASSIFIED";
    }
}

struct EventContextInfo {
    EventContextClass classification{EventContextClass::UNCLASSIFIED};
    double confidence{0.0};
    bool policy_applied{false};

    // Telemetry and calibration signals
    uint32_t post_frame_samples{0};
    double post_median_ms{0.0};
    double post_dispersion{0.0}; // MAD / median
    double pre_baseline_ms{0.0};
    // Read+write disk totals retained for schema continuity; S2 burst & heavy-IO bonus evaluate reads only.
    uint32_t disk_event_count{0};
    uint64_t disk_total_bytes{0};
    uint32_t disk_post_count{0};
    uint64_t disk_post_bytes{0};
    double voluntary_wait_fraction{0.0};
    bool voluntary_available{false};
    bool present_mode_changed{false};
    bool impulse_confirmed{false};
    bool stutter_evidence_dominant{false};
};

[[nodiscard]] constexpr bool should_suppress_event_context(const EventContextInfo& info) noexcept {
    return info.policy_applied &&
           (info.classification == EventContextClass::LOADING_SCREEN ||
            info.classification == EventContextClass::STATE_TRANSITION);
}

struct DiagnosticReport {
    std::string schema_version{"1.6"};
    std::string tool_version{TOOL_VERSION};
    std::string timestamp_utc;
    TriggerInfo trigger;
    std::string target_process;

    double window_pre_ms{250.0};
    double window_post_ms{30.0};
    double present_threshold_ms{DEFAULT_60HZ_VBLANK_MS};
    double hardware_vblank_ms{0.0};
    std::string provider_tier{"standard"};
    bool redacted{false};
    uint64_t qpc_frequency{0};

    ProviderContext provider_context;
    CorrelatorThresholds thresholds;

    std::vector<Diagnosis> diagnoses;
    EventCategoryCounts event_counts;

    AttributionTag attribution{AttributionTag::UNKNOWN};
    uint32_t attribution_pid{0};
    std::string attribution_process;
    bool attribution_redacted{false};

    std::vector<FrameTimelinePoint> frame_timeline;
    static constexpr size_t MAX_TIMELINE_POINTS = 1024;

    size_t total_events{0};
    uint64_t dropped_events{0};
    uint64_t producer_dropped_events{0};
    uint64_t unpaired_evictions{0};
    uint64_t insertion_failures{0};
    uint32_t etw_events_lost{0};
    uint32_t etw_buffers_lost{0};

    EventContextInfo event_context;
};

[[nodiscard]] inline bool is_kernel_etw_degraded(const DiagnosticReport& report) noexcept {
    return is_kernel_etw_degraded(report.provider_context, report.provider_tier);
}

// Pure function for attribution calculation and deterministic testing
AttributionResult compute_attribution(
    const DiagnosticReport& report,
    uint32_t cached_dwm_pid
);

// Interface for resolving hashed Antimalware scan path tokens (no <windows.h> dependency).
class AntimalwarePathResolver {
public:
    virtual ~AntimalwarePathResolver() = default;
    [[nodiscard]] virtual bool resolve(
        uint64_t path_token,
        uint64_t expected_qpc,
        wchar_t (&out_path)[260]
    ) const noexcept = 0;
};

class CorrelationEngine {
public:
    explicit CorrelationEngine(
        const DriverSymbolResolver& driver_resolver,
        const CorrelatorThresholds& thresholds = CorrelatorThresholds{},
        const AntimalwarePathResolver* path_resolver = nullptr
    );
    ~CorrelationEngine() = default;

    // Modern signature with bundled CorrelateOptions
    DiagnosticReport correlate(
        const std::vector<EtwEventRecord>& snapshot,
        const TriggerInfo& trigger,
        uint64_t qpc_freq,
        const CorrelateOptions& options,
        const ProviderContext& provider_ctx = ProviderContext{},
        uint64_t dropped_events = 0,
        uint64_t unpaired_evictions = 0,
        uint64_t insertion_failures = 0,
        uint64_t producer_dropped_events = 0
    ) const;

    // Backward-compatible overload for existing tests
    DiagnosticReport correlate(
        const std::vector<EtwEventRecord>& snapshot,
        const TriggerInfo& trigger,
        uint64_t qpc_freq,
        const ProviderContext& provider_ctx = ProviderContext{},
        uint64_t dropped_events = 0,
        uint64_t unpaired_evictions = 0,
        uint64_t insertion_failures = 0,
        uint64_t producer_dropped_events = 0
    ) const;

    // Candidate tracking structures for correlation analysis
    struct DpcCandidate { EtwEventRecord record; double offset_ms{0.0}; std::string driver_name; };
    struct DiskCandidate { EtwEventRecord record; double offset_ms{0.0}; };
    struct CSwitchCandidate { EtwEventRecord record; double offset_ms{0.0}; bool is_resumption{true}; };
    struct DwmCandidate { EtwEventRecord record; double offset_ms{0.0}; };
    struct PageFaultCandidate { EtwEventRecord record; double offset_ms{0.0}; };
    struct AntimalwareCandidate { EtwEventRecord record; double offset_ms{0.0}; };
    struct D3D12PsoCandidate { EtwEventRecord record; double offset_ms{0.0}; };
    struct VramPagingCandidate { EtwEventRecord record; double offset_ms{0.0}; };
    struct MemVirtualAllocCandidate { EtwEventRecord record; double offset_ms{0.0}; };
    struct MemTrimCandidate { EtwEventRecord record; double offset_ms{0.0}; };
    struct MemPhysicalAllocCandidate { EtwEventRecord record; double offset_ms{0.0}; };

private:
    EventContextInfo classify_event_context(
        const DiagnosticReport& report,
        const std::vector<EtwEventRecord>& snapshot,
        const CorrelateOptions& options,
        const ProviderContext& provider_ctx
    ) const;

    const DriverSymbolResolver& driver_resolver_;
    const CorrelatorThresholds thresholds_;
    const AntimalwarePathResolver* path_resolver_{nullptr};
    uint32_t cached_dwm_pid_{0};
};

} // namespace stuttometer

