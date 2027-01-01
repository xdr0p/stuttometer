#pragma once

#include <cstddef>
#include <cstdint>
#include <atomic>
#include <memory>
#include <string>
#include <vector>
#include <deque>
#include <unordered_map>
#include <mutex>
#include "constants.hpp"
#include "correlator.hpp"
#include "privilege_utils.hpp"
#include "frame_pacing_tracker.hpp"

namespace stuttometer {

namespace bench_tuning {
    inline constexpr double   FALLBACK_PASS1_SANITY_MS      = 100.0;
    inline constexpr double   FALLBACK_PASS2_MEDIAN_FACTOR  = 1.4;
    inline constexpr uint64_t FALLBACK_MIN_SAMPLES          = 8;
    inline constexpr size_t   FALLBACK_WINDOW_SIZE          = 64;

    // Periodic / regular-interval trend detection tuning (post-capture analysis)
    inline constexpr size_t   PERIODIC_MAX_TIMESTAMPS         = 512;
    inline constexpr size_t   PERIODIC_MIN_EVENTS             = 4;
    inline constexpr size_t   PERIODIC_MIN_MATCHES            = 4;
    inline constexpr size_t   PERIODIC_MAX_PAIR_HOP           = 32;
    inline constexpr size_t   PERIODIC_ALL_PAIRS_LIMIT        = 64;
    inline constexpr size_t   PERIODIC_MAX_CLUSTERS           = 16;
    inline constexpr size_t   PERIODIC_MAX_ANCHORS            = 12;
    inline constexpr double   PERIODIC_MIN_PERIOD_SEC         = 3.0;
    inline constexpr double   PERIODIC_MAX_PERIOD_SEC         = 3600.0;
    inline constexpr double   PERIODIC_REL_TOLERANCE          = 0.06;
    inline constexpr double   PERIODIC_ABS_TOLERANCE_FLOOR_S  = 0.25;
    inline constexpr double   PERIODIC_ABS_TOLERANCE_CAP_S    = 4.0;
    inline constexpr double   PERIODIC_MIN_CYCLE_OCCUPANCY    = 0.40;
    inline constexpr uint32_t PERIODIC_MIN_ADJACENT_PAIRS     = 2;
    inline constexpr double   PERIODIC_MIN_MATCH_FRACTION     = 0.35;
    inline constexpr double   PERIODIC_MIN_MATCH_FRACTION_HI  = 0.25;
    inline constexpr size_t   PERIODIC_HIGH_MATCH_COUNT       = 6;
    inline constexpr double   PERIODIC_MAX_ADJUSTED_PVALUE    = 0.01;
    inline constexpr uint32_t PERIODIC_MAX_HARMONIC_DESCENT   = 4;
}

enum class BindingFloorSource : uint8_t {
    NONE    = 0,
    DYNAMIC = 1,
    STATIC  = 2
};

inline std::string_view binding_floor_source_to_string(BindingFloorSource src) noexcept {
    switch (src) {
        case BindingFloorSource::DYNAMIC: return "dynamic";
        case BindingFloorSource::STATIC:  return "static";
        case BindingFloorSource::NONE:
        default:                          return "none";
    }
}

// FrameSlot::flags bits
inline constexpr uint8_t FRAME_FLAG_UNFOCUSED = 0x01;

// 64-byte cache-line aligned seqlock slot (C++20 data-race-free Boehm seqlock)
struct alignas(64) FrameSlot {
    std::atomic<uint64_t> sequence{0};      // 8 bytes (offset 0..7)  - even = published, odd = writing
    std::atomic<uint64_t> duration_bits{0}; // 8 bytes (offset 8..15) - IEEE-754 double via std::bit_cast
    std::atomic<uint64_t> timestamp_qpc{0}; // 8 bytes (offset 16..23)
    std::atomic<uint32_t> epoch{0};         // 4 bytes (offset 24..27)
    std::atomic<uint8_t>  flags{0};         // 1 byte  (offset 28)    - FRAME_FLAG_* bitmask
    uint8_t _pad[35]{0};                    // 35 bytes (offset 29..63) - explicit padding to 64 bytes
};
static_assert(sizeof(FrameSlot) == 64, "FrameSlot must be strictly 64 bytes (1 cache line)");
static_assert(alignof(FrameSlot) == 64, "FrameSlot must be 64-byte aligned");
static_assert(offsetof(FrameSlot, duration_bits) == 8, "FrameSlot::duration_bits offset must be 8");
static_assert(offsetof(FrameSlot, timestamp_qpc) == 16, "FrameSlot::timestamp_qpc offset must be 16");
static_assert(offsetof(FrameSlot, epoch) == 24, "FrameSlot::epoch offset must be 24");
static_assert(offsetof(FrameSlot, flags) == 28, "FrameSlot::flags offset must remain 28");
static_assert(sizeof(double) == sizeof(uint64_t), "double must be 64-bit IEEE-754 for std::bit_cast");
static_assert(std::atomic<uint64_t>::is_always_lock_free, "64-bit atomics must be lock-free");
static_assert(std::atomic<uint32_t>::is_always_lock_free, "32-bit atomics must be lock-free");
static_assert(std::atomic<uint8_t>::is_always_lock_free, "8-bit atomics must be lock-free");

struct FrametimePercentiles {
    double avg_fps{0.0};
    double p99_frametime_ms{0.0};
    double low_1pct_fps{0.0};
    double p999_frametime_ms{0.0};
    double low_01pct_fps{0.0};
    double max_frametime_ms{0.0};
};

struct HypothesisAttributionStat {
    std::string hypothesis;
    std::string top_driver_module;
    std::string top_driver; // backward-compatibility alias for top_driver_module
    uint32_t count{0};
    double total_stall_ms{0.0};
    double avg_confidence_pct{0.0};
    double stall_pct{0.0};
};

struct TagAttributionStat {
    AttributionTag tag{AttributionTag::UNKNOWN};
    uint32_t count{0};
    double total_stall_ms{0.0};
    double stall_pct{0.0};
};

struct PeriodicTrend {
    bool     detected{false};
    double   interval_sec{0.0};
    double   jitter_sec{0.0};
    uint32_t matched_count{0};
    uint32_t total_count{0};
    double   confidence{0.0};
};

struct BenchmarkSummary {
    std::string target_process;
    uint32_t target_pid{0};
    double duration_ms{0.0};
    uint64_t total_frames{0};
    uint64_t stutters_detected{0};
    uint64_t audio_glitches_detected{0};
    uint64_t minor_stutters{0};
    double minor_stall_ms{0.0};
    uint64_t suppressed_transitions{0};
    uint64_t total_triggers{0};
    uint64_t dropped_pause_frames{0};
    uint64_t unfocused_frames_excluded{0};
    FrametimePercentiles frametimes;
    std::vector<HypothesisAttributionStat> culprits; // Top 5 + "Other"
    std::vector<TagAttributionStat> tag_stats;
    double net_stall_ms{0.0};
    double worst_stutter_ms{0.0};
    std::string worst_stutter_hypothesis;
    uint64_t judder_episodes{0};
    double   judder_total_span_ms{0.0};
    double   worst_judder_span_ms{0.0};
    bool redacted{false};

    // is_monitor_all: true when no target PID is currently attached (target_pid == 0),
    // which covers both true Monitor-All mode and waiting-by-name mode before target launch.
    bool is_monitor_all{false};
    CaptureMode capture_mode{CaptureMode::UNSPECIFIED};

    [[nodiscard]] constexpr CaptureMode effective_capture_mode() const noexcept {
        if (capture_mode != CaptureMode::UNSPECIFIED) {
            return capture_mode;
        }
        return is_monitor_all ? CaptureMode::MONITOR_ALL : CaptureMode::TARGETED;
    }
    PacingProfile pacing_profile{PacingProfile::AUTO_ADAPTIVE};
    double rolling_baseline_ms{0.0};
    double rolling_fps{0.0};
    double estimated_dynamic_floor_ms{0.0};
    double static_floor_ms{0.0};
    double estimated_binding_floor_ms{0.0};
    BindingFloorSource binding_floor_source{BindingFloorSource::NONE};
    uint8_t detected_fg_multiplier{0};
    PeriodicTrend periodic_trend{};

    std::string to_json() const;
    std::string to_markdown() const;
};

namespace benchmark_detail {
    [[nodiscard]] constexpr inline uint64_t pack_target_state(uint32_t pid, uint32_t epoch) noexcept {
        return (static_cast<uint64_t>(pid) << 32) | static_cast<uint64_t>(epoch);
    }
    [[nodiscard]] constexpr inline uint32_t unpack_pid(uint64_t packed) noexcept {
        return static_cast<uint32_t>(packed >> 32);
    }
    [[nodiscard]] constexpr inline uint32_t unpack_epoch(uint64_t packed) noexcept {
        return static_cast<uint32_t>(packed & 0xFFFFFFFFULL);
    }
} // namespace benchmark_detail

class SessionBenchmark {
public:
    static constexpr size_t RING_CAPACITY = 262144;

    explicit SessionBenchmark(uint64_t qpc_freq);
    ~SessionBenchmark() = default;

    // Non-copyable, non-movable
    SessionBenchmark(const SessionBenchmark&) = delete;
    SessionBenchmark& operator=(const SessionBenchmark&) = delete;
    SessionBenchmark(SessionBenchmark&&) = delete;
    SessionBenchmark& operator=(SessionBenchmark&&) = delete;

    void ingest_frame(uint32_t pid, double duration_ms, uint64_t timestamp_qpc) noexcept;
    void set_target_foreground(bool is_fg, bool latch_ever_focused = true, uint32_t expected_pid = 0) noexcept;
    void ingest_report(const DiagnosticReport& report);
    void ingest_filtered_event(double duration_ms) noexcept;
    void ingest_filtered_event(uint32_t pid, double duration_ms, TriggerReason reason = TriggerReason::NONE) noexcept;

    void set_pacing_context(
        PacingProfile profile,
        double present_threshold_ms,
        double spike_multiplier,
        double min_spike_delta_ms,
        FrameTriggerMode mode = FrameTriggerMode::HYBRID
    ) noexcept;

    void update_pacing_telemetry(
        double baseline_ms,
        double effective_mult,
        double effective_delta,
        uint8_t fg_multiplier = 0
    ) noexcept;

    BenchmarkSummary get_summary(bool redact = false) const;
    void freeze_duration() noexcept;
    void reset();
    void retarget(uint32_t new_pid, CaptureMode mode = CaptureMode::UNSPECIFIED);

private:
    void clear_attribution_locked(uint32_t next_epoch);
    void add_minor_stall_us(uint32_t current_epoch, uint64_t add_us) noexcept;

    // Member declaration order matching constructor initializer list
    const uint64_t qpc_freq_;
    // scratch_buffer_ is a shared reusable buffer to avoid per-call allocations.
    // Concurrency contract: accessed ONLY from within get_summary(), which holds
    // summary_mutex_ for its full duration. If get_summary() is ever called from
    // multiple threads concurrently, this buffer must move to thread-local storage
    // or the lock scope must be widened accordingly.
    const std::unique_ptr<double[]> scratch_buffer_;

    // Ring buffer
    const std::unique_ptr<FrameSlot[]> ring_;

    // Lock-free ring tracking & epoch
    alignas(64) std::atomic<uint64_t> head_{0};
    alignas(64) std::atomic<uint64_t> epoch_start_head_{0};
    // Indivisible 64-bit target state: High 32 bits = target_pid, Low 32 bits = epoch
    std::atomic<uint64_t> target_state_{0};
    // Note N-2: Uses GetTickCount64() with ~10-16ms resolution, sufficient for MM:SS display
    // Packed start tick state: [epoch (22 bits)][tick_ms (42 bits)]
    alignas(64) std::atomic<uint64_t> start_tick_state_{0};
    std::atomic<uint64_t> session_end_tick_ms_{0};
    // Packed total frames state: [epoch (24 bits)][count (40 bits)]
    std::atomic<uint64_t> total_frames_state_{0};
    // Packed max frametime state: [epoch (32 bits)][dur_us (32 bits)]
    std::atomic<uint64_t> max_frametime_state_{0};
    // Packed focused-only frames state: [epoch (24 bits)][count (40 bits)]
    alignas(64) std::atomic<uint64_t> focused_frames_state_{0};
    // Packed unfocused-only frames state: [epoch (24 bits)][count (40 bits)] (eliminates cross-counter subtraction race)
    std::atomic<uint64_t> unfocused_frames_state_{0};
    // Packed focused-only max frametime state: [epoch (32 bits)][dur_us (32 bits)]
    std::atomic<uint64_t> focused_max_frametime_state_{0};
    std::atomic<uint64_t> dropped_pause_frames_{0};

    // Read-mostly foreground state packed with epoch: [epoch (32 bits)][ever_focused (bit 1)][is_fg (bit 0)]
    static constexpr uint64_t FG_BIT_IS_FG        = 1ULL << 0;
    static constexpr uint64_t FG_BIT_EVER_FOCUSED = 1ULL << 1;
    [[nodiscard]] static constexpr uint64_t pack_fg_state(uint32_t epoch, bool is_fg, bool ever_focused) noexcept {
        return (static_cast<uint64_t>(epoch) << 32) |
               (ever_focused ? FG_BIT_EVER_FOCUSED : 0ULL) |
               (is_fg ? FG_BIT_IS_FG : 0ULL);
    }
    alignas(64) std::atomic<uint64_t> fg_state_{FG_BIT_IS_FG}; // epoch=0, is_fg=true, ever_focused=false

    // Pacing context & live telemetry (isolated onto its own cache line)
    alignas(64) std::atomic<PacingProfile> pacing_profile_{PacingProfile::AUTO_ADAPTIVE};
    std::atomic<FrameTriggerMode> trigger_mode_{FrameTriggerMode::HYBRID};
    std::atomic<double> present_threshold_ms_{DEFAULT_60HZ_VBLANK_MS};
    std::atomic<double> spike_multiplier_{2.0};
    std::atomic<double> min_spike_delta_ms_{4.0};
    std::atomic<uint64_t> telemetry_seq_{0};
    std::atomic<bool> has_live_telemetry_{false};
    std::atomic<uint32_t> live_telemetry_epoch_{0};
    std::atomic<uint8_t> live_fg_multiplier_{0};
    std::atomic<double> live_baseline_ms_{0.0};
    std::atomic<double> live_effective_mult_{2.0};
    std::atomic<double> live_effective_delta_{4.0};

    // Concurrency control:
    // summary_mutex_ guards get_summary execution, scratch_buffer_, capture_mode_, and cached periodic trend
    // attribution_mutex_ guards cumulative culprit statistics and spike_timestamps_qpc_
    mutable std::mutex summary_mutex_;
    mutable std::mutex attribution_mutex_;
    CaptureMode capture_mode_{CaptureMode::MONITOR_ALL};
    mutable bool cached_periodic_valid_{false};
    mutable uint64_t cached_periodic_epoch_{0};
    mutable PeriodicTrend cached_periodic_trend_{};

    // Attribution stats (guarded by attribution_mutex_)
    struct HypothesisRecord {
        std::string hypothesis;
        uint32_t count{0};
        double total_stall_ms{0.0};
        double total_confidence{0.0};
        std::unordered_map<std::string, uint32_t> driver_counts;
    };
    std::unordered_map<std::string, HypothesisRecord> hypothesis_stats_;
    std::unordered_map<AttributionTag, TagAttributionStat> tag_stats_;
    uint64_t stutters_detected_{0};
    uint64_t audio_glitches_detected_{0};
    uint64_t suppressed_transitions_{0};
    std::atomic<uint64_t> minor_stutters_{0};
    std::atomic<uint64_t> minor_stall_us_{0};
    double net_stall_ms_{0.0};
    double attributed_stall_ms_{0.0};
    double worst_stutter_ms_{0.0};
    std::string worst_stutter_hypothesis_;
    uint64_t judder_episodes_{0};
    double   judder_total_span_ms_{0.0};
    double   worst_judder_span_ms_{0.0};
    // Monotonically incremented whenever spike_timestamps_qpc_ changes (push or clear).
    // Never reset to 0, preventing ABA across concurrent get_summary() / reset() calls.
    // Note: includes WARNING+ DWM_GLITCH and frame stutters; excludes AUDIO_GLITCH,
    // CADENCE_JUDDER, NORMAL minor events, and suppressed transitions.
    std::deque<uint64_t> spike_timestamps_qpc_;
    std::atomic<uint64_t> spike_timestamps_epoch_{0};
    std::string target_process_;
};

} // namespace stuttometer
