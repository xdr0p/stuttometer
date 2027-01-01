#include "stuttometer/trigger_engine.hpp"
#include "stuttometer/correlator.hpp"
#include "stuttometer/constants.hpp"
#include "stuttometer/session_benchmark.hpp"
#include "stuttometer/privilege_utils.hpp"
#include <algorithm>
#include <cmath>
#include <thread>

namespace stuttometer {

namespace {

inline void acquire_spinlock(std::atomic_flag& lock) noexcept {
    size_t spins = 0;
    while (lock.test_and_set(std::memory_order_acquire)) {
        if (++spins >= 64) {
            spins = 0;
            std::this_thread::yield();
        } else {
            cpu_pause();
        }
    }
}

bool equals_case_insensitive_w(std::wstring_view a, std::wstring_view b) noexcept {
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); ++i) {
        wchar_t ca = a[i];
        wchar_t cb = b[i];
        if (ca >= L'A' && ca <= L'Z') ca = static_cast<wchar_t>(ca + (L'a' - L'A'));
        if (cb >= L'A' && cb <= L'Z') cb = static_cast<wchar_t>(cb + (L'a' - L'A'));
        if (ca != cb) return false;
    }
    return true;
}

// Pure C++ zero-alloc UTF-8 to UTF-16 decoder into fixed stack buffer.
// Returns number of UTF-16 code units written, or 0 on empty/invalid/overflow.
size_t decode_utf8_to_utf16_stack(std::string_view utf8, wchar_t* out, size_t max_units) noexcept {
    if (utf8.empty() || !out || max_units == 0) return 0;
    size_t out_len = 0;
    size_t i = 0;
    const size_t n = utf8.size();
    while (i < n) {
        const uint8_t b0 = static_cast<uint8_t>(utf8[i]);
        uint32_t cp = 0;
        if (b0 < 0x80U) {
            cp = b0;
            ++i;
        } else if ((b0 & 0xE0U) == 0xC0U) {
            if (i + 1 >= n) return 0;
            const uint8_t b1 = static_cast<uint8_t>(utf8[i + 1]);
            if ((b1 & 0xC0U) != 0x80U) return 0;
            cp = (static_cast<uint32_t>(b0 & 0x1FU) << 6) | static_cast<uint32_t>(b1 & 0x3FU);
            if (cp < 0x80U) return 0;
            i += 2;
        } else if ((b0 & 0xF0U) == 0xE0U) {
            if (i + 2 >= n) return 0;
            const uint8_t b1 = static_cast<uint8_t>(utf8[i + 1]);
            const uint8_t b2 = static_cast<uint8_t>(utf8[i + 2]);
            if ((b1 & 0xC0U) != 0x80U || (b2 & 0xC0U) != 0x80U) return 0;
            cp = (static_cast<uint32_t>(b0 & 0x0FU) << 12) |
                 (static_cast<uint32_t>(b1 & 0x3FU) << 6) |
                 static_cast<uint32_t>(b2 & 0x3FU);
            if (cp < 0x800U || (cp >= 0xD800U && cp <= 0xDFFFU)) return 0;
            i += 3;
        } else if ((b0 & 0xF8U) == 0xF0U) {
            if (i + 3 >= n) return 0;
            const uint8_t b1 = static_cast<uint8_t>(utf8[i + 1]);
            const uint8_t b2 = static_cast<uint8_t>(utf8[i + 2]);
            const uint8_t b3 = static_cast<uint8_t>(utf8[i + 3]);
            if ((b1 & 0xC0U) != 0x80U || (b2 & 0xC0U) != 0x80U || (b3 & 0xC0U) != 0x80U) return 0;
            cp = (static_cast<uint32_t>(b0 & 0x07U) << 18) |
                 (static_cast<uint32_t>(b1 & 0x3FU) << 12) |
                 (static_cast<uint32_t>(b2 & 0x3FU) << 6) |
                 static_cast<uint32_t>(b3 & 0x3FU);
            if (cp < 0x10000U || cp > 0x10FFFFU) return 0;
            i += 4;
        } else {
            return 0;
        }

        if (cp <= 0xFFFFU) {
            if (out_len >= max_units) return 0;
            out[out_len++] = static_cast<wchar_t>(cp);
        } else {
            if (out_len + 2 > max_units) return 0;
            cp -= 0x10000U;
            out[out_len++] = static_cast<wchar_t>(0xD800U + (cp >> 10));
            out[out_len++] = static_cast<wchar_t>(0xDC00U + (cp & 0x3FFU));
        }
    }
    return out_len;
}

void prepare_utf16_target_buffers(
    std::string_view process_name,
    wchar_t (&out_name)[260],
    size_t& out_name_len,
    wchar_t (&out_exe)[264],
    size_t& out_exe_len
) noexcept {
    out_name_len = 0;
    out_exe_len = 0;
    out_name[0] = L'\0';
    out_exe[0] = L'\0';
    if (process_name.empty()) return;

    const size_t len = decode_utf8_to_utf16_stack(process_name, out_name, 259);
    if (len == 0) {
        out_name[0] = L'\0';
        return;
    }
    out_name[len] = L'\0';
    out_name_len = len;

    const std::wstring_view name_sv(out_name, len);
    const bool already_exe = (len >= 4 && equals_case_insensitive_w(name_sv.substr(len - 4), L".exe"));
    if (!already_exe) {
        std::memcpy(out_exe, out_name, len * sizeof(wchar_t));
        out_exe[len]     = L'.';
        out_exe[len + 1] = L'e';
        out_exe[len + 2] = L'x';
        out_exe[len + 3] = L'e';
        out_exe[len + 4] = L'\0';
        out_exe_len = len + 4;
    }
}

} // namespace

TriggerEngine::TriggerEngine(const TriggerConfig& config, uint64_t qpc_freq)
    : config_(config)
    , qpc_freq_(qpc_freq)
    , qpc_1s_delta_(ms_to_qpc_delta(1000.0, qpc_freq))
    , pre_window_qpc_(ms_to_qpc_delta(config.window_pre_ms, qpc_freq))
    , gpu_pre_window_qpc_(ms_to_qpc_delta(std::max(config.window_pre_ms, std::clamp(config.window_pre_ms * 1.5, 250.0, 1200.0)), qpc_freq))
    , post_window_qpc_(ms_to_qpc_delta(config.window_post_ms, qpc_freq))
    , probe_qpc_(ms_to_qpc_delta(transition_thresholds::PROBE_WINDOW_MS, qpc_freq))
    , cooldown_qpc_(ms_to_qpc_delta(config.cooldown_ms, qpc_freq))
    , watchdog_qpc_(ms_to_qpc_delta(TRIGGER_WATCHDOG_MS, qpc_freq)) // 5.0s recovery
    , last_target_pid_(config.target_pid)
    , has_target_name_(!config.target_process_name.empty())
    , pacing_max_age_qpc_(ms_to_qpc_delta(eviction_age_ms::PRESENT_AND_FLIP_TABLE, qpc_freq))
    , min_report_severity_(config.min_report_severity)
{
    prepare_utf16_target_buffers(
        config.target_process_name,
        target_name_w_, target_name_w_len_,
        target_name_exe_w_, target_name_exe_w_len_
    );
    const bool waiting = (!config.target_process_name.empty() && config.target_pid == 0);
    const uint64_t initial_state = (static_cast<uint64_t>(config.target_pid) << 32) | (waiting ? 1ULL : 0ULL);
    target_state_.store(initial_state, std::memory_order_relaxed);
    target_attach_qpc_.store(get_current_qpc(), std::memory_order_release);
    effective_post_window_qpc_.store(post_window_qpc_, std::memory_order_relaxed);
}

void TriggerEngine::set_target_foreground(
    bool is_fg, bool latch_ever_focused, uint32_t expected_pid
) noexcept {
    acquire_spinlock(target_transition_lock_);
    const uint32_t cur_pid = active_target_pid();
    if (expected_pid != 0 && cur_pid != expected_pid) {
        target_transition_lock_.clear(std::memory_order_release);
        return;
    }
    if (is_fg && latch_ever_focused) {
        if (!target_ever_focused_.load(std::memory_order_relaxed)) {
            target_ever_focused_.store(true, std::memory_order_release);
        }
    }
    const bool prev_fg = target_is_foreground_.load(std::memory_order_relaxed);
    if (prev_fg != is_fg) {
        // On refocus (false -> true) for a targeted PID, bump refocus_epoch_ BEFORE
        // publishing target_is_foreground_ = true so the first post-refocus frame sees it.
        if (!prev_fg && is_fg && cur_pid != 0) {
            refocus_epoch_.fetch_add(1, std::memory_order_release);
        }
        target_is_foreground_.store(is_fg, std::memory_order_release);
    }
    target_transition_lock_.clear(std::memory_order_release);
}

void TriggerEngine::on_target_changed(uint32_t new_pid, uint64_t attach_qpc) noexcept {
    // Skip redundant reset if target PID didn't change (Resolves M-10-1)
    if (last_target_pid_.exchange(new_pid, std::memory_order_acq_rel) == new_pid) {
        return;
    }
    target_change_epoch_.fetch_add(1, std::memory_order_release);
    target_attach_qpc_.store((attach_qpc != 0) ? attach_qpc : get_current_qpc(), std::memory_order_release);
    target_is_foreground_.store(true, std::memory_order_release);
    target_ever_focused_.store(false, std::memory_order_release);
}

void TriggerEngine::record_filtered_event(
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
    uint16_t judder_alternations,
    uint16_t judder_max_swing_q100
) noexcept {
    filtered_reports_.fetch_add(1, std::memory_order_relaxed);
    if (reason != TriggerReason::CADENCE_JUDDER) {
        filtered_stall_us_.fetch_add(
            saturating_double_to_u64(duration_ms * 1000.0), std::memory_order_relaxed);
    }

    SessionBenchmark* sink = benchmark_sink_.load(std::memory_order_acquire);
    if (sink) {
        sink->ingest_filtered_event(pid, duration_ms, reason);
    }

    const TriggerInfo tmp = make_trigger_info(
        src, reason, /*timestamp_qpc=*/0, duration_ms, pid, tid, cpu_index,
        /*glitch_count=*/0, baseline_avg_ms, /*baseline_fps=*/0.0, spike_ratio,
        judder_alternations, judder_max_swing_q100);

    const double cfg_warn_ratio = resolve_configured_warn_ratio(config_.pacing_profile, config_.spike_multiplier);
    const MetricSeverity sev = classify_severity(tmp, vblank_interval_ms(), cfg_warn_ratio);

    FilteredEvent fe{};
    fe.qpc_timestamp   = timestamp_qpc;
    fe.duration_ms     = duration_ms;
    fe.baseline_avg_ms = baseline_avg_ms;
    fe.spike_ratio     = spike_ratio;
    fe.target_pid      = pid;
    fe.target_tid      = tid;
    fe.reason          = static_cast<uint16_t>(reason);
    fe.source          = static_cast<uint16_t>(src);
    fe.severity        = static_cast<uint8_t>(sev);
    fe.cpu_index       = cpu_index;
    fe.filter_kind     = static_cast<uint8_t>(kind);
    filtered_events_.push(fe);
}

bool TriggerEngine::initiate_trigger_atomic(
    TriggerSource src,
    TriggerReason reason,
    uint64_t timestamp_qpc,
    double duration_ms,
    uint32_t pid,
    uint32_t tid,
    uint8_t cpu_index,
    uint32_t glitch_count,
    double baseline_avg_ms,
    double baseline_fps,
    double spike_ratio,
    uint16_t judder_alternations,
    uint16_t judder_max_swing_q100,
    uint32_t audio_origin_pid
) noexcept {
    // ---- Symmetric Suppression Check (before severity gate) ----
    // Events arriving while not ARMED (CLAIMED / COLLECTING_POST / FROZEN / COOLDOWN)
    // must be counted as suppressed regardless of severity, rather than inflating
    // filtered_reports_ / minor_stutters during cooldown or active capture.
    if (state_.load(std::memory_order_acquire) != TriggerState::ARMED) {
        suppressed_triggers_.fetch_add(1, std::memory_order_relaxed);
        return false;
    }

    // ---- Pre-Claim Severity Gate (Evaluated before acquiring writer_lock_) ----
    const TriggerInfo candidate = make_trigger_info(
        src, reason, timestamp_qpc, duration_ms, pid, tid, cpu_index,
        glitch_count, baseline_avg_ms, baseline_fps, spike_ratio,
        judder_alternations, judder_max_swing_q100, audio_origin_pid);

    const double cfg_warn_ratio = resolve_configured_warn_ratio(config_.pacing_profile, config_.spike_multiplier);
    const MetricSeverity sev = classify_severity(candidate, vblank_interval_ms(), cfg_warn_ratio);
    if (!meets_min_severity(sev, min_report_severity_.load(std::memory_order_acquire))) {
        record_filtered_event(src, reason, timestamp_qpc, duration_ms,
                              baseline_avg_ms, spike_ratio, pid, tid, cpu_index,
                              FilterKind::SEVERITY_GATE,
                              judder_alternations, judder_max_swing_q100);
        return false;
    }

    // ---- Phase 1 & 2: Claim state, increment generation, and publish claim metadata under writer_lock_ ----
    // Both ETW sessions set Wnode.ClientContext = 1 with PROCESS_TRACE_MODE_RAW_TIMESTAMP
    // and on_event_record normalizes any unexpected FILETIME header timestamps into QPC at
    // ingestion, so EventHeader.TimeStamp is guaranteed to be in the QPC domain. The state
    // machine deadlines below therefore use get_current_qpc() so poll_state comparisons are
    // domain-consistent, and active_trigger_.trigger_timestamp_qpc is used directly for
    // snapshot windowing.
    uint64_t my_gen = 0;
    uint64_t now_qpc = 0;
    uint64_t effective_post = 0;
    bool post_already_elapsed = false;
    {
        acquire_spinlock(writer_lock_);

        TriggerState expected = TriggerState::ARMED;
        if (!state_.compare_exchange_strong(expected, TriggerState::CLAIMED,
                                            std::memory_order_acq_rel, std::memory_order_acquire)) {
            writer_lock_.clear(std::memory_order_release);
            suppressed_triggers_.fetch_add(1, std::memory_order_relaxed);
            return false;
        }
        my_gen = claim_generation_.fetch_add(1, std::memory_order_relaxed) + 1;

        now_qpc = get_current_qpc();
        claimed_timestamp_qpc_.store(now_qpc, std::memory_order_release);
        active_trigger_event_qpc_.store(timestamp_qpc, std::memory_order_release);
        active_trigger_pid_.store(pid, std::memory_order_release);
        active_source_.store(src, std::memory_order_release);

        // Evaluate eligibility for adaptive probe window (D5 / D8)
        // Eligible: probe-tier or full-tier stall (>=15ms, >=3x baseline), target PID != 0, frame source & relative/static reason
        const bool is_eligible =
            (src == TriggerSource::DXGI_PRESENT_STUTTER || src == TriggerSource::KERNEL_FRAME_STALL) &&
            (reason == TriggerReason::RELATIVE_SPIKE || reason == TriggerReason::STATIC_THRESHOLD) &&
            (duration_ms >= transition_thresholds::PROBE_MIN_DURATION_MS) &&
            (baseline_avg_ms <= 0.0 || duration_ms >= (transition_thresholds::PROBE_MIN_BASELINE_MULT * baseline_avg_ms)) &&
            (pid != 0);

        effective_post = is_eligible
            ? std::max(post_window_qpc_, probe_qpc_)
            : post_window_qpc_;

        post_already_elapsed =
            (src == TriggerSource::FRAME_PACING_JUDDER &&
             now_qpc >= timestamp_qpc &&
             (now_qpc - timestamp_qpc) >= effective_post);

        effective_post_window_qpc_.store(effective_post, std::memory_order_release);
        post_target_qpc_.store(post_already_elapsed ? now_qpc : (now_qpc + effective_post), std::memory_order_release);
        staged_gpu_payload_.store(0, std::memory_order_release);
        staged_audio_glitches_.store(0, std::memory_order_release);
        report_consumed_.store(false, std::memory_order_release);

        writer_lock_.clear(std::memory_order_release);
    }

    // Test-only seam: signal that Phase 1 & 2 are complete before entering pause loop
    claim_phase_entered_for_test_.store(true, std::memory_order_release);

    // Bounded generation-targeted test seam: pauses matching thread (0 = no thread pauses; UINT64_MAX = all threads pause)
    const uint64_t target_pause_gen = pause_only_generation_for_test_.load(std::memory_order_acquire);
    if (target_pause_gen != 0 && (target_pause_gen == UINT64_MAX || target_pause_gen == my_gen)) {
        for (size_t i = 0; i < 1'000'000'000ULL &&
                           pause_after_claim_for_test_.load(std::memory_order_acquire) &&
                           (pause_only_generation_for_test_.load(std::memory_order_acquire) == UINT64_MAX ||
                            pause_only_generation_for_test_.load(std::memory_order_acquire) == my_gen); ++i) {
            cpu_pause();
        }
    }

    // ---- Phase 3 & 4: Publish via seqlock and transition state atomically under writer_lock_ ----
    // Crucial invariant: Both seqlock publication and CLAIMED -> COLLECTING_POST/FROZEN transition
    // execute under one writer_lock_ critical section after verifying generation and CLAIMED state,
    // guaranteeing that poll_state observes fully published active_trigger_ while closing CLAIMED
    // ABA and pre-CAS frozen_timestamp_qpc_ clobber races after watchdog recovery.
    {
        acquire_spinlock(writer_lock_);

        if (claim_generation_.load(std::memory_order_acquire) != my_gen ||
            state_.load(std::memory_order_acquire) != TriggerState::CLAIMED) {
            writer_lock_.clear(std::memory_order_release);
            suppressed_triggers_.fetch_add(1, std::memory_order_relaxed);
            return false;
        }

        const uint64_t seq = active_trigger_seq_.load(std::memory_order_relaxed);
        active_trigger_seq_.store(seq + 1, std::memory_order_release); // Mark odd (write in progress)
        std::atomic_thread_fence(std::memory_order_release);

        active_trigger_ = candidate;

        std::atomic_thread_fence(std::memory_order_release);
        active_trigger_seq_.store(seq + 2, std::memory_order_release); // Mark even (valid data published)

        const TriggerState next_state = (effective_post > 0 && !post_already_elapsed)
            ? TriggerState::COLLECTING_POST
            : TriggerState::FROZEN;

        if (next_state == TriggerState::FROZEN) {
            frozen_timestamp_qpc_.store(now_qpc, std::memory_order_release);
        }

        state_.store(next_state, std::memory_order_release);
        writer_lock_.clear(std::memory_order_release);
    }
    return true;
}

bool TriggerEngine::evaluate_frame_pacing_common(
    uint32_t pid,
    uint32_t tid,
    double duration_ms,
    uint64_t timestamp_qpc,
    uint64_t stream_key,
    FramePacingResult& out_pacing_res
) noexcept {
    if (!should_trigger_on_process(pid)) {
        return false;
    }

    const double effective_static_threshold = calculate_effective_static_threshold(present_threshold_ms());

    const uint64_t key = (stream_key != 0) ? stream_key : (static_cast<uint64_t>(pid) << 32 | tid);
    out_pacing_res = FramePacingResult{};

    // Lazy single-threaded stale eviction on user_consumer_thread_ every 4,096 frames (zero cross-thread contention)
    if ((++pacing_evict_frame_counter_ & 4095U) == 0U && pacing_max_age_qpc_ > 0 && timestamp_qpc > 0) {
        evict_stale_pacing_entries(timestamp_qpc, pacing_max_age_qpc_);
    }

    const uint32_t cur_refocus_ep = refocus_epoch_.load(std::memory_order_acquire);
    RollingFrameStats default_stats{};
    reset_frame_stats(default_stats, timestamp_qpc);
    default_stats.refocus_epoch = cur_refocus_ep;
    default_stats.owner_pid = pid;
    default_stats.owner_tid = tid;

    bool upsert_ok = pacing_table_.upsert(key, default_stats, [&](RollingFrameStats& stats) {
        if (pid != 0) {
            stats.owner_pid = pid;
            stats.owner_tid = tid;
        }
        if (stats.refocus_epoch != cur_refocus_ep) {
            reset_frame_stats(stats, timestamp_qpc);
            stats.refocus_epoch = cur_refocus_ep;
            out_pacing_res.refocus_discarded = true;
            return; // Discard post-refocus transition frame
        }
        const auto params = resolve_pacing_params(
            config_.pacing_profile, calculate_mean_ms(stats), config_.spike_multiplier, config_.min_spike_delta_ms
        );
        const double eff_mult = params.spike_multiplier;
        const double eff_delta = params.min_spike_delta_ms;

        out_pacing_res = evaluate_frame_pacing(
            stats,
            duration_ms,
            timestamp_qpc,
            qpc_freq_,
            config_.frame_trigger_mode,
            eff_mult,
            eff_delta,
            config_.enable_judder_detection,
            config_.judder_swing_ratio,
            effective_static_threshold,
            config_.pacing_profile,
            config_.judder_min_alternations
        );

        if (!config_.enable_relative_spike && out_pacing_res.reason == TriggerReason::RELATIVE_SPIKE) {
            const double eval_dur_ms = (out_pacing_res.duration_ms > 0.0) ? out_pacing_res.duration_ms : duration_ms;
            if (config_.frame_trigger_mode != FrameTriggerMode::DYNAMIC_ONLY &&
                eval_dur_ms >= effective_static_threshold) {
                out_pacing_res.is_stutter = true;
                out_pacing_res.reason = TriggerReason::STATIC_THRESHOLD;
                out_pacing_res.baseline_avg_ms = calculate_mean_ms(stats);
                out_pacing_res.baseline_fps = (out_pacing_res.baseline_avg_ms > 0.0)
                    ? 1000.0 / out_pacing_res.baseline_avg_ms : 0.0;
                out_pacing_res.spike_ratio = (out_pacing_res.baseline_avg_ms > 0.0)
                    ? eval_dur_ms / out_pacing_res.baseline_avg_ms : 1.0;
            } else {
                out_pacing_res.is_stutter = false;
                out_pacing_res.reason = TriggerReason::NONE;
            }
        }

        SessionBenchmark* sink = benchmark_sink_.load(std::memory_order_acquire);
        if (sink && active_target_pid() != 0 && pid == active_target_pid() && stats.sample_count >= 8) {
            const double pushed_baseline = (out_pacing_res.effective_mean_ms > 0.0)
                ? out_pacing_res.effective_mean_ms
                : calculate_mean_ms(stats);
            sink->update_pacing_telemetry(pushed_baseline, eff_mult, eff_delta, out_pacing_res.fg_multiplier);
        }
    });

    if (!upsert_ok) {
        // Fallback if table is at capacity or CAS retry exhausted: evaluate static threshold
        // (suppressed in DYNAMIC_ONLY mode where static triggers must not fire)
        if (config_.frame_trigger_mode != FrameTriggerMode::DYNAMIC_ONLY &&
            duration_ms >= effective_static_threshold) {
            out_pacing_res.is_stutter = true;
            out_pacing_res.reason = TriggerReason::STATIC_THRESHOLD;
            out_pacing_res.baseline_avg_ms = 0.0;
            out_pacing_res.baseline_fps = 0.0;
            out_pacing_res.spike_ratio = 1.0;
        }
    }

    return out_pacing_res.is_stutter;
}

bool TriggerEngine::on_dxgi_present(uint32_t pid, uint32_t tid, double duration_ms, uint64_t timestamp_qpc, uint64_t stream_key, uint8_t cpu_index) noexcept {
    if (!std::isfinite(duration_ms) || duration_ms <= 0.0) {
        return false;
    }
    const uint64_t obs_epoch = target_change_epoch_.load(std::memory_order_acquire);
    if (!should_trigger_on_process(pid)) {
        return false;
    }

    // Per-PID + target-change-epoch DXGI observation cache (user_consumer_thread_ only):
    // Prevents cross-PID stale latching across target retargeting and same-PID detach/reattach.
    if (pid != 0) {
        dxgi_pid_timestamps_.insert(static_cast<uint64_t>(pid), DxgiPidObservation{ timestamp_qpc, obs_epoch });
    }

    SessionBenchmark* sink = benchmark_sink_.load(std::memory_order_acquire);
    if (is_target_unfocused_suppressed(pid)) {
        if (sink) {
            sink->ingest_frame(pid, duration_ms, timestamp_qpc);
        }
        return false;
    }

    FramePacingResult pacing_res{};
    const bool is_stutter = evaluate_frame_pacing_common(pid, tid, duration_ms, timestamp_qpc, stream_key, pacing_res);

    if (sink && !pacing_res.refocus_discarded) {
        if (pacing_res.fg_burst_buffered) {
            // Defer ingestion until tuple completion or abort.
        } else if (pacing_res.fg_aborted_short_count > 0) {
            for (uint8_t i = 0; i < pacing_res.fg_aborted_short_count; ++i) {
                sink->ingest_frame(pid, pacing_res.fg_aborted_short_avg_ms, timestamp_qpc);
            }
            sink->ingest_frame(pid, duration_ms, timestamp_qpc);
        } else if (pacing_res.fg_tuple_count >= 2) {
            if (!is_stutter || pacing_res.reason == TriggerReason::CADENCE_JUDDER) {
                for (uint8_t i = 0; i < pacing_res.fg_tuple_count; ++i) {
                    sink->ingest_frame(pid, pacing_res.fg_effective_frame_ms, timestamp_qpc);
                }
            } else {
                const double base_d = (pacing_res.fg_base_disp_ms > 0.0)
                    ? pacing_res.fg_base_disp_ms : pacing_res.fg_effective_frame_ms;
                for (uint8_t i = 0; i < pacing_res.fg_tuple_count - 1U; ++i) {
                    sink->ingest_frame(pid, base_d, timestamp_qpc);
                }
                const double stall_d = (pacing_res.duration_ms > 0.0) ? pacing_res.duration_ms : duration_ms;
                sink->ingest_frame(pid, stall_d, timestamp_qpc);
            }
        } else {
            sink->ingest_frame(pid, duration_ms, timestamp_qpc);
        }
    }

    if (!is_stutter) {
        return false;
    }

    const TriggerSource src =
        resolve_trigger_source(pacing_res.reason, TriggerSource::DXGI_PRESENT_STUTTER);

    const uint64_t trig_ts = (pacing_res.trigger_timestamp_qpc > 0)
        ? pacing_res.trigger_timestamp_qpc : timestamp_qpc;
    const double trig_dur = (pacing_res.duration_ms > 0.0)
        ? pacing_res.duration_ms
        : (pacing_res.reason == TriggerReason::CADENCE_JUDDER && pacing_res.baseline_avg_ms > 0.0
            ? pacing_res.baseline_avg_ms
            : duration_ms);

    return initiate_trigger_atomic(
        src,
        pacing_res.reason,
        trig_ts,
        trig_dur,
        pid,
        tid,
        cpu_index,
        0,
        pacing_res.baseline_avg_ms,
        pacing_res.baseline_fps,
        pacing_res.spike_ratio,
        pacing_res.judder_alternations,
        pacing_res.judder_max_swing_q100
    );
}

bool TriggerEngine::on_kernel_frame_stall(uint32_t pid, uint32_t tid, double duration_ms, uint64_t timestamp_qpc, uint64_t stream_key, uint8_t cpu_index) noexcept {
    if (!std::isfinite(duration_ms) || duration_ms <= 0.0) {
        return false;
    }
    if (!config_.enable_kernel_frame_stall) {
        return false;
    }
    if (!should_trigger_on_process(pid)) {
        return false;
    }

    // Check active COLLECTING_POST DXGI trigger upgrade path separately (C2-1 & C2-3):
    // While collecting post-window for a DXGI trigger, evaluate kernel GPU stall upgrades
    // directly against vblank floor (without calling record_filtered_event) and static threshold
    // independent of flip_key warmup, then stage under writer_lock_ with generation verification.
    const TriggerState current_state = state_.load(std::memory_order_acquire);
    const bool is_collecting_dxgi = (current_state == TriggerState::COLLECTING_POST &&
                                     active_source_.load(std::memory_order_acquire) == TriggerSource::DXGI_PRESENT_STUTTER &&
                                     pid != 0 &&
                                     active_trigger_pid_.load(std::memory_order_acquire) == pid);

    if (is_collecting_dxgi) {
        const uint64_t expected_gen = claim_generation_.load(std::memory_order_acquire);
        const uint64_t trig_event_qpc = active_trigger_event_qpc_.load(std::memory_order_acquire);
        const uint64_t upgrade_window_qpc = (post_window_qpc_ > 0)
            ? post_window_qpc_
            : ms_to_qpc_delta(30.0, qpc_freq_);
        const uint64_t event_delta = (timestamp_qpc >= trig_event_qpc)
            ? (timestamp_qpc - trig_event_qpc)
            : (trig_event_qpc - timestamp_qpc);
        if (trig_event_qpc != 0 && event_delta > upgrade_window_qpc) {
            return false;
        }

        const double vblank_ms = vblank_interval_ms();
        if (vblank_ms > 0.0) {
            const double missed = std::round(duration_ms / vblank_ms);
            if (missed < static_cast<double>(config_.kernel_frame_stall_min_missed_vblanks)) {
                return false;
            }
        }

        const double effective_static_threshold = calculate_effective_static_threshold(present_threshold_ms());
        if (config_.frame_trigger_mode != FrameTriggerMode::DYNAMIC_ONLY &&
            duration_ms < effective_static_threshold) {
            return false;
        }

        const uint32_t candidate_us =
            static_cast<uint32_t>(std::clamp(duration_ms * 1000.0, 1.0, DEFENSIVE_DURATION_CLAMP_US));
        const uint64_t candidate_payload =
            (static_cast<uint64_t>(tid) << 32) |
            (static_cast<uint64_t>(cpu_index) << 24) |
            static_cast<uint64_t>(candidate_us & 0xFFFFFFU);

        acquire_spinlock(writer_lock_);
        const uint64_t locked_trig_event_qpc = active_trigger_event_qpc_.load(std::memory_order_acquire);
        const uint64_t locked_event_delta = (timestamp_qpc >= locked_trig_event_qpc)
            ? (timestamp_qpc - locked_trig_event_qpc)
            : (locked_trig_event_qpc - timestamp_qpc);
        const bool still_eligible =
            (state_.load(std::memory_order_acquire) == TriggerState::COLLECTING_POST &&
             active_source_.load(std::memory_order_acquire) == TriggerSource::DXGI_PRESENT_STUTTER &&
             claim_generation_.load(std::memory_order_acquire) == expected_gen &&
             pid != 0 &&
             active_trigger_pid_.load(std::memory_order_acquire) == pid &&
             !(locked_trig_event_qpc != 0 && locked_event_delta > upgrade_window_qpc));
        if (still_eligible) {
            uint64_t prev_payload = staged_gpu_payload_.load(std::memory_order_relaxed);
            while (candidate_us > static_cast<uint32_t>(prev_payload & 0xFFFFFFULL) &&
                   !staged_gpu_payload_.compare_exchange_weak(prev_payload, candidate_payload,
                       std::memory_order_release, std::memory_order_relaxed)) {}
            // Extend post-window to probe_qpc_ if upgraded GPU stall meets PROBE_MIN_DURATION_MS (A-40).
            if (duration_ms >= transition_thresholds::PROBE_MIN_DURATION_MS) {
                const uint64_t cur_eff_post = effective_post_window_qpc_.load(std::memory_order_acquire);
                if (cur_eff_post < probe_qpc_) {
                    const uint64_t delta_ext = probe_qpc_ - cur_eff_post;
                    effective_post_window_qpc_.store(probe_qpc_, std::memory_order_release);
                    const uint64_t cur_target = post_target_qpc_.load(std::memory_order_acquire);
                    post_target_qpc_.store(cur_target + delta_ext, std::memory_order_release);
                }
            }
        }
        writer_lock_.clear(std::memory_order_release);

        if (!still_eligible) {
            suppressed_triggers_.fetch_add(1, std::memory_order_relaxed);
            return false;
        }
        return true;
    }

    // Concurrency-safe per-PID DXGI staleness & benchmark gate (C2-11):
    // Always look up per-PID DXGI observations in dxgi_pid_timestamps_; in targeted-PID mode,
    // also require target_change_epoch to match so stale observations never leak across retargeting.
    const uint64_t cur_change_epoch = target_change_epoch_.load(std::memory_order_acquire);
    const uint32_t target_pid = active_target_pid();
    uint64_t last_dxgi = 0;
    bool dxgi_observed = false;
    if (pid != 0) {
        DxgiPidObservation obs{};
        if (dxgi_pid_timestamps_.lookup(static_cast<uint64_t>(pid), obs)) {
            if (target_pid == 0 || obs.target_change_epoch == cur_change_epoch) {
                last_dxgi = obs.last_qpc;
                dxgi_observed = true;
            }
        }
    }

    if (last_dxgi > 0) {
        const uint64_t staleness_ticks = ms_to_qpc_delta(pacing_tuning::DXGI_AUTHORITATIVE_STALENESS_MS, qpc_freq_);
        // Kernel (DxgKrnl) and user-mode (DXGI) trace sessions use separate ETW buffer
        // pools, so merged delivery order across sessions is not guaranteed strictly monotonic
        // even though both emit QPC timestamps. Use absolute delta to tolerate buffer reordering.
        const uint64_t delta = (timestamp_qpc >= last_dxgi)
            ? (timestamp_qpc - last_dxgi)
            : (last_dxgi - timestamp_qpc);

        if (delta < staleness_ticks) {
            return false; // Active DXGI presentation is authoritative for this process
        }
    }

    SessionBenchmark* sink = benchmark_sink_.load(std::memory_order_acquire);
    if (is_target_unfocused_suppressed(pid)) {
        if (sink && !dxgi_observed) {
            const uint64_t attach_qpc = target_attach_qpc_.load(std::memory_order_acquire);
            if (timestamp_qpc > attach_qpc && (timestamp_qpc - attach_qpc) > qpc_1s_delta_) {
                sink->ingest_frame(pid, duration_ms, timestamp_qpc);
            }
        }
        return false;
    }

    FramePacingResult pacing_res{};
    const bool is_stutter = evaluate_frame_pacing_common(pid, tid, duration_ms, timestamp_qpc, stream_key, pacing_res);

    if (sink && !dxgi_observed && !pacing_res.refocus_discarded) {
        const uint64_t attach_qpc = target_attach_qpc_.load(std::memory_order_acquire);
        if (timestamp_qpc > attach_qpc && (timestamp_qpc - attach_qpc) > qpc_1s_delta_) {
            sink->ingest_frame(pid, duration_ms, timestamp_qpc);
        }
    }

    if (!is_stutter) {
        return false;
    }

    // Symmetric suppression check before vblank floor recording (C2-1)
    if (state_.load(std::memory_order_acquire) != TriggerState::ARMED) {
        suppressed_triggers_.fetch_add(1, std::memory_order_relaxed);
        return false;
    }

    const TriggerSource src =
        resolve_trigger_source(pacing_res.reason, TriggerSource::KERNEL_FRAME_STALL);
    const uint64_t trig_ts = (pacing_res.trigger_timestamp_qpc > 0)
        ? pacing_res.trigger_timestamp_qpc : timestamp_qpc;
    const double trig_dur = (pacing_res.duration_ms > 0.0)
        ? pacing_res.duration_ms
        : (pacing_res.reason == TriggerReason::CADENCE_JUDDER && pacing_res.baseline_avg_ms > 0.0
            ? pacing_res.baseline_avg_ms
            : duration_ms);

    // Apply vblank floor strictly to non-judder stutter candidates (not normal frames or cadence judder)
    const double vblank_ms = vblank_interval_ms();
    if (src != TriggerSource::FRAME_PACING_JUDDER && vblank_ms > 0.0) {
        const double missed = std::round(trig_dur / vblank_ms);
        if (missed < static_cast<double>(config_.kernel_frame_stall_min_missed_vblanks)) {
            record_filtered_event(
                src,
                pacing_res.reason,
                trig_ts, trig_dur,
                pacing_res.baseline_avg_ms, pacing_res.spike_ratio,
                pid, tid, cpu_index,
                FilterKind::VBLANK_FLOOR,
                pacing_res.judder_alternations,
                pacing_res.judder_max_swing_q100);
            return false;
        }
    }

    return initiate_trigger_atomic(
        src,
        pacing_res.reason,
        trig_ts,
        trig_dur,
        pid,
        tid,
        cpu_index,
        0,
        pacing_res.baseline_avg_ms,
        pacing_res.baseline_fps,
        pacing_res.spike_ratio,
        pacing_res.judder_alternations,
        pacing_res.judder_max_swing_q100
    );
}

bool TriggerEngine::on_dwm_glitch(uint32_t /*pid*/, uint32_t /*tid*/, uint32_t missed_vblanks, double duration_ms, uint64_t timestamp_qpc, uint8_t cpu_index, double event_vblank_ms) noexcept {
    if (!config_.enable_dwm_glitch) {
        return false;
    }
    if (!std::isfinite(duration_ms) || duration_ms <= 0.0) {
        return false;
    }

    // DWM glitches originate from dwm.exe, not the game PID directly.
    // Resolve the configured target PID up front so both vblank-floor filtered events
    // and above-floor triggers share consistent target-PID semantics (and waiting mode
    // suppresses both).
    uint32_t effective_pid = 0;
    if (!resolve_non_game_target_pid(effective_pid)) {
        return false;
    }
    if (effective_pid != 0 && is_target_unfocused_suppressed(effective_pid)) {
        return false;
    }
    const uint32_t effective_tid = 0;

    // Symmetric suppression check before VBLANK_FLOOR recording (C2-10)
    if (state_.load(std::memory_order_acquire) != TriggerState::ARMED) {
        suppressed_triggers_.fetch_add(1, std::memory_order_relaxed);
        return false;
    }

    const double vb = (std::isfinite(event_vblank_ms) && event_vblank_ms > 0.0)
        ? event_vblank_ms
        : vblank_interval_ms();
    const double vblank_ms = (vb > 0.0) ? vb : DEFAULT_60HZ_VBLANK_MS;
    const double spike_ratio = (vblank_ms > 0.0) ? (duration_ms / vblank_ms) : 1.0;

    if (missed_vblanks < config_.dwm_min_missed_vblanks) {
        record_filtered_event(
            TriggerSource::DWM_GLITCH,
            TriggerReason::DWM_COMPOSITOR_GLITCH,
            timestamp_qpc, duration_ms, vblank_ms, spike_ratio,
            effective_pid, effective_tid, cpu_index,
            FilterKind::VBLANK_FLOOR);
        return false;
    }

    const double jitter_guard = std::max(0.5, vblank_ms * 0.05);
    const double effective_threshold = std::max(1.0, vblank_ms - jitter_guard);

    if (duration_ms < effective_threshold) {
        record_filtered_event(
            TriggerSource::DWM_GLITCH,
            TriggerReason::DWM_COMPOSITOR_GLITCH,
            timestamp_qpc, duration_ms,
            vblank_ms, spike_ratio,
            effective_pid, effective_tid, cpu_index,
            FilterKind::VBLANK_FLOOR);
        return false;
    }

    const double baseline_fps = (vblank_ms > 0.0) ? (1000.0 / vblank_ms) : 60.0;

    return initiate_trigger_atomic(
        TriggerSource::DWM_GLITCH,
        TriggerReason::DWM_COMPOSITOR_GLITCH,
        timestamp_qpc,
        duration_ms,
        effective_pid,
        effective_tid,
        cpu_index,
        missed_vblanks,
        vblank_ms,
        baseline_fps,
        spike_ratio
    );
}

bool TriggerEngine::on_audio_glitch(uint32_t pid, uint32_t /*tid*/, uint32_t glitch_count, uint64_t timestamp_qpc, uint8_t cpu_index) noexcept {
    if (!config_.audio_trigger_enabled || glitch_count == 0) {
        return false;
    }
    // If target process is configured but not yet running, suppress audio triggers
    // Audio glitches originate from audiodg.exe or audio service, not the game PID directly.
    // If a target PID is actively configured and running, attribute trigger to target PID with target_tid = 0.
    uint32_t effective_pid = 0;
    if (!resolve_non_game_target_pid(effective_pid)) {
        return false;
    }
    const uint32_t effective_tid = 0;

    // Aggregate burst audio glitches arriving during an active AUDIO_GLITCH COLLECTING_POST window.
    if (state_.load(std::memory_order_acquire) == TriggerState::COLLECTING_POST &&
        active_source_.load(std::memory_order_acquire) == TriggerSource::AUDIO_GLITCH) {
        const uint64_t expected_gen = claim_generation_.load(std::memory_order_acquire);
        acquire_spinlock(writer_lock_);
        const bool still_collecting =
            (state_.load(std::memory_order_acquire) == TriggerState::COLLECTING_POST &&
             active_source_.load(std::memory_order_acquire) == TriggerSource::AUDIO_GLITCH &&
             claim_generation_.load(std::memory_order_acquire) == expected_gen);
        bool aggregated = false;
        if (still_collecting) {
            uint32_t prev = staged_audio_glitches_.load(std::memory_order_relaxed);
            while (state_.load(std::memory_order_acquire) == TriggerState::COLLECTING_POST) {
                const uint32_t next = (prev <= UINT32_MAX - glitch_count)
                    ? (prev + glitch_count)
                    : UINT32_MAX;
                if (staged_audio_glitches_.compare_exchange_weak(
                        prev, next, std::memory_order_acq_rel, std::memory_order_relaxed)) {
                    aggregated = true;
                    break;
                }
            }
        }
        writer_lock_.clear(std::memory_order_release);
        if (aggregated) {
            return true;
        }
        // Fall through to initiate_trigger_atomic() if state transitioned out of COLLECTING_POST:
        // handles both ARMED (e.g. cooldown_ms == 0) and FROZEN/COOLDOWN suppression cleanly.
    }

    return initiate_trigger_atomic(
        TriggerSource::AUDIO_GLITCH,
        TriggerReason::AUDIO_BUFFER_UNDERRUN,
        timestamp_qpc,
        0.0,
        effective_pid,
        effective_tid,
        cpu_index,
        glitch_count,
        0.0,
        0.0,
        0.0,
        0,
        0,
        pid
    );
}

bool TriggerEngine::poll_state(
    uint64_t current_qpc,
    TriggerInfo& out_trigger,
    uint64_t& out_from_qpc,
    uint64_t& out_to_qpc
) {
    TriggerState current = state_.load(std::memory_order_acquire);

    // Check CLAIMED state with watchdog to auto-recover from abandoned claims
    if (current == TriggerState::CLAIMED) {
        const uint64_t claimed_ts = claimed_timestamp_qpc_.load(std::memory_order_acquire);
        if (claimed_ts > 0 && current_qpc >= claimed_ts && (current_qpc - claimed_ts) > watchdog_qpc_) {
            acquire_spinlock(writer_lock_);
            if (state_.load(std::memory_order_acquire) == TriggerState::CLAIMED &&
                claimed_timestamp_qpc_.load(std::memory_order_acquire) == claimed_ts) {
                reset_to_completed_locked(current_qpc, false);
            }
            writer_lock_.clear(std::memory_order_release);
        }
        return false;
    }

    if (current == TriggerState::COLLECTING_POST) {
        const uint64_t target_qpc = post_target_qpc_.load(std::memory_order_acquire);
        if (current_qpc >= target_qpc) {
            acquire_spinlock(writer_lock_);
            if (state_.load(std::memory_order_acquire) == TriggerState::COLLECTING_POST &&
                current_qpc >= post_target_qpc_.load(std::memory_order_acquire)) {
                frozen_timestamp_qpc_.store(current_qpc, std::memory_order_release);
                report_consumed_.store(false, std::memory_order_release);
                state_.store(TriggerState::FROZEN, std::memory_order_release);
                current = TriggerState::FROZEN;
            } else {
                current = state_.load(std::memory_order_acquire);
            }
            writer_lock_.clear(std::memory_order_release);
        }
    }

    if (current == TriggerState::FROZEN) {
        uint64_t frozen_ts = frozen_timestamp_qpc_.load(std::memory_order_acquire);
        if (frozen_ts == 0) {
            frozen_timestamp_qpc_.store(current_qpc, std::memory_order_release);
            frozen_ts = current_qpc;
        }
        // Check 5-second watchdog to prevent getting permanently stuck
        if (current_qpc >= frozen_ts && (current_qpc - frozen_ts) > watchdog_qpc_) {
            on_report_completed(current_qpc);
            return false;
        }

        // Single-emission guard: guarantee poll_state returns true only once per trigger cycle
        if (report_consumed_.exchange(true, std::memory_order_acq_rel)) {
            return false;
        }

        // Step 1: Seqlock read into out_trigger
        uint64_t s1 = 0, s2 = 0;
        do {
            s1 = active_trigger_seq_.load(std::memory_order_acquire);
            while ((s1 % 2) != 0) {
                cpu_pause();
                s1 = active_trigger_seq_.load(std::memory_order_acquire);
            }
            std::atomic_thread_fence(std::memory_order_acquire);
            out_trigger = active_trigger_;
            std::atomic_thread_fence(std::memory_order_acquire);
            s2 = active_trigger_seq_.load(std::memory_order_acquire);
        } while (s1 != s2);

        // Step 2: Apply staged GPU upgrade and audio burst count to the LOCAL out_trigger copy (never write back to active_trigger_)
        const uint64_t staged_payload = staged_gpu_payload_.exchange(0, std::memory_order_acq_rel);
        const uint32_t staged_us = static_cast<uint32_t>(staged_payload & 0xFFFFFFULL);
        if (out_trigger.source == TriggerSource::DXGI_PRESENT_STUTTER && staged_us > 0) {
            const double staged_ms = staged_us / 1000.0;
            if (staged_ms > out_trigger.duration_ms) {
                out_trigger.source = TriggerSource::KERNEL_FRAME_STALL;
                out_trigger.duration_ms = staged_ms;
                out_trigger.target_tid = static_cast<uint32_t>((staged_payload >> 32) & 0xFFFFFFFFULL);
                out_trigger.cpu_index = static_cast<uint8_t>((staged_payload >> 24) & 0xFFULL);
                if (out_trigger.baseline_avg_ms > 0.0) {
                    out_trigger.spike_ratio = out_trigger.duration_ms / out_trigger.baseline_avg_ms;
                }
            }
        }
        const uint32_t extra_audio = staged_audio_glitches_.exchange(0, std::memory_order_acq_rel);
        if (out_trigger.source == TriggerSource::AUDIO_GLITCH && extra_audio > 0) {
            out_trigger.glitch_count = (out_trigger.glitch_count <= UINT32_MAX - extra_audio)
                ? (out_trigger.glitch_count + extra_audio)
                : UINT32_MAX;
        }

        // Step 3: Compute capture bounds based on out_trigger
        const uint64_t trig_qpc = out_trigger.trigger_timestamp_qpc;
        const TriggerSource trig_src = out_trigger.source;
        const uint64_t base_pre_qpc = (trig_src == TriggerSource::KERNEL_FRAME_STALL)
            ? gpu_pre_window_qpc_ : pre_window_qpc_;
        uint64_t pre_qpc = base_pre_qpc;
        if (trig_src == TriggerSource::DXGI_PRESENT_STUTTER ||
            trig_src == TriggerSource::KERNEL_FRAME_STALL) {
            const double max_pre_ms = PAUSE_CEILING_MS + config_.window_pre_ms;
            const double needed_pre_ms = std::min(out_trigger.duration_ms + 50.0, max_pre_ms);
            pre_qpc = std::max(base_pre_qpc, ms_to_qpc_delta(needed_pre_ms, qpc_freq_));
        }

        out_from_qpc = (trig_qpc > pre_qpc) ? (trig_qpc - pre_qpc) : 0;
        out_to_qpc   = trig_qpc + effective_post_window_qpc_.load(std::memory_order_acquire);
        return true;
    }

    if (current == TriggerState::COOLDOWN) {
        if (current_qpc >= cooldown_target_qpc_.load(std::memory_order_acquire)) {
            state_.store(TriggerState::ARMED, std::memory_order_release);
        }
    }

    return false;
}

void TriggerEngine::reset_to_completed_locked(uint64_t current_qpc, bool skip_cooldown) noexcept {
    frozen_timestamp_qpc_.store(0, std::memory_order_release);
    claimed_timestamp_qpc_.store(0, std::memory_order_release);
    active_trigger_event_qpc_.store(0, std::memory_order_release);
    active_trigger_pid_.store(0, std::memory_order_release);
    effective_post_window_qpc_.store(post_window_qpc_, std::memory_order_release);
    active_source_.store(TriggerSource::NONE, std::memory_order_release);
    staged_gpu_payload_.store(0, std::memory_order_release);
    staged_audio_glitches_.store(0, std::memory_order_release);
    report_consumed_.store(false, std::memory_order_release);
    if (skip_cooldown) {
        cooldown_target_qpc_.store(0, std::memory_order_release);
        state_.store(TriggerState::ARMED, std::memory_order_release);
    } else {
        cooldown_target_qpc_.store(current_qpc + cooldown_qpc_, std::memory_order_release);
        state_.store(TriggerState::COOLDOWN, std::memory_order_release);
    }
}

void TriggerEngine::on_report_completed(uint64_t current_qpc, bool skip_cooldown) noexcept {
    acquire_spinlock(writer_lock_);
    reset_to_completed_locked(current_qpc, skip_cooldown);
    writer_lock_.clear(std::memory_order_release);
}

void TriggerEngine::record_recent_detached_locked(uint32_t pid) noexcept {
    if (pid == 0) return;
    for (uint32_t existing : recent_detached_pids_) {
        if (existing == pid) return;
    }
    recent_detached_pids_[recent_detached_idx_] = pid;
    recent_detached_idx_ = static_cast<uint8_t>((recent_detached_idx_ + 1) & 7);
}

void TriggerEngine::remove_recent_detached_locked(uint32_t pid) noexcept {
    if (pid == 0) return;
    for (uint32_t& existing : recent_detached_pids_) {
        if (existing == pid) {
            existing = 0;
        }
    }
}

bool TriggerEngine::is_recent_detached_locked(uint32_t pid) const noexcept {
    if (pid == 0) return false;
    for (uint32_t existing : recent_detached_pids_) {
        if (existing == pid) return true;
    }
    return false;
}

void TriggerEngine::clear_recent_detached_locked() noexcept {
    for (uint32_t& existing : recent_detached_pids_) {
        existing = 0;
    }
    recent_detached_idx_ = 0;
}

bool TriggerEngine::try_attach_pid(uint32_t pid) noexcept {
    if (pid == 0) return false;
    acquire_spinlock(target_transition_lock_);
    const uint64_t current = target_state_.load(std::memory_order_acquire);
    const uint32_t cur_pid = static_cast<uint32_t>(current >> 32);
    const bool waiting = (current & 1ULL) != 0;

    // Idempotent success: already attached to this exact PID.
    // Load-bearing for ProcessWatcher reconciliation when ETW wins the attach race;
    // do not change return semantics without updating ProcessWatcher::worker_loop.
    if (!waiting && cur_pid == pid) {
        target_transition_lock_.clear(std::memory_order_release);
        return true;
    }
    if (!waiting || cur_pid != 0) {
        target_transition_lock_.clear(std::memory_order_release);
        return false; // Attached to a different PID or non-zero waiting state
    }

    const uint64_t desired = (static_cast<uint64_t>(pid) << 32) | 0ULL;
    target_state_.store(desired, std::memory_order_release);
    target_transition_epoch_.fetch_add(1, std::memory_order_release);
    remove_recent_detached_locked(pid);
    on_target_changed(pid);
    target_transition_lock_.clear(std::memory_order_release);
    return true;
}

bool TriggerEngine::try_detach_pid(uint32_t pid) noexcept {
    if (pid == 0) return false;
    if (!has_target_name_.load(std::memory_order_acquire)) return false; // monitor-all mode: no-op
    acquire_spinlock(target_transition_lock_);
    const uint64_t current = target_state_.load(std::memory_order_acquire);
    const uint32_t cur_pid = static_cast<uint32_t>(current >> 32);
    const bool waiting = (current & 1ULL) != 0;
    if (waiting || cur_pid != pid) {
        // Idempotent success: already waiting or already switched to a new PID (Stop(A)->Start(B)),
        // provided `pid` is in the recent detach ring. Never-attached PIDs still return false.
        // Load-bearing for ProcessWatcher reconciliation when ETW wins the detach race;
        // do not change return semantics without updating ProcessWatcher::worker_loop.
        const bool was_this_pid = is_recent_detached_locked(pid);
        target_transition_lock_.clear(std::memory_order_release);
        return was_this_pid;
    }
    const uint64_t desired = (0ULL << 32) | 1ULL;
    target_state_.store(desired, std::memory_order_release);
    target_transition_epoch_.fetch_add(1, std::memory_order_release);
    record_recent_detached_locked(pid);
    on_target_changed(0);
    target_transition_lock_.clear(std::memory_order_release);
    return true;
}

void TriggerEngine::get_target_snapshot(uint32_t& out_pid, uint64_t& out_epoch) const noexcept {
    acquire_spinlock(target_transition_lock_);
    const uint64_t state = target_state_.load(std::memory_order_acquire);
    out_pid = static_cast<uint32_t>(state >> 32);
    out_epoch = target_transition_epoch_.load(std::memory_order_acquire);
    target_transition_lock_.clear(std::memory_order_release);
}

void TriggerEngine::update_target_pid_and_name(
    uint32_t pid,
    std::string_view process_name,
    bool waiting_for_process
) noexcept {
    wchar_t local_name[260]{};
    size_t local_name_len = 0;
    wchar_t local_exe[264]{};
    size_t local_exe_len = 0;
    prepare_utf16_target_buffers(process_name, local_name, local_name_len, local_exe, local_exe_len);

    acquire_spinlock(target_transition_lock_);
    const uint64_t prev = target_state_.load(std::memory_order_acquire);
    const uint32_t prev_pid = static_cast<uint32_t>(prev >> 32);
    const bool prev_waiting = (prev & 1ULL) != 0;

    std::memcpy(target_name_w_, local_name, sizeof(target_name_w_));
    target_name_w_len_ = local_name_len;
    std::memcpy(target_name_exe_w_, local_exe, sizeof(target_name_exe_w_));
    target_name_exe_w_len_ = local_exe_len;

    const uint64_t val = (static_cast<uint64_t>(pid) << 32) | (waiting_for_process ? 1ULL : 0ULL);
    target_state_.store(val, std::memory_order_release);
    target_transition_epoch_.fetch_add(1, std::memory_order_release);
    has_target_name_.store(!process_name.empty() || waiting_for_process || pid != 0, std::memory_order_release);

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

bool TriggerEngine::on_process_launched_utf16(
    uint32_t pid, std::wstring_view basename, uint64_t event_qpc
) noexcept {
    if (pid == 0 || !is_target_waiting() || basename.empty()) return false;

    acquire_spinlock(target_transition_lock_);
    const uint64_t current = target_state_.load(std::memory_order_acquire);
    const uint32_t cur_pid = static_cast<uint32_t>(current >> 32);
    const bool waiting = (current & 1ULL) != 0;

    if (!waiting || cur_pid != 0 || target_name_w_len_ == 0) {
        target_transition_lock_.clear(std::memory_order_release);
        return false;
    }

    const bool matched =
        equals_case_insensitive_w(basename, std::wstring_view(target_name_w_, target_name_w_len_)) ||
        (target_name_exe_w_len_ > 0 &&
         equals_case_insensitive_w(basename, std::wstring_view(target_name_exe_w_, target_name_exe_w_len_)));

    if (!matched) {
        target_transition_lock_.clear(std::memory_order_release);
        return false;
    }

    const uint64_t desired = (static_cast<uint64_t>(pid) << 32) | 0ULL;
    target_state_.store(desired, std::memory_order_release);
    target_transition_epoch_.fetch_add(1, std::memory_order_release);
    remove_recent_detached_locked(pid);
    on_target_changed(pid, event_qpc);
    target_transition_lock_.clear(std::memory_order_release);
    return true;
}

bool TriggerEngine::on_process_launched(uint32_t pid, std::string_view process_name) noexcept {
    if (pid == 0 || !is_target_waiting() || process_name.empty()) return false;
    wchar_t wbuf[260]{};
    const size_t wlen = decode_utf8_to_utf16_stack(process_name, wbuf, 259);
    if (wlen == 0) return false;
    return on_process_launched_utf16(pid, std::wstring_view(wbuf, wlen), 0);
}

void TriggerEngine::on_process_terminated(uint32_t pid) noexcept {
    if (pid == 0 || active_target_pid() != pid) return;
    try_detach_pid(pid);
}

double TriggerEngine::current_stream_baseline_ms_for_test(uint64_t stream_key, uint32_t pid, uint32_t tid) const noexcept {
    const uint64_t key = (stream_key != 0) ? stream_key : (static_cast<uint64_t>(pid) << 32 | tid);
    RollingFrameStats stats{};
    if (pacing_table_.peek(key, stats)) {
        return calculate_mean_ms(stats);
    }
    return 0.0;
}

size_t TriggerEngine::flush_pending_judder_episodes(uint64_t end_qpc) noexcept {
    if (!config_.enable_judder_detection) {
        return 0;
    }
    const uint8_t min_alts = std::max<uint8_t>(1, config_.judder_min_alternations);
    const uint32_t target_pid = active_target_pid();
    size_t flushed = 0;

    pacing_table_.for_each([&](uint64_t key, RollingFrameStats& stats) noexcept {
        if (stats.judder_episode_active != 1 || stats.judder_episode_alternations < min_alts) {
            return;
        }
        const uint64_t last_alt_qpc = stats.judder_episode_last_alt_qpc;
        const uint64_t start_qpc = stats.judder_episode_start_qpc;
        const uint64_t ep_dur_qpc = (last_alt_qpc >= start_qpc) ? (last_alt_qpc - start_qpc) : 0;
        const double ep_dur_ms = qpc_delta_to_ms(ep_dur_qpc, qpc_freq_);
        const double baseline_avg_ms = calculate_mean_ms(stats);
        const double baseline_fps = (baseline_avg_ms > 0.0) ? (1000.0 / baseline_avg_ms) : 0.0;
        const uint64_t trig_ts = (last_alt_qpc > 0) ? last_alt_qpc : end_qpc;
        const uint16_t alts = stats.judder_episode_alternations;
        const uint16_t max_swing_q100 = stats.judder_episode_max_swing_q100;

        clear_judder_episode(stats);

        const uint32_t pid = (target_pid != 0)
            ? target_pid
            : ((stats.owner_pid != 0) ? stats.owner_pid : static_cast<uint32_t>(key >> 32));
        const uint32_t tid = (target_pid != 0)
            ? 0u
            : ((stats.owner_pid != 0) ? stats.owner_tid : static_cast<uint32_t>(key & 0xFFFFFFFFULL));
        initiate_trigger_atomic(
            TriggerSource::FRAME_PACING_JUDDER,
            TriggerReason::CADENCE_JUDDER,
            trig_ts,
            ep_dur_ms,
            pid,
            tid,
            0,
            0,
            baseline_avg_ms,
            baseline_fps,
            1.0,
            alts,
            max_swing_q100
        );
        ++flushed;
    });

    return flushed;
}

size_t TriggerEngine::flush_pending_judder_episodes(
    uint64_t end_qpc,
    std::vector<FlushedTrigger>& out_triggers
) {
    if (!config_.enable_judder_detection) {
        return 0;
    }
    const uint8_t min_alts = std::max<uint8_t>(1, config_.judder_min_alternations);
    const uint32_t target_pid = active_target_pid();
    const double cfg_warn_ratio = resolve_configured_warn_ratio(config_.pacing_profile, config_.spike_multiplier);
    const double vblank_ms = vblank_interval_ms();
    const ReportSeverity min_sev = min_report_severity_.load(std::memory_order_acquire);
    size_t flushed = 0;

    pacing_table_.for_each([&](uint64_t key, RollingFrameStats& stats) {
        if (stats.judder_episode_active != 1 || stats.judder_episode_alternations < min_alts) {
            return;
        }
        const uint64_t last_alt_qpc = stats.judder_episode_last_alt_qpc;
        const uint64_t start_qpc = stats.judder_episode_start_qpc;
        const uint64_t ep_dur_qpc = (last_alt_qpc >= start_qpc) ? (last_alt_qpc - start_qpc) : 0;
        const double ep_dur_ms = qpc_delta_to_ms(ep_dur_qpc, qpc_freq_);
        const double baseline_avg_ms = calculate_mean_ms(stats);
        const double baseline_fps = (baseline_avg_ms > 0.0) ? (1000.0 / baseline_avg_ms) : 0.0;
        const uint64_t trig_ts = (last_alt_qpc > 0) ? last_alt_qpc : end_qpc;
        const uint16_t alts = stats.judder_episode_alternations;
        const uint16_t max_swing_q100 = stats.judder_episode_max_swing_q100;

        clear_judder_episode(stats);

        const uint32_t pid = (target_pid != 0)
            ? target_pid
            : ((stats.owner_pid != 0) ? stats.owner_pid : static_cast<uint32_t>(key >> 32));
        const uint32_t tid = (target_pid != 0)
            ? 0u
            : ((stats.owner_pid != 0) ? stats.owner_tid : static_cast<uint32_t>(key & 0xFFFFFFFFULL));

        const TriggerInfo candidate = make_trigger_info(
            TriggerSource::FRAME_PACING_JUDDER,
            TriggerReason::CADENCE_JUDDER,
            trig_ts,
            ep_dur_ms,
            pid,
            tid,
            0,
            0,
            baseline_avg_ms,
            baseline_fps,
            1.0,
            alts,
            max_swing_q100
        );

        const MetricSeverity sev = classify_severity(candidate, vblank_ms, cfg_warn_ratio);
        if (!meets_min_severity(sev, min_sev)) {
            record_filtered_event(
                TriggerSource::FRAME_PACING_JUDDER,
                TriggerReason::CADENCE_JUDDER,
                trig_ts,
                ep_dur_ms,
                baseline_avg_ms,
                1.0,
                pid,
                tid,
                0,
                FilterKind::SEVERITY_GATE,
                alts,
                max_swing_q100
            );
        } else {
            const uint64_t from_qpc = (trig_ts > pre_window_qpc_) ? (trig_ts - pre_window_qpc_) : 0;
            const uint64_t to_qpc = (trig_ts <= UINT64_MAX - post_window_qpc_) ? (trig_ts + post_window_qpc_) : UINT64_MAX;
            out_triggers.push_back(FlushedTrigger{ candidate, from_qpc, to_qpc });
        }
        ++flushed;
    });

    return flushed;
}

} // namespace stuttometer
