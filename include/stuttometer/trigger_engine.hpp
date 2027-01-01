#pragma once

#include <string>
#include <cstdint>
#include <atomic>
#include <string_view>
#include "frame_pacing_tracker.hpp"
#include "constants.hpp"
#include "fixed_table.hpp"
#include "internal/set_associative_cache.hpp"
#include "filtered_event_ring.hpp"
#include "stuttometer/internal/transition_thresholds.hpp"

namespace stuttometer {

class SessionBenchmark;

enum class TriggerSource : uint8_t {
    NONE                  = 0,
    DXGI_PRESENT_STUTTER  = 1,
    AUDIO_GLITCH          = 2,
    MANUAL                = 3,
    KERNEL_FRAME_STALL    = 4,
    DWM_GLITCH            = 5,
    FRAME_PACING_JUDDER   = 6
};

inline std::string_view trigger_source_to_string(TriggerSource src) noexcept {
    switch (src) {
        case TriggerSource::DXGI_PRESENT_STUTTER: return "DXGI_PRESENT_STUTTER";
        case TriggerSource::AUDIO_GLITCH:         return "AUDIO_GLITCH";
        case TriggerSource::MANUAL:               return "MANUAL";
        case TriggerSource::KERNEL_FRAME_STALL:   return "KERNEL_FRAME_STALL";
        case TriggerSource::DWM_GLITCH:           return "DWM_GLITCH";
        case TriggerSource::FRAME_PACING_JUDDER:  return "FRAME_PACING_JUDDER";
        default:                                  return "NONE";
    }
}

[[nodiscard]] constexpr inline TriggerSource resolve_trigger_source(
    TriggerReason reason,
    TriggerSource default_src
) noexcept {
    return (reason == TriggerReason::CADENCE_JUDDER)
        ? TriggerSource::FRAME_PACING_JUDDER
        : default_src;
}

enum class TriggerState : uint8_t {
    ARMED           = 0,
    CLAIMED         = 1,
    COLLECTING_POST = 2,
    FROZEN          = 3,
    COOLDOWN        = 4
};

enum class CaptureMode : uint8_t {
    MONITOR_ALL         = 0,
    TARGETED            = 1,
    WAITING_FOR_PROCESS = 2,
    UNSPECIFIED         = 3 // Internal default for manual struct construction / optional args
};

[[nodiscard]] constexpr inline std::string_view capture_mode_to_string(CaptureMode m) noexcept {
    switch (m) {
        case CaptureMode::MONITOR_ALL:         return "monitor_all";
        case CaptureMode::TARGETED:            return "targeted";
        case CaptureMode::WAITING_FOR_PROCESS: return "waiting_for_process";
        case CaptureMode::UNSPECIFIED:
        default:                               return "monitor_all";
    }
}

// POD trivially-copyable trigger record with explicit 8-byte alignment ordering
struct TriggerInfo {
    uint64_t trigger_timestamp_qpc{0};  // offset  0, size 8
    double   duration_ms{0.0};          // offset  8, size 8
    double   baseline_avg_ms{0.0};      // offset 16, size 8
    double   baseline_fps{0.0};         // offset 24, size 8
    double   spike_ratio{0.0};          // offset 32, size 8
    uint32_t glitch_count{0};           // offset 40, size 4
    uint32_t target_pid{0};             // offset 44, size 4
    uint32_t target_tid{0};             // offset 48, size 4
    TriggerSource source{TriggerSource::NONE};   // offset 52, size 1
    TriggerReason reason{TriggerReason::NONE};   // offset 53, size 1
    uint8_t  cpu_index{0};              // offset 54, size 1
    uint8_t  _pad1{0};                  // offset 55, size 1 (alignment padding, must be zero)
    uint16_t judder_alternations{0};    // offset 56, size 2
    uint16_t judder_max_swing_q100{0};  // offset 58, size 2 (ratio * 100)
    uint32_t audio_origin_pid{0};       // offset 60, size 4 (originating PID for AUDIO_GLITCH triggers)
};

static_assert(sizeof(TriggerInfo) == 64, "TriggerInfo must be exactly 64 bytes");
static_assert(alignof(TriggerInfo) == 8, "TriggerInfo must be 8-byte aligned");
static_assert(offsetof(TriggerInfo, _pad1) == 55, "TriggerInfo::_pad1 must sit at offset 55");
static_assert(offsetof(TriggerInfo, judder_alternations) == 56);
static_assert(offsetof(TriggerInfo, judder_max_swing_q100) == 58);
static_assert(offsetof(TriggerInfo, audio_origin_pid) == 60);
static_assert(std::is_trivially_copyable_v<TriggerInfo>, "TriggerInfo must be trivially copyable");

// Low-level unfiltered engine configuration primitive.
// User-facing CLI and GUI sessions should seed defaults via apply_detection_preset()
// (BALANCED by default) rather than relying on these raw primitive defaults.
struct TriggerConfig {
    double window_pre_ms{250.0};
    double window_post_ms{30.0};
    double present_threshold_ms{DEFAULT_60HZ_VBLANK_MS};
    double vblank_interval_ms{0.0};
    bool audio_trigger_enabled{true};
    double cooldown_ms{1000.0};
    uint32_t target_pid{0};             // 0 = auto-detect / all
    std::string target_process_name;   // resolved at startup/background watcher

    // Frame Pacing & Dynamic Relative Trigger configuration
    FrameTriggerMode frame_trigger_mode{FrameTriggerMode::HYBRID};
    PacingProfile pacing_profile{PacingProfile::AUTO_ADAPTIVE};
    double spike_multiplier{2.0};
    double min_spike_delta_ms{4.0};
    bool enable_judder_detection{true};
    double judder_swing_ratio{pacing_tuning::DEFAULT_JUDDER_SWING_RATIO};

    // Preset & Filtering Additions
    ReportSeverity min_report_severity{ReportSeverity::ALL};  // flipped to WARNING by presets
    uint8_t  judder_min_alternations{5};
    uint8_t  dwm_min_missed_vblanks{1};
    uint8_t  kernel_frame_stall_min_missed_vblanks{1};
    bool     enable_relative_spike{true};
    bool     enable_kernel_frame_stall{true};
    bool     enable_dwm_glitch{true};
};

class TriggerEngine {
public:
    explicit TriggerEngine(const TriggerConfig& config, uint64_t qpc_freq);
    ~TriggerEngine() = default;

    // Evaluates DXGI present latency against dynamic baseline & static thresholds (lock-free, zero-allocation, noexcept)
    bool on_dxgi_present(uint32_t pid, uint32_t tid, double duration_ms, uint64_t timestamp_qpc, uint64_t stream_key = 0, uint8_t cpu_index = 0) noexcept;

    // Evaluates Kernel-level frame delivery latency against dynamic baseline & static thresholds (lock-free, zero-allocation, noexcept)
    bool on_kernel_frame_stall(uint32_t pid, uint32_t tid, double duration_ms, uint64_t timestamp_qpc, uint64_t stream_key = 0, uint8_t cpu_index = 0) noexcept;

    // Evaluates DWM composition glitch (lock-free, zero-allocation, noexcept)
    bool on_dwm_glitch(uint32_t pid, uint32_t tid, uint32_t missed_vblanks, double duration_ms, uint64_t timestamp_qpc, uint8_t cpu_index = 0, double event_vblank_ms = 0.0) noexcept;

    // Evaluates AudioGlitch event (lock-free, zero-allocation, noexcept)
    bool on_audio_glitch(uint32_t pid, uint32_t tid, uint32_t glitch_count, uint64_t timestamp_qpc, uint8_t cpu_index = 0) noexcept;

    // Polls the state machine (called exclusively from the single analysis/monitoring thread)
    // Contract: Exactly one consumer thread must poll poll_state() to maintain single-consumer state transitions.
    bool poll_state(uint64_t current_qpc, TriggerInfo& out_trigger, uint64_t& out_from_qpc, uint64_t& out_to_qpc);

    // Notifies that analysis/reporting is done, moving state to COOLDOWN (or ARMED when skip_cooldown is true)
    void on_report_completed(uint64_t current_qpc, bool skip_cooldown = false) noexcept;

    // Sets the benchmark sink for session pacing ingestion
    void set_benchmark_sink(SessionBenchmark* sink) noexcept {
        benchmark_sink_.store(sink, std::memory_order_release);
    }

    // Lock-free foreground state for unfocused/alt-tab pacing & trigger isolation.
    void set_target_foreground(bool is_fg, bool latch_ever_focused = true, uint32_t expected_pid = 0) noexcept;

    // Dynamically update the active target PID from the background watcher (indivisible 64-bit state)
    void update_target_pid(uint32_t pid, bool waiting_for_process = false) noexcept {
        while (target_transition_lock_.test_and_set(std::memory_order_acquire)) {
            cpu_pause();
        }
        const uint64_t prev = target_state_.load(std::memory_order_acquire);
        const uint32_t prev_pid = static_cast<uint32_t>(prev >> 32);
        const bool prev_waiting = (prev & 1ULL) != 0;

        const uint64_t val = (static_cast<uint64_t>(pid) << 32) | (waiting_for_process ? 1ULL : 0ULL);
        target_state_.store(val, std::memory_order_release);
        has_target_name_.store(waiting_for_process || pid != 0, std::memory_order_release);
        if (val != prev) {
            target_transition_epoch_.fetch_add(1, std::memory_order_release);
        }

        if (!prev_waiting && prev_pid != 0 && (waiting_for_process || prev_pid != pid)) {
            record_recent_detached_locked(prev_pid);
        }
        if (!waiting_for_process) {
            if (pid == 0) {
                clear_recent_detached_locked();
            } else {
                remove_recent_detached_locked(pid);
            }
        }
        on_target_changed(pid);
        target_transition_lock_.clear(std::memory_order_release);
    }

    // Atomically update target PID and target process name (precomputes UTF-16 name before locking)
    void update_target_pid_and_name(
        uint32_t pid,
        std::string_view process_name,
        bool waiting_for_process = false
    ) noexcept;

    // Synchronized target state transitions (bounded leaf spinlock; readers remain lock-free)
    bool try_attach_pid(uint32_t pid) noexcept;
    bool try_detach_pid(uint32_t pid) noexcept;
    bool on_process_launched(uint32_t pid, std::string_view process_name) noexcept;
    bool on_process_launched_utf16(uint32_t pid, std::wstring_view basename, uint64_t event_qpc = 0) noexcept;
    void on_process_terminated(uint32_t pid) noexcept;

    uint32_t active_target_pid() const noexcept {
        const uint64_t state = target_state_.load(std::memory_order_acquire);
        return static_cast<uint32_t>(state >> 32);
    }

    uint64_t target_transition_epoch() const noexcept {
        return target_transition_epoch_.load(std::memory_order_acquire);
    }

    void get_target_snapshot(uint32_t& out_pid, uint64_t& out_epoch) const noexcept;

    // Confirm-only reconciliation check: returns true strictly when engine is already attached to `pid`.
    // Never mutates waiting -> attached state (prevents dead-PID resurrection).
    bool confirm_attached_pid(uint32_t pid) const noexcept {
        if (pid == 0) return false;
        const uint64_t state = target_state_.load(std::memory_order_acquire);
        const uint32_t cur_pid = static_cast<uint32_t>(state >> 32);
        const bool waiting = (state & 1ULL) != 0;
        return !waiting && cur_pid == pid;
    }

    bool is_target_waiting() const noexcept {
        const uint64_t state = target_state_.load(std::memory_order_acquire);
        return (state & 1ULL) != 0;
    }

    [[nodiscard]] bool is_targeted_mode() const noexcept {
        const uint64_t state = target_state_.load(std::memory_order_acquire);
        const uint32_t pid = static_cast<uint32_t>(state >> 32);
        const bool waiting = (state & 1ULL) != 0;
        return pid != 0 || waiting || has_target_name_.load(std::memory_order_acquire);
    }

    [[nodiscard]] CaptureMode capture_mode() const noexcept {
        const uint64_t state = target_state_.load(std::memory_order_acquire);
        const uint32_t pid = static_cast<uint32_t>(state >> 32);
        const bool waiting = (state & 1ULL) != 0;
        if (pid != 0) return CaptureMode::TARGETED;
        if (waiting)  return CaptureMode::WAITING_FOR_PROCESS;
        return CaptureMode::MONITOR_ALL;
    }

    TriggerState current_state() const noexcept { return state_.load(std::memory_order_relaxed); }
    uint64_t suppressed_trigger_count() const noexcept { return suppressed_triggers_.load(std::memory_order_relaxed); }
    uint64_t filtered_reports() const noexcept {
        return filtered_reports_.load(std::memory_order_relaxed);
    }
    uint64_t filtered_stall_ms() const noexcept {
        return filtered_stall_us_.load(std::memory_order_relaxed) / 1000;
    }
    bool pop_filtered_event(FilteredEvent& out) noexcept {
        return filtered_events_.pop(out);
    }
    [[nodiscard]] double vblank_interval_ms() const noexcept {
        const double ov = vblank_override_ms_.load(std::memory_order_acquire);
        if (ov > 0.0) return ov;
        return (config_.vblank_interval_ms > 0.0)
            ? config_.vblank_interval_ms
            : DEFAULT_60HZ_VBLANK_MS;
    }
    [[nodiscard]] double present_threshold_ms() const noexcept {
        const double ov = present_threshold_override_ms_.load(std::memory_order_acquire);
        return (ov > 0.0) ? ov : config_.present_threshold_ms;
    }
    void update_display_timing(double vblank_ms, double present_threshold_ms_if_auto = 0.0) noexcept {
        if (vblank_ms > 0.0) {
            vblank_override_ms_.store(vblank_ms, std::memory_order_release);
        }
        if (present_threshold_ms_if_auto > 0.0) {
            present_threshold_override_ms_.store(present_threshold_ms_if_auto, std::memory_order_release);
        }
    }
    bool enable_relative_spike() const noexcept { return config_.enable_relative_spike; }
    bool enable_kernel_frame_stall() const noexcept { return config_.enable_kernel_frame_stall; }
    bool enable_dwm_glitch() const noexcept { return config_.enable_dwm_glitch; }

    void evict_stale_pacing_entries(uint64_t current_qpc, uint64_t max_age_qpc) noexcept {
        pacing_table_.erase_if([current_qpc, max_age_qpc](const RollingFrameStats& s) noexcept {
            // Age active episodes from episode start so a stalled stream still ages out at max_age_qpc.
            const uint64_t ts = (s.judder_episode_active == 1)
                ? s.judder_episode_start_qpc
                : s.last_frame_timestamp_qpc;
            return current_qpc > ts && (current_qpc - ts) > max_age_qpc;
        });
        dxgi_pid_timestamps_.erase_if([current_qpc, max_age_qpc](const DxgiPidObservation& obs) noexcept {
            return current_qpc > obs.last_qpc && (current_qpc - obs.last_qpc) > max_age_qpc;
        });
    }

    // Post-quiescence flush of any qualified open judder episodes remaining in pacing_table_.
    // STRICT INVARIANT: Invoke ONLY after session_mgr->stop() / end_capture() has joined or
    // drained user_consumer_thread_. Never call from ProcessWatcher or GUI threads while live.
    struct FlushedTrigger {
        TriggerInfo info{};
        uint64_t    from_qpc{0};
        uint64_t    to_qpc{0};
    };
    size_t flush_pending_judder_episodes(uint64_t end_qpc = 0) noexcept;
    size_t flush_pending_judder_episodes(
        uint64_t end_qpc,
        std::vector<FlushedTrigger>& out_triggers
    );

    // Test-only seam: must call reset_test_seams() prior to test scenarios that rely on these hooks
    void set_pause_after_claim_for_test(bool p) noexcept {
        pause_after_claim_for_test_.store(p, std::memory_order_release);
    }
    void set_pause_only_generation_for_test(uint64_t gen) noexcept {
        pause_only_generation_for_test_.store(gen, std::memory_order_release);
    }
    bool claim_phase_entered_for_test() const noexcept {
        return claim_phase_entered_for_test_.load(std::memory_order_acquire);
    }
    uint64_t current_claim_generation_for_test() const noexcept {
        return claim_generation_.load(std::memory_order_acquire);
    }
    void reset_test_seams() noexcept {
        // Note: claim_generation_ is monotonic and intentionally NOT reset.
        // Tests targeting a specific generation should use current_claim_generation_for_test() + 1.
        pause_after_claim_for_test_.store(false, std::memory_order_release);
        claim_phase_entered_for_test_.store(false, std::memory_order_release);
        pause_only_generation_for_test_.store(0, std::memory_order_release);
    }

    // Test-only seam: record_filtered_event wrapper for unit testing filtered event routing.
    void record_filtered_event_for_test(
        TriggerSource src,
        TriggerReason reason,
        double duration_ms,
        uint32_t pid = 0,
        uint32_t tid = 0,
        uint16_t judder_alternations = 0,
        uint16_t judder_max_swing_q100 = 0
    ) noexcept {
        record_filtered_event(src, reason, /*timestamp_qpc=*/0, duration_ms,
                              /*baseline_avg_ms=*/0.0, /*spike_ratio=*/1.0,
                              pid, tid, /*cpu_index=*/0, FilterKind::SEVERITY_GATE,
                              judder_alternations, judder_max_swing_q100);
    }

    // Test-only: returns the current rolling baseline for the specified stream key (or derived pid/tid).
    // Returns 0.0 if the stream is not present or has <1 sample. Not used in production.
    double current_stream_baseline_ms_for_test(uint64_t stream_key, uint32_t pid, uint32_t tid) const noexcept;

    // Test-only pacing table seams: must be used with a fresh TriggerEngine instance,
    // or against a stream key that the production code path under test does not touch.
    // Not reset by reset_test_seams().
    void inject_pacing_stats_for_test(uint64_t key, const RollingFrameStats& stats) noexcept {
        pacing_table_.insert(key, stats);
    }

    bool has_pacing_entry_for_test(uint64_t key) const noexcept {
        RollingFrameStats s{};
        return pacing_table_.peek(key, s);
    }

private:
    inline bool resolve_non_game_target_pid(uint32_t& out_effective_pid) const noexcept {
        const uint64_t target_state = target_state_.load(std::memory_order_acquire);
        if ((target_state & 1ULL) != 0) {
            return false;
        }
        out_effective_pid = static_cast<uint32_t>(target_state >> 32);
        return true;
    }

    static constexpr TriggerInfo make_trigger_info(
        TriggerSource src,
        TriggerReason reason,
        uint64_t timestamp_qpc,
        double duration_ms,
        uint32_t pid,
        uint32_t tid,
        uint8_t cpu_index,
        uint32_t glitch_count = 0,
        double baseline_avg_ms = 0.0,
        double baseline_fps = 0.0,
        double spike_ratio = 0.0,
        uint16_t judder_alternations = 0,
        uint16_t judder_max_swing_q100 = 0,
        uint32_t audio_origin_pid = 0
    ) noexcept {
        TriggerInfo info{};
        info.source = src;
        info.reason = reason;
        info.trigger_timestamp_qpc = timestamp_qpc;
        info.duration_ms = duration_ms;
        info.baseline_avg_ms = baseline_avg_ms;
        info.baseline_fps = baseline_fps;
        info.spike_ratio = spike_ratio;
        info.glitch_count = glitch_count;
        info.target_pid = pid;
        info.target_tid = tid;
        info.cpu_index = cpu_index;
        info.judder_alternations = judder_alternations;
        info.judder_max_swing_q100 = judder_max_swing_q100;
        info.audio_origin_pid = audio_origin_pid;
        return info;
    }

    inline bool should_trigger_on_process(uint32_t pid) const noexcept {
        const uint64_t state = target_state_.load(std::memory_order_acquire);
        const bool waiting = (state & 1ULL) != 0;
        if (waiting) {
            return false; // Process specified but not currently running -> suppress triggers
        }
        const uint32_t target = static_cast<uint32_t>(state >> 32);
        return (target == 0 || target == pid);
    }

    bool evaluate_frame_pacing_common(
        uint32_t pid,
        uint32_t tid,
        double duration_ms,
        uint64_t timestamp_qpc,
        uint64_t stream_key,
        FramePacingResult& out_pacing_res
    ) noexcept;

    bool initiate_trigger_atomic(
        TriggerSource src,
        TriggerReason reason,
        uint64_t timestamp_qpc,
        double duration_ms,
        uint32_t pid,
        uint32_t tid,
        uint8_t cpu_index,
        uint32_t glitch_count = 0,
        double baseline_avg_ms = 0.0,
        double baseline_fps = 0.0,
        double spike_ratio = 0.0,
        uint16_t judder_alternations = 0,
        uint16_t judder_max_swing_q100 = 0,
        uint32_t audio_origin_pid = 0
    ) noexcept;

    void record_filtered_event(
        TriggerSource src,
        TriggerReason reason,
        uint64_t timestamp_qpc,
        double duration_ms,
        double baseline_avg_ms,
        double spike_ratio,
        uint32_t pid,
        uint32_t tid,
        uint8_t cpu_index,
        FilterKind kind,
        uint16_t judder_alternations = 0,
        uint16_t judder_max_swing_q100 = 0
    ) noexcept;

    void on_target_changed(uint32_t new_pid, uint64_t attach_qpc = 0) noexcept;
    void reset_to_completed_locked(uint64_t current_qpc, bool skip_cooldown) noexcept;
    void record_recent_detached_locked(uint32_t pid) noexcept;
    void remove_recent_detached_locked(uint32_t pid) noexcept;
    bool is_recent_detached_locked(uint32_t pid) const noexcept;
    void clear_recent_detached_locked() noexcept;

    const TriggerConfig config_;
    const uint64_t qpc_freq_;
    const uint64_t qpc_1s_delta_;
    const uint64_t pre_window_qpc_;
    const uint64_t gpu_pre_window_qpc_;
    const uint64_t post_window_qpc_;
    const uint64_t probe_qpc_;
    const uint64_t cooldown_qpc_;
    const uint64_t watchdog_qpc_;

    std::atomic<SessionBenchmark*> benchmark_sink_{nullptr};
    std::atomic<uint64_t> target_change_epoch_{0};
    std::atomic<uint64_t> target_attach_qpc_{0};
    std::atomic<uint32_t> last_target_pid_{0};
    std::atomic<bool> has_target_name_{false};
    // Precomputed UTF-16 target process name buffers guarded by target_transition_lock_
    // (zero heap alloc, zero Win32 conversion on ETW hot path).
    wchar_t target_name_w_[260]{};
    size_t target_name_w_len_{0};
    wchar_t target_name_exe_w_[264]{};
    size_t target_name_exe_w_len_{0};
    // Idempotent detach history ring guarded by target_transition_lock_.
    // Allows ProcessWatcher reconciliation to succeed for recently detached PIDs even across Stop(A)->Start(B).
    uint32_t recent_detached_pids_[8]{};
    uint8_t recent_detached_idx_{0};

    // Bounded leaf spinlock serializing target_state_, recent_detached_pids_, and on_target_changed()
    // across try_attach_pid(), try_detach_pid(), and update_target_pid().
    // Load-bearing invariant: NEVER hold across user/GUI callbacks, SessionBenchmark mutexes,
    // or blocking Win32 calls. Hot-path readers (should_trigger_on_process, resolve_non_game_target_pid)
    // remain strictly lock-free.
    mutable std::atomic_flag target_transition_lock_{};

    // Indivisible 64-bit atomic target state: High 32-bits = target_pid, Low 32-bits = waiting_for_process flag
    std::atomic<uint64_t> target_state_{0};
    // Monotonic counter incremented on every attach/detach/retarget transition under target_transition_lock_.
    std::atomic<uint64_t> target_transition_epoch_{0};
    std::atomic<TriggerState> state_{TriggerState::ARMED};
    std::atomic<TriggerSource> active_source_{TriggerSource::NONE};
    std::atomic<uint64_t> suppressed_triggers_{0};

    // Staged GPU trigger upgrade payload during COLLECTING_POST phase:
    // [TID: 32-bit][CPU: 8-bit][Duration us: 24-bit] (thread-safe lock-free)
    std::atomic<uint64_t> staged_gpu_payload_{0};
    // Staged additional audio glitch count during COLLECTING_POST phase for AUDIO_GLITCH triggers
    std::atomic<uint32_t> staged_audio_glitches_{0};

    // Stored trigger metadata populated under CLAIMED state, published lock-free via seqlock
    alignas(64) std::atomic<uint64_t> active_trigger_seq_{0};
    alignas(64) std::atomic<uint64_t> claim_generation_{0};
    std::atomic_flag writer_lock_{};
    TriggerInfo active_trigger_{};

    // Test-only seams (unconditional member variables, matching set_running_for_test pattern)
    std::atomic<bool> pause_after_claim_for_test_{false};
    std::atomic<bool> claim_phase_entered_for_test_{false};
    // 0 = no thread pauses; otherwise only the thread whose my_gen matches pause_only_generation_for_test_ pauses
    std::atomic<uint64_t> pause_only_generation_for_test_{0};

    // Time Domain Separation & Claim Atomicity Invariant:
    // - claimed_timestamp_qpc_, post_target_qpc_, effective_post_window_qpc_, active_source_, and
    //   report_consumed_ are initialized inside Phase 1 under writer_lock_ immediately after the
    //   ARMED -> CLAIMED CAS and generation increment, eliminating any unguarded post-claim window
    //   and ensuring the CLAIMED watchdog has a valid claimed_timestamp_qpc_ from the start.
    // - claimed_timestamp_qpc_, post_target_qpc_, frozen_timestamp_qpc_, and cooldown_target_qpc_
    //   operate in the real-time wall-clock QPC domain (from get_current_qpc()), allowing poll_state()
    //   transitions and deadlines to function deterministically against live consumer polling.
    // - active_trigger_.trigger_timestamp_qpc operates in the ETW/event QPC domain (from EventHeader.TimeStamp),
    //   ensuring snapshot windowing (out_from_qpc, out_to_qpc) and report timestamps preserve the trigger's
    //   original telemetry time base.
    std::atomic<uint64_t> claimed_timestamp_qpc_{0};
    std::atomic<uint64_t> post_target_qpc_{0};
    std::atomic<uint64_t> effective_post_window_qpc_{0};
    std::atomic<uint64_t> frozen_timestamp_qpc_{0};
    std::atomic<uint64_t> cooldown_target_qpc_{0};
    std::atomic<uint64_t> active_trigger_event_qpc_{0};
    std::atomic<uint32_t> active_trigger_pid_{0};
    std::atomic<bool> report_consumed_{false};

    // Stream-level single-threaded LRU set-associative pacing table (user_consumer_thread_ only)
    internal::SetAssociativeCache<RollingFrameStats, 256, 8> pacing_table_;
    // Per-PID last DXGI presentation QPC + target_change_epoch for staleness & benchmark gating.
    // Populated in on_dxgi_present (pid != 0), lazily evicted on user_consumer_thread_.
    struct DxgiPidObservation {
        uint64_t last_qpc{0};
        uint64_t target_change_epoch{0};
    };
    static_assert(std::is_trivially_copyable_v<DxgiPidObservation>,
                  "DxgiPidObservation must be trivially copyable");
    internal::SetAssociativeCache<DxgiPidObservation, 256, 8> dxgi_pid_timestamps_;
    uint64_t pacing_max_age_qpc_{0};
    uint32_t pacing_evict_frame_counter_{0};

    std::atomic<ReportSeverity> min_report_severity_{ReportSeverity::ALL};
    std::atomic<double> vblank_override_ms_{0.0};
    std::atomic<double> present_threshold_override_ms_{0.0};
    std::atomic<uint64_t> filtered_reports_{0};
    std::atomic<uint64_t> filtered_stall_us_{0};
    FilteredEventRing filtered_events_;

    alignas(64) std::atomic<bool> target_is_foreground_{true};
    alignas(64) std::atomic<bool> target_ever_focused_{false};
    alignas(64) std::atomic<uint32_t> refocus_epoch_{0};

    [[nodiscard]] bool is_target_unfocused_suppressed(uint32_t pid) const noexcept {
        const uint32_t target_pid = active_target_pid();
        if (target_pid == 0 || (pid != 0 && pid != target_pid)) {
            return false;
        }
        return target_ever_focused_.load(std::memory_order_acquire) &&
               !target_is_foreground_.load(std::memory_order_acquire);
    }
};

} // namespace stuttometer

