#include "gui_controller.hpp"
#include "gui_state.hpp"
#include "gui_i18n.hpp"
#include "stuttometer/session_bundle.hpp"
#include "stuttometer/constants.hpp"
#include "stuttometer/internal/gui_constants.hpp"
#include "stuttometer/internal/session_helpers.hpp"
#include "stuttometer/internal/async_report_writer.hpp"
#include <algorithm>
#include <iomanip>
#include <set>
#include <syncstream>
#include <tlhelp32.h>
#include <unordered_map>

namespace stuttometer::gui {

// -----------------------------------------------------------------------------
// GuiLogRedirector Implementation
// -----------------------------------------------------------------------------
GuiLogRedirector::GuiLogRedirector(HWND target_hwnd)
    : hwnd_(target_hwnd)
{
    old_cout_buf_ = std::cout.rdbuf(this);
    old_cerr_buf_ = std::cerr.rdbuf(this);
}

GuiLogRedirector::~GuiLogRedirector() {
    set_shutting_down(true);
    if (old_cout_buf_) std::cout.rdbuf(old_cout_buf_);
    if (old_cerr_buf_) std::cerr.rdbuf(old_cerr_buf_);
    flush_buffer();
}

void GuiLogRedirector::emit_line(std::string&& line) {
    if (line.empty()) return;

    // Send to Windows Debug Output unconditionally so no line is dropped
    std::string out = "[Stuttometer] " + line + "\n";
    OutputDebugStringA(out.c_str());

    if (!shutting_down_.load(std::memory_order_acquire) && hwnd_ && IsWindow(hwnd_)) {
        auto* p_msg = new std::string(std::move(line));
        if (!PostMessage(hwnd_, WM_STUTTO_LOG, 0, reinterpret_cast<LPARAM>(p_msg))) {
            delete p_msg;
        }
    }
}

std::streambuf::int_type GuiLogRedirector::overflow(int_type c) {
    std::string to_emit;
    if (c != traits_type::eof()) {
        std::lock_guard<std::mutex> lock(mutex_);
        if (c == '\n') {
            if (!line_buffer_.empty()) {
                to_emit = std::move(line_buffer_);
                line_buffer_.clear();
            }
        } else if (c != '\r') {
            line_buffer_ += static_cast<char>(c);
        }
    }
    if (!to_emit.empty()) {
        emit_line(std::move(to_emit));
    }
    return (c == traits_type::eof()) ? traits_type::not_eof(c) : c;
}

std::streamsize GuiLogRedirector::xsputn(const char* s, std::streamsize count) {
    std::vector<std::string> lines_to_emit;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        for (std::streamsize i = 0; i < count; ++i) {
            if (s[i] == '\n') {
                if (!line_buffer_.empty()) {
                    lines_to_emit.push_back(std::move(line_buffer_));
                    line_buffer_.clear();
                }
            } else if (s[i] != '\r') {
                line_buffer_ += s[i];
            }
        }
    }
    for (auto& l : lines_to_emit) {
        emit_line(std::move(l));
    }
    return count;
}

int GuiLogRedirector::sync() {
    // std::cerr has unitbuf enabled, triggering sync() after each operator<<.
    // Do not flush partial lines on intermediate syncs so multi-token logs stay on a single line.
    return 0;
}

void GuiLogRedirector::flush_buffer() {
    std::string line;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (line_buffer_.empty()) return;
        line = std::move(line_buffer_);
        line_buffer_.clear();
    }
    emit_line(std::move(line));
}

// -----------------------------------------------------------------------------
// GuiController Implementation
// -----------------------------------------------------------------------------
GuiController::GuiController(HWND main_hwnd)
    : hwnd_(main_hwnd)
{
    log_redirector_ = std::make_unique<GuiLogRedirector>(main_hwnd);
    session_benchmark_ = std::make_shared<SessionBenchmark>(get_qpc_frequency());
    persistent_session_mgr_ = std::make_unique<EtwSessionManager>();
}

GuiController::~GuiController() {
    shutdown();
}

void GuiController::apply_prewarm_policy_async(bool enabled, bool include_kernel) {
    prewarm_policy_enabled_.store(enabled, std::memory_order_release);
    if (shutting_down_.load(std::memory_order_acquire)) {
        return;
    }
    try {
        std::lock_guard<std::mutex> lock(worker_mutex_);
        if (shutting_down_.load(std::memory_order_acquire)) {
            return;
        }
        if (prewarm_thread_.joinable()) {
            prewarm_thread_.join();
        }
        const uint64_t my_epoch = session_epoch_.fetch_add(1, std::memory_order_acq_rel) + 1;
        prewarm_thread_ = std::thread([this, enabled, include_kernel, my_epoch]() {
            if (shutting_down_.load(std::memory_order_acquire) || !persistent_session_mgr_) {
                return;
            }
            if (!enabled) {
                if (!shutting_down_.load(std::memory_order_acquire) &&
                    persistent_session_mgr_->shutdown_sessions_if_idle()) {
                    if (is_busy() || shutting_down_.load(std::memory_order_acquire) ||
                        session_epoch_.load(std::memory_order_acquire) != my_epoch) {
                        return;
                    }
                    prewarm_failed_.store(false, std::memory_order_release);
                    prewarm_user_error_.store(0, std::memory_order_release);
                    prewarm_kernel_error_.store(0, std::memory_order_release);
                    {
                        std::lock_guard<std::mutex> sl(state_notify_mutex_);
                        prewarm_anticheat_driver_hint_.clear();
                    }
                    if (hwnd_ && IsWindow(hwnd_) && !shutting_down_.load(std::memory_order_acquire)) {
                        PostMessageW(hwnd_, WM_STUTTO_PREWARM_STATUS, 0, 0);
                    }
                }
                return;
            }

            if (is_busy() || shutting_down_.load(std::memory_order_acquire) ||
                session_epoch_.load(std::memory_order_acquire) != my_epoch) {
                return;
            }
            const auto res = persistent_session_mgr_->prewarm_sessions(include_kernel);
            if (is_busy() || shutting_down_.load(std::memory_order_acquire) ||
                session_epoch_.load(std::memory_order_acquire) != my_epoch) {
                return;
            }
            const uint32_t uerr = persistent_session_mgr_->user_start_error();
            const uint32_t kerr = persistent_session_mgr_->kernel_start_error();
            const bool failed = (res == SessionStartResult::FAILED ||
                                 res == SessionStartResult::DEGRADED_USER_ONLY ||
                                 res == SessionStartResult::DEGRADED_KERNEL_ONLY);
            std::string ac_hint;
            if (failed && is_running_as_admin() &&
                (uerr == ERROR_ACCESS_DENIED || kerr == ERROR_ACCESS_DENIED)) {
                ac_hint = detect_loaded_anticheat_driver_hint();
            }
            prewarm_user_error_.store(uerr, std::memory_order_release);
            prewarm_kernel_error_.store(kerr, std::memory_order_release);
            {
                std::lock_guard<std::mutex> sl(state_notify_mutex_);
                prewarm_anticheat_driver_hint_ = std::move(ac_hint);
            }
            prewarm_failed_.store(failed, std::memory_order_release);
            if (hwnd_ && IsWindow(hwnd_) && !shutting_down_.load(std::memory_order_acquire)) {
                PostMessageW(hwnd_, WM_STUTTO_PREWARM_STATUS, failed ? 1 : 0, 0);
            }
        });
    } catch (const std::exception& ex) {
        std::cerr << "[STUTTOMETER] Error: Failed to start ETW pre-warm thread: " << ex.what() << "\n";
    }
}

void GuiController::shutdown() {
    shutting_down_.store(true, std::memory_order_release);
    {
        std::lock_guard<std::mutex> lock(watcher_lifecycle_mutex_);
        watcher_stopping_ = true;
        watcher_.stop();
    }
    if (log_redirector_) {
        log_redirector_->set_shutting_down(true);
    }
    cancel_enumeration_.store(true, std::memory_order_release);
    stop_session_async();

    {
        std::lock_guard<std::mutex> lock(worker_mutex_);
        if (session_thread_.joinable()) {
            session_thread_.join();
        }
        if (prewarm_thread_.joinable()) {
            prewarm_thread_.join();
        }
        if (process_enum_thread_.joinable()) {
            process_enum_thread_.join();
        }
    }

    if (persistent_session_mgr_) {
        persistent_session_mgr_->shutdown_sessions();
    }

    log_redirector_.reset();
}

WatcherCallbacks GuiController::make_watcher_callbacks() {
    WatcherCallbacks cb;
    cb.user_data = this;

    // Lock ordering invariant: trigger_engine_mutex_ is held here, and
    // SessionBenchmark::retarget() acquires summary_mutex_ then attribution_mutex_.
    // The same nesting order is used in GuiController::update_target_filter().
    cb.try_attach = [](uint32_t pid, void* ud) -> bool {
        auto* self = static_cast<GuiController*>(ud);
        std::lock_guard<std::mutex> lock(self->trigger_engine_mutex_);
        if (!self->active_trigger_engine_) return false;
        if (!self->active_trigger_engine_->try_attach_pid(pid)) return false;
        if (self->session_benchmark_) {
            self->session_benchmark_->retarget(pid);
        }
        self->sync_target_foreground_for_engine(self->active_trigger_engine_.get(), pid, /*latch_ever_focused=*/true);
        if (self->session_benchmark_) {
            self->active_trigger_engine_->set_benchmark_sink(self->session_benchmark_.get());
        }
        if (self->hwnd_ && IsWindow(self->hwnd_)) {
            PostMessageW(self->hwnd_, WM_STUTTO_TARGET_ATTACHED, static_cast<WPARAM>(pid), 0);
        }
        return true;
    };
    cb.try_detach = [](uint32_t pid, void* ud) -> bool {
        auto* self = static_cast<GuiController*>(ud);
        std::lock_guard<std::mutex> lock(self->trigger_engine_mutex_);
        if (!self->active_trigger_engine_) return false;
        if (!self->active_trigger_engine_->try_detach_pid(pid)) return false;
        // Preserve completed session benchmark data on target exit instead of
        // wiping it via retarget(0). Detach the frame sink and latch duration.
        self->active_trigger_engine_->set_benchmark_sink(nullptr);
        if (self->session_benchmark_) {
            self->session_benchmark_->freeze_duration();
        }
        if (self->hwnd_ && IsWindow(self->hwnd_)) {
            PostMessageW(self->hwnd_, WM_STUTTO_TARGET_DETACHED, static_cast<WPARAM>(pid), 0);
        }
        return true;
    };
    cb.is_waiting = [](void* ud) -> bool {
        auto* self = static_cast<GuiController*>(ud);
        std::lock_guard<std::mutex> lock(self->trigger_engine_mutex_);
        return self->active_trigger_engine_ ? self->active_trigger_engine_->is_target_waiting() : false;
    };
    cb.get_active_pid = [](void* ud) -> uint32_t {
        auto* self = static_cast<GuiController*>(ud);
        std::lock_guard<std::mutex> lock(self->trigger_engine_mutex_);
        return self->active_trigger_engine_ ? self->active_trigger_engine_->active_target_pid() : 0;
    };
    cb.confirm_attach = [](uint32_t pid, void* ud) -> bool {
        auto* self = static_cast<GuiController*>(ud);
        std::lock_guard<std::mutex> lock(self->trigger_engine_mutex_);
        if (!self->active_trigger_engine_) return false;
        if (!self->active_trigger_engine_->confirm_attached_pid(pid)) return false;
        if (self->session_benchmark_) {
            self->session_benchmark_->retarget(pid);
        }
        self->sync_target_foreground_for_engine(self->active_trigger_engine_.get(), pid, /*latch_ever_focused=*/true);
        if (self->session_benchmark_) {
            self->active_trigger_engine_->set_benchmark_sink(self->session_benchmark_.get());
        }
        if (self->hwnd_ && IsWindow(self->hwnd_)) {
            PostMessageW(self->hwnd_, WM_STUTTO_TARGET_ATTACHED, static_cast<WPARAM>(pid), 0);
        }
        return true;
    };
    cb.get_transition_epoch = [](void* ud) -> uint64_t {
        auto* self = static_cast<GuiController*>(ud);
        std::lock_guard<std::mutex> lock(self->trigger_engine_mutex_);
        return self->active_trigger_engine_ ? self->active_trigger_engine_->target_transition_epoch() : 0;
    };
    cb.get_target_snapshot = [](uint32_t& out_pid, uint64_t& out_epoch, void* ud) {
        auto* self = static_cast<GuiController*>(ud);
        std::lock_guard<std::mutex> lock(self->trigger_engine_mutex_);
        if (self->active_trigger_engine_) {
            self->active_trigger_engine_->get_target_snapshot(out_pid, out_epoch);
        } else {
            out_pid = 0;
            out_epoch = 0;
        }
    };
    cb.on_attach_success = [](uint32_t pid, std::string_view name, void* ud) {
        auto* self = static_cast<GuiController*>(ud);
        self->refresh_display_timing_for_pid(pid);
        const std::wstring log_w = i18n::tr_fmt(
            i18n::StrId::LogWatcherAttachedFmt,
            {utf8_to_wstring(name), std::to_wstring(pid)});
        if (self->hwnd_ && IsWindow(self->hwnd_)) {
            auto* p_msg = new std::string(utf16_to_utf8(log_w));
            if (!PostMessage(self->hwnd_, WM_STUTTO_LOG, 0, reinterpret_cast<LPARAM>(p_msg))) {
                delete p_msg;
            }
        } else {
            append_engine_log(log_w);
        }
    };
    cb.on_detach_success = [](uint32_t /*pid*/, std::string_view name, void* ud) {
        auto* self = static_cast<GuiController*>(ud);
        const std::wstring log_w = i18n::tr_fmt(
            i18n::StrId::LogWatcherDetachedFmt,
            {utf8_to_wstring(name)});
        if (self->hwnd_ && IsWindow(self->hwnd_)) {
            auto* p_msg = new std::string(utf16_to_utf8(log_w));
            if (!PostMessage(self->hwnd_, WM_STUTTO_LOG, 0, reinterpret_cast<LPARAM>(p_msg))) {
                delete p_msg;
            }
        } else {
            append_engine_log(log_w);
        }
    };
    return cb;
}

bool GuiController::start_session_async(const GuiConfig& config) {
    std::lock_guard<std::mutex> lock(worker_mutex_);
    if (is_busy()) {
        return false;
    }

    if (session_thread_.joinable()) {
        session_thread_.join();
    }

    session_epoch_.fetch_add(1, std::memory_order_acq_rel);
    stop_worker_requested_.store(false, std::memory_order_release);
    last_kernel_start_error_.store(0, std::memory_order_release);
    last_user_start_error_.store(0, std::memory_order_release);
    session_degraded_kernel_.store(false, std::memory_order_release);
    session_degraded_user_.store(false, std::memory_order_release);
    last_start_failed_.store(false, std::memory_order_release);
    last_start_was_elevated_.store(false, std::memory_order_release);
    {
        std::lock_guard<std::mutex> wl(watcher_lifecycle_mutex_);
        watcher_stopping_ = false;
    }
    {
        std::lock_guard<std::mutex> sl(state_notify_mutex_);
        last_anticheat_driver_hint_.clear();
    }
    {
        std::lock_guard<std::mutex> tl(trigger_engine_mutex_);
        desired_target_pid_ = config.target_pid;
        desired_target_name_ = config.target_process_name;
        has_desired_target_override_ = false;
    }
    {
        std::lock_guard<std::mutex> state_lock(state_notify_mutex_);
        state_.store(GuiSessionState::STARTING, std::memory_order_release);
        post_state_change_locked(GuiSessionState::STARTING);
    }

    try {
        session_thread_ = std::thread(&GuiController::session_worker_loop, this, config);
    } catch (const std::exception& ex) {
        std::cerr << "[STUTTOMETER] Error: Failed to start session worker thread: " << ex.what() << "\n";
        {
            std::lock_guard<std::mutex> state_lock(state_notify_mutex_);
            state_.store(GuiSessionState::IDLE, std::memory_order_release);
            post_state_change_locked(GuiSessionState::IDLE);
        }
        return false;
    }
    return true;
}

void GuiController::stop_session_async() {
    std::lock_guard<std::mutex> state_lock(state_notify_mutex_);
    GuiSessionState cur = state_.load(std::memory_order_acquire);
    while (cur == GuiSessionState::STARTING ||
           cur == GuiSessionState::RUNNING ||
           cur == GuiSessionState::DEGRADED_USER_ONLY ||
           cur == GuiSessionState::DEGRADED_KERNEL_ONLY) {
        if (state_.compare_exchange_weak(cur, GuiSessionState::STOPPING,
                                         std::memory_order_acq_rel, std::memory_order_acquire)) {
            stop_worker_requested_.store(true, std::memory_order_release);
            post_state_change_locked(GuiSessionState::STOPPING);
            return;
        }
    }
    // Thread joins will complete on background worker and post IDLE
}

void GuiController::sync_target_foreground_for_engine(
    TriggerEngine* engine, uint32_t target_pid, bool latch_ever_focused
) noexcept {
    bool is_fg = true;
    if (target_pid != 0) {
        DWORD fg_pid = 0;
        HWND fg_wnd = GetForegroundWindow();
        if (fg_wnd) {
            GetWindowThreadProcessId(fg_wnd, &fg_pid);
        }
        is_fg = (fg_pid == target_pid);
    }
    const bool latch = (target_pid != 0) && latch_ever_focused;
    if (session_benchmark_) {
        session_benchmark_->set_target_foreground(is_fg, latch, target_pid);
    }
    if (engine) {
        engine->set_target_foreground(is_fg, latch, target_pid);
    }
}

void GuiController::notify_gui_activated() noexcept {
    gui_activated_seq_.fetch_add(1, std::memory_order_acq_rel);
    std::lock_guard<std::mutex> lock(trigger_engine_mutex_);
    const uint32_t active_pid = active_trigger_engine_
        ? active_trigger_engine_->active_target_pid()
        : 0;
    if (active_pid != 0) {
        if (session_benchmark_) {
            session_benchmark_->set_target_foreground(false, false, active_pid);
        }
        if (active_trigger_engine_) {
            active_trigger_engine_->set_target_foreground(false, false, active_pid);
        }
    }
}

void GuiController::sync_target_foreground_now(bool latch_ever_focused) noexcept {
    const uint64_t seq_before = gui_activated_seq_.load(std::memory_order_acquire);
    uint32_t target_pid = 0;
    {
        std::lock_guard<std::mutex> lock(trigger_engine_mutex_);
        if (!active_trigger_engine_) return;
        target_pid = active_trigger_engine_->active_target_pid();
    }
    // In Monitor-All or waiting mode (target_pid == 0), skip polling writes so we
    // cannot race with an ETW on_process_launched() attach on another thread.
    if (target_pid == 0) {
        return;
    }

    DWORD fg_pid = 0;
    HWND fg_wnd = GetForegroundWindow();
    if (fg_wnd) {
        GetWindowThreadProcessId(fg_wnd, &fg_pid);
    }
    const bool is_fg = (fg_pid == target_pid);

    std::lock_guard<std::mutex> lock(trigger_engine_mutex_);
    if (gui_activated_seq_.load(std::memory_order_acquire) != seq_before) {
        return; // GUI activation/deactivation/reset occurred while sampling
    }
    if (!active_trigger_engine_ || active_trigger_engine_->active_target_pid() != target_pid) {
        return; // Target PID changed while sampling
    }
    if (session_benchmark_) {
        session_benchmark_->set_target_foreground(is_fg, latch_ever_focused, target_pid);
    }
    active_trigger_engine_->set_target_foreground(is_fg, latch_ever_focused, target_pid);
}

void GuiController::notify_gui_deactivated() noexcept {
    gui_activated_seq_.fetch_add(1, std::memory_order_acq_rel);
    sync_target_foreground_now(/*latch_ever_focused=*/true);
}

void GuiController::clear_degraded_state() noexcept {
    if (!is_busy()) {
        last_kernel_start_error_.store(0, std::memory_order_release);
        last_user_start_error_.store(0, std::memory_order_release);
        session_degraded_kernel_.store(false, std::memory_order_release);
        session_degraded_user_.store(false, std::memory_order_release);
        last_start_failed_.store(false, std::memory_order_release);
        prewarm_failed_.store(false, std::memory_order_release);
        prewarm_user_error_.store(0, std::memory_order_release);
        prewarm_kernel_error_.store(0, std::memory_order_release);
        try {
            std::lock_guard<std::mutex> lock(state_notify_mutex_);
            last_anticheat_driver_hint_.clear();
            prewarm_anticheat_driver_hint_.clear();
        } catch (...) {}
    }
}

void GuiController::update_target_filter(uint32_t pid, const std::string& process_name) {
    if (!is_capturing()) {
        return;
    }
    // Always stop the old watcher BEFORE acquiring trigger_engine_mutex_ and retargeting,
    // preventing spurious detach/freeze/auto-stop callbacks mid-switch (A-22).
    {
        std::lock_guard<std::mutex> wlock(watcher_lifecycle_mutex_);
        watcher_.stop();
    }

    bool should_start_watcher = false;
    {
        std::lock_guard<std::mutex> lock(trigger_engine_mutex_);
        desired_target_pid_ = pid;
        desired_target_name_ = process_name;
        has_desired_target_override_ = true;
        if (active_trigger_engine_) {
            active_trigger_engine_->update_target_pid_and_name(pid, process_name, (pid == 0 && !process_name.empty()));
        }
        if (pid == 0 && process_name.empty()) {
            // Monitor-all mode: Detach sink FIRST, then retarget to 0 (Resolves S-9-1)
            if (active_trigger_engine_) {
                active_trigger_engine_->set_benchmark_sink(nullptr);
            }
            if (session_benchmark_) {
                session_benchmark_->retarget(0, CaptureMode::MONITOR_ALL);
            }
            sync_target_foreground_for_engine(active_trigger_engine_.get(), 0, /*latch_ever_focused=*/false);
        } else {
            // Targeted or waiting mode: Retarget & sync foreground FIRST, then attach sink
            if (session_benchmark_) {
                const CaptureMode next_mode = (pid != 0) ? CaptureMode::TARGETED : CaptureMode::WAITING_FOR_PROCESS;
                session_benchmark_->retarget(pid, next_mode);
            }
            sync_target_foreground_for_engine(active_trigger_engine_.get(), pid, /*latch_ever_focused=*/(pid != 0));
            if (active_trigger_engine_) {
                active_trigger_engine_->set_benchmark_sink(session_benchmark_.get());
            }
            if (!process_name.empty() && is_capturing()) {
                should_start_watcher = true;
            }
        }
    }

    if (should_start_watcher) {
        std::lock_guard<std::mutex> lock(watcher_lifecycle_mutex_);
        if (!watcher_stopping_ && is_capturing()) {
            watcher_.start(process_name, make_watcher_callbacks(), /* exact_match_only= */ true, pid);
        }
    } else if (pid != 0) {
        refresh_display_timing_for_pid(pid);
    }
}

void GuiController::refresh_display_timing_for_pid(uint32_t pid) noexcept {
    if (pid == 0) return;
    const DisplayRefreshInfo disp = query_display_refresh_info(pid);
    if (!disp.query_succeeded || disp.vblank_interval_ms <= 0.0) return;

    const bool auto_thresh = !present_threshold_manual_.load(std::memory_order_acquire);
    std::lock_guard<std::mutex> lock(trigger_engine_mutex_);
    if (active_trigger_engine_) {
        active_trigger_engine_->update_display_timing(
            disp.vblank_interval_ms,
            auto_thresh ? disp.vblank_interval_ms : 0.0);
    }
    if (auto_thresh && session_benchmark_) {
        session_benchmark_->set_pacing_context(
            active_pacing_profile_,
            disp.vblank_interval_ms,
            active_spike_multiplier_,
            active_min_spike_delta_ms_,
            active_frame_trigger_mode_);
    }
}

void GuiController::session_worker_loop(GuiConfig config) {
    try {
        const bool is_admin = is_running_as_admin();
        last_start_was_elevated_.store(is_admin, std::memory_order_release);
        if (!is_admin) {
            std::osyncstream(std::cerr) << utf16_to_utf8(i18n::tr(i18n::StrId::LogNotElevatedWarning)) << "\n";
        }
        uint32_t priv_err = 0;
        if (!enable_system_profile_privilege(&priv_err)) {
            std::osyncstream(std::cerr) << "[STUTTOMETER] Warning: Failed to enable SeSystemProfilePrivilege (Error "
                                        << priv_err << "). Kernel session may be degraded.\n";
        }

        const uint64_t qpc_freq = get_qpc_frequency();

        TriggerConfig trig_config;
        apply_detection_preset(config.detection_preset, trig_config, config);
        trig_config.window_pre_ms = config.window_pre_ms;
        trig_config.window_post_ms = config.window_post_ms;
        trig_config.present_threshold_ms = config.present_threshold_ms;
        trig_config.audio_trigger_enabled = config.enable_audio;
        trig_config.cooldown_ms = config.cooldown_ms;
        {
            std::lock_guard<std::mutex> lock(trigger_engine_mutex_);
            if (has_desired_target_override_) {
                config.target_pid = desired_target_pid_;
                config.target_process_name = desired_target_name_;
            }
        }
        trig_config.target_pid = config.target_pid;
        trig_config.target_process_name = config.target_process_name;
        trig_config.frame_trigger_mode = config.frame_trigger_mode;
        trig_config.pacing_profile = config.pacing_profile;
        trig_config.spike_multiplier = config.spike_multiplier;
        trig_config.min_spike_delta_ms = config.min_spike_delta_ms;
        trig_config.enable_judder_detection = config.enable_judder_detection;
        trig_config.judder_swing_ratio = config.judder_swing_ratio;
        trig_config.judder_min_alternations = config.judder_min_alternations;
        trig_config.min_report_severity = config.min_report_severity;
        trig_config.dwm_min_missed_vblanks = config.dwm_min_missed_vblanks;
        trig_config.kernel_frame_stall_min_missed_vblanks = config.kernel_frame_stall_min_missed_vblanks;

        DisplayRefreshInfo disp_info = query_display_refresh_info(config.target_pid);
        trig_config.vblank_interval_ms = disp_info.vblank_interval_ms;
        if (!config.present_threshold_manual) {
            trig_config.present_threshold_ms = disp_info.vblank_interval_ms;
        }
        if (config.present_threshold_manual && (config.present_threshold_ms > 2.0 * disp_info.vblank_interval_ms)) {
            std::wstringstream ss;
            ss << L"[CONFIG] Notice: Configured stutter threshold (" 
               << std::fixed << std::setprecision(1) << config.present_threshold_ms << L" ms) is >2.0x "
               << L"the detected display refresh interval ("
               << disp_info.vblank_interval_ms << L" ms, "
               << std::setprecision(0) << disp_info.refresh_rate_hz << L" Hz). "
               << L"Stutters under " << std::setprecision(1) << config.present_threshold_ms << L" ms will not be reported.";
            append_engine_log(ss.str());
        }

        auto trigger_engine = std::make_unique<TriggerEngine>(trig_config, qpc_freq);
        if (session_benchmark_) {
            session_benchmark_->set_pacing_context(
                config.pacing_profile,
                trig_config.present_threshold_ms,
                config.spike_multiplier,
                config.min_spike_delta_ms,
                config.frame_trigger_mode
            );
            if (config.target_pid != 0 || !config.target_process_name.empty()) {
                // Retarget BEFORE attaching sink (Resolves S-10-2); foreground is synced under lock upon publish
                const CaptureMode init_mode = (config.target_pid != 0)
                    ? CaptureMode::TARGETED
                    : CaptureMode::WAITING_FOR_PROCESS;
                session_benchmark_->retarget(config.target_pid, init_mode);
                trigger_engine->set_benchmark_sink(session_benchmark_.get());
            } else {
                // In monitor-all mode, retarget to 0 so no stale target PID persists from a prior session (sink remains null)
                session_benchmark_->retarget(0, CaptureMode::MONITOR_ALL);
            }
        }
        TriggerEngine* engine_ptr = trigger_engine.get();
        present_threshold_manual_.store(config.present_threshold_manual, std::memory_order_release);
        {
            std::lock_guard<std::mutex> lock(trigger_engine_mutex_);
            active_pacing_profile_ = config.pacing_profile;
            active_frame_trigger_mode_ = config.frame_trigger_mode;
            active_spike_multiplier_ = config.spike_multiplier;
            active_min_spike_delta_ms_ = config.min_spike_delta_ms;
            active_trigger_engine_ = std::move(trigger_engine);
            sync_target_foreground_for_engine(
                active_trigger_engine_.get(),
                config.target_pid,
                /*latch_ever_focused=*/(config.target_pid != 0)
            );
        }

        EtwSessionConfig etw_config = session_helpers::make_etw_config(config.provider_tier, config.enable_audio);

        const uint32_t requested_slots = (config.buffer_slots >= MIN_BUFFER_SLOTS) ? std::min(config.buffer_slots, MAX_BUFFER_SLOTS) : DEFAULT_BUFFER_SLOTS;
        const uint32_t slots = compute_recommended_buffer_slots(etw_config, requested_slots);
        if (slots > requested_slots) {
            std::cout << "[STUTTOMETER] Notice: Buffer capacity increased to 262,144 slots for active providers.\n";
        }
        FlightRecorder flight_recorder(slots);

        EtwSessionManager* session_mgr = persistent_session_mgr_.get();
        if (!session_mgr) {
            finish_session_idle();
            return;
        }

        // Declared strictly after flight_recorder so every exit path calls end_capture()
        // (or shutdown_sessions() when pre-warm policy is OFF) BEFORE flight_recorder unwinds
        // and BEFORE finish_session_idle() destroys active_trigger_engine_.
        struct CaptureSessionGuard {
            EtwSessionManager* mgr{nullptr};
            std::atomic<bool>* keep_warm{nullptr};
            bool active{false};
            void finish() noexcept {
                if (!active || !mgr) return;
                active = false;
                if (keep_warm && keep_warm->load(std::memory_order_acquire)) {
                    mgr->end_capture();
                } else {
                    mgr->shutdown_sessions();
                }
            }
            ~CaptureSessionGuard() noexcept {
                finish();
            }
        } capture_guard{session_mgr, &prewarm_policy_enabled_, false};

        session_mgr->set_target_pid(engine_ptr->active_target_pid());
        capture_guard.active = true;
        const auto start_result = session_mgr->begin_capture(flight_recorder, *engine_ptr, etw_config);
        const uint32_t kerr = session_mgr->kernel_start_error();
        const uint32_t uerr = session_mgr->user_start_error();
        last_kernel_start_error_.store(kerr, std::memory_order_release);
        last_user_start_error_.store(uerr, std::memory_order_release);
        std::string ac_hint;
        if (start_result != SessionStartResult::SUCCESS &&
            is_admin &&
            (kerr == ERROR_ACCESS_DENIED || uerr == ERROR_ACCESS_DENIED)) {
            ac_hint = detect_loaded_anticheat_driver_hint();
            std::lock_guard<std::mutex> sl(state_notify_mutex_);
            last_anticheat_driver_hint_ = ac_hint;
        }
        if (start_result == SessionStartResult::FAILED) {
            last_start_failed_.store(true, std::memory_order_release);
            std::osyncstream(std::cerr) << "[STUTTOMETER] Error: Failed to start ETW trace sessions (User: "
                                        << format_etw_start_error(uerr, is_admin)
                                        << ", Kernel: " << format_etw_start_error(kerr, is_admin)
                                        << (ac_hint.empty() ? std::string{} : (", driver hint: " + ac_hint))
                                        << ").\n";
            capture_guard.finish();
            finish_session_idle();
            return;
        }

        prewarm_failed_.store(false, std::memory_order_release);
        prewarm_user_error_.store(0, std::memory_order_release);
        prewarm_kernel_error_.store(0, std::memory_order_release);
        {
            std::lock_guard<std::mutex> sl(state_notify_mutex_);
            prewarm_anticheat_driver_hint_.clear();
        }

        if (stop_worker_requested_.load(std::memory_order_acquire)) {
            capture_guard.finish();
            finish_session_idle();
            return;
        }
        GuiSessionState target_state = GuiSessionState::RUNNING;
        if (start_result == SessionStartResult::DEGRADED_USER_ONLY) {
            target_state = GuiSessionState::DEGRADED_USER_ONLY;
            session_degraded_kernel_.store(true, std::memory_order_release);
        } else if (start_result == SessionStartResult::DEGRADED_KERNEL_ONLY) {
            target_state = GuiSessionState::DEGRADED_KERNEL_ONLY;
            session_degraded_user_.store(true, std::memory_order_release);
        }
        GuiSessionState expected_starting = GuiSessionState::STARTING;
        bool started_ok = false;
        {
            std::lock_guard<std::mutex> state_lock(state_notify_mutex_);
            started_ok = state_.compare_exchange_strong(expected_starting, target_state,
                                                        std::memory_order_acq_rel, std::memory_order_acquire);
            if (started_ok) {
                post_state_change_locked(target_state);
            }
        }
        if (!started_ok) {
            session_degraded_kernel_.store(false, std::memory_order_release);
            session_degraded_user_.store(false, std::memory_order_release);
            capture_guard.finish();
            finish_session_idle();
            return;
        }

    DriverSymbolResolver driver_resolver;
    CorrelatorThresholds thresholds = session_helpers::make_correlator_thresholds(config);
    CorrelationEngine correlator(driver_resolver, thresholds, session_mgr);

    // Dedicated background thread for asynchronous process name watcher (zero jitter on trigger loop)
    uint32_t watch_pid = config.target_pid;
    std::string watch_name = config.target_process_name;
    {
        {
            std::lock_guard<std::mutex> tl(trigger_engine_mutex_);
            if (has_desired_target_override_) {
                watch_pid = desired_target_pid_;
                watch_name = desired_target_name_;
            }
        }
        std::lock_guard<std::mutex> lock(watcher_lifecycle_mutex_);
        watcher_stopping_ = false;
        if (!watch_name.empty() && !stop_worker_requested_.load(std::memory_order_acquire) && is_capturing()) {
            watcher_.start(watch_name, make_watcher_callbacks(), /* exact_match_only= */ true, watch_pid);
        }
    }

    SessionBundleWriter bundle_writer;
    if (!config.output_dir.empty()) {
        std::error_code ec;
        std::filesystem::create_directories(std::filesystem::path(config.output_dir), ec);
        if (ec) {
            std::cerr << utf16_to_utf8(i18n::tr_fmt(i18n::StrId::LogAutoSaveDirFailedFmt, {utf8_to_wstring(ec.message())})) << "\n";
            config.output_dir.clear();
        } else if (config.auto_save_mode == AutoSaveMode::SESSION_BUNDLE) {
            std::string output_dir_utf8 = utf16_to_utf8(config.output_dir);
            std::replace(output_dir_utf8.begin(), output_dir_utf8.end(), '\\', '/');
            const CaptureMode initial_bundle_mode =
                (watch_pid != 0)
                    ? CaptureMode::TARGETED
                    : (!watch_name.empty()
                           ? CaptureMode::WAITING_FOR_PROCESS
                           : CaptureMode::MONITOR_ALL);
            const nlohmann::json cfg_snap = {
                {"provider_tier", config.provider_tier},
                {"capture_mode", capture_mode_to_string(initial_bundle_mode)},
                {"window_pre_ms", config.window_pre_ms},
                {"window_post_ms", config.window_post_ms},
                {"cooldown_ms", config.cooldown_ms},
                {"present_threshold_ms", trig_config.present_threshold_ms},
                {"hardware_vblank_ms", trig_config.vblank_interval_ms},
                {"target_process", config.target_process_name},
                {"output_dir", output_dir_utf8}
            };
            if (bundle_writer.open_in_dir(std::filesystem::path(config.output_dir), cfg_snap, config.redact)) {
                std::cout << utf16_to_utf8(i18n::tr(i18n::StrId::LogAutoSaveBundleEnabled)) << "\n";
            } else {
                std::cerr << utf16_to_utf8(i18n::tr(i18n::StrId::LogAutoSaveBundleFailed)) << "\n";
            }
        } else {
            std::cout << utf16_to_utf8(i18n::tr(i18n::StrId::LogAutoSaveReportsEnabled)) << "\n";
        }
    }

    JsonReporter reporter;
    // Declared strictly before async_writer so it outlives async_writer.stop();
    // mutated exclusively on async_writer's single worker thread for per-trigger saves.
    IdRemapper per_trigger_remapper;
    session_helpers::AsyncReportWriter async_writer;
    uint32_t report_count = 0;
    uint32_t loop_counter = 0;
    std::vector<EtwEventRecord> snapshot_buffer;
    snapshot_buffer.reserve(4096);
    uint32_t last_report_events_lost = 0;
    uint32_t last_report_buffers_lost = 0;
    bool short_dpc_warned = false;
    auto last_refresh_query_tp = std::chrono::steady_clock::now();

    while (!stop_worker_requested_.load(std::memory_order_relaxed)) {
        const uint64_t current_qpc = get_current_qpc();
        session_mgr->set_target_pid(engine_ptr->active_target_pid());
        TriggerInfo trigger_info;
        uint64_t from_qpc = 0;
        uint64_t to_qpc = 0;

        // Periodic ~10s display refresh & DWM PID re-query (catches monitor drags & dwm.exe restarts)
        const auto now_tp = std::chrono::steady_clock::now();
        if (now_tp - last_refresh_query_tp >= std::chrono::seconds(10)) {
            last_refresh_query_tp = now_tp;
            session_mgr->refresh_dwm_pid();
            uint32_t attached_pid = 0;
            {
                std::lock_guard<std::mutex> lock(trigger_engine_mutex_);
                if (active_trigger_engine_) {
                    attached_pid = active_trigger_engine_->active_target_pid();
                }
            }
            if (attached_pid != 0) {
                refresh_display_timing_for_pid(attached_pid);
            }
        }

        // Off-hot-path foreground tracking (~10ms cadence) to isolate alt-tab unfocused frames
        sync_target_foreground_now(/*latch_ever_focused=*/true);

        // Live metrics update (every ~200ms)
        if (++loop_counter % gui_constants::METRICS_UPDATE_INTERVAL_LOOPS == 0 && hwnd_ && IsWindow(hwnd_)) {
            auto* p_metrics = new GuiMetrics();
            const uint64_t head = flight_recorder.current_head();
            const uint64_t dropped = flight_recorder.total_dropped_events();
            p_metrics->total_events_recorded = (head >= dropped) ? (head - dropped) : head;

            if (!PostMessage(hwnd_, WM_STUTTO_METRICS, 0, reinterpret_cast<LPARAM>(p_metrics))) {
                delete p_metrics;
            }
        }

        // Detect if consumer degraded or failed during active capture
        if (!short_dpc_warned && session_mgr->short_dpc_drops() > 0) {
            short_dpc_warned = true;
            const uint32_t info_packed = session_mgr->short_dpc_first_info();
            const unsigned opcode = (info_packed >> 16) & 0xFFFFU;
            const unsigned len = info_packed & 0xFFFFU;
            std::cerr << "[ETW] Warning: DPC/ISR event opcode=" << opcode
                      << " UserDataLength=" << len
                      << " (< 16 bytes; 32-bit InitialTime schema unsupported, dropping).\n";
        }

        if (session_mgr->consumer_failed()) {
            if (session_mgr->kernel_consumer_failed()) {
                session_mgr->stop_kernel_session();
            }
            if (session_mgr->user_consumer_failed()) {
                session_mgr->stop_user_session();
            }
            if (!session_mgr->is_kernel_session_active() && !session_mgr->is_user_session_active()) {
                std::cerr << utf16_to_utf8(i18n::tr(i18n::StrId::LogAllConsumersStopped)) << "\n";
                stop_worker_requested_.store(true, std::memory_order_release);
            } else {
                auto cur = state_.load(std::memory_order_acquire);
                if (cur == GuiSessionState::RUNNING) {
                    const bool kern_fail = session_mgr->kernel_consumer_failed();
                    if (kern_fail) {
                        session_degraded_kernel_.store(true, std::memory_order_release);
                    } else {
                        session_degraded_user_.store(true, std::memory_order_release);
                    }
                    auto new_state = kern_fail ? GuiSessionState::DEGRADED_USER_ONLY : GuiSessionState::DEGRADED_KERNEL_ONLY;
                    std::lock_guard<std::mutex> state_lock(state_notify_mutex_);
                    if (state_.compare_exchange_strong(cur, new_state, std::memory_order_acq_rel, std::memory_order_acquire)) {
                        post_state_change_locked(new_state);
                    }
                } else if ((cur == GuiSessionState::DEGRADED_USER_ONLY && session_mgr->user_consumer_failed()) ||
                           (cur == GuiSessionState::DEGRADED_KERNEL_ONLY && session_mgr->kernel_consumer_failed())) {
                    std::cerr << "[STUTTOMETER] Error: All ETW trace consumers terminated unexpectedly.\n";
                    stop_worker_requested_.store(true, std::memory_order_release);
                }
            }
        }

        bool triggered = false;
        {
            std::lock_guard<std::mutex> lock(trigger_engine_mutex_);
            if (active_trigger_engine_) {
                triggered = active_trigger_engine_->poll_state(current_qpc, trigger_info, from_qpc, to_qpc);
            }
        }

        if (triggered) {
            struct ReportScopeGuard {
                std::unique_ptr<TriggerEngine>& engine_ptr;
                std::mutex& engine_mtx;
                bool skip_cooldown{false};
                ~ReportScopeGuard() {
                    std::lock_guard<std::mutex> lock(engine_mtx);
                    if (engine_ptr) {
                        engine_ptr->on_report_completed(get_current_qpc(), skip_cooldown);
                    }
                }
            } guard{active_trigger_engine_, trigger_engine_mutex_};

            try {
                uint64_t drops = 0;
                session_helpers::capture_trigger_snapshot(*session_mgr, flight_recorder, from_qpc, to_qpc, snapshot_buffer, drops);

                ProviderContext p_ctx = session_helpers::build_provider_context(*session_mgr, etw_config);
                p_ctx.etw_events_lost_delta = (p_ctx.etw_events_lost >= last_report_events_lost)
                    ? (p_ctx.etw_events_lost - last_report_events_lost)
                    : p_ctx.etw_events_lost;
                p_ctx.etw_buffers_lost_delta = (p_ctx.etw_buffers_lost >= last_report_buffers_lost)
                    ? (p_ctx.etw_buffers_lost - last_report_buffers_lost)
                    : p_ctx.etw_buffers_lost;
                last_report_events_lost = p_ctx.etw_events_lost;
                last_report_buffers_lost = p_ctx.etw_buffers_lost;

                uint64_t unpaired_evicts = session_mgr->unpaired_evictions();
                uint64_t ins_failures = session_mgr->insertion_failures();

                const double effective_post_ms = (to_qpc > trigger_info.trigger_timestamp_qpc)
                    ? qpc_delta_to_ms(to_qpc - trigger_info.trigger_timestamp_qpc, qpc_freq)
                    : config.window_post_ms;

                double live_present_thresh = trig_config.present_threshold_ms;
                double live_vblank_ms = trig_config.vblank_interval_ms;
                bool live_is_targeted = (trig_config.target_pid != 0 || !trig_config.target_process_name.empty());
                {
                    std::lock_guard<std::mutex> lock(trigger_engine_mutex_);
                    if (active_trigger_engine_) {
                        live_present_thresh = active_trigger_engine_->present_threshold_ms();
                        live_vblank_ms = active_trigger_engine_->vblank_interval_ms();
                        live_is_targeted = active_trigger_engine_->is_targeted_mode();
                    }
                }

                CorrelateOptions correlate_opts{
                    .window_pre_ms = config.window_pre_ms,
                    .window_post_ms = effective_post_ms,
                    .present_threshold_ms = live_present_thresh,
                    .hardware_vblank_ms = live_vblank_ms,
                    .provider_tier = config.provider_tier,
                    .redact = config.redact,
                    .judder_swing_ratio = config.judder_swing_ratio,
                    .enable_transition_salience = config.enable_transition_salience,
                    .dwm_pid = session_mgr->dwm_pid(),
                    .correlation_post_ms = config.window_post_ms,
                    .configured_warn_ratio = resolve_configured_warn_ratio(
                        trig_config.pacing_profile, trig_config.spike_multiplier),
                    .capture_mode = live_is_targeted ? CaptureMode::TARGETED : CaptureMode::MONITOR_ALL
                };

                auto report = correlator.correlate(snapshot_buffer, trigger_info, qpc_freq, correlate_opts, p_ctx, drops, unpaired_evicts, ins_failures, flight_recorder.total_dropped_events());
                guard.skip_cooldown = should_suppress_event_context(report.event_context);

                // Auto-save report(s) to disk asynchronously if configured
                if (!config.output_dir.empty()) {
                    const uint32_t seq_idx = report_count;
                    const bool use_bundle = (config.auto_save_mode == AutoSaveMode::SESSION_BUNDLE);
                    const bool bundle_open = bundle_writer.is_open();
                    async_writer.enqueue([report_copy = report,
                                          output_dir = config.output_dir,
                                          use_bundle,
                                          bundle_open,
                                          seq_idx,
                                          current_qpc,
                                          redact = config.redact,
                                          &reporter,
                                          &per_trigger_remapper,
                                          &bundle_writer]() {
                        if (use_bundle) {
                            if (bundle_open && bundle_writer.is_open() && !bundle_writer.write_report(report_copy, redact)) {
                                std::cerr << "[STUTTOMETER] Warning: Failed to append report to session bundle.\n";
                            }
                        } else {
                            session_helpers::save_per_trigger_reports(
                                report_copy, std::filesystem::path(output_dir), seq_idx, current_qpc, redact, reporter,
                                "[STUTTOMETER] Warning: ", redact ? &per_trigger_remapper : nullptr);
                        }
                    });
                }
                ++report_count;

                if (session_benchmark_) {
                    session_benchmark_->ingest_report(report);
                }

                // Transfer ownership of report + raw window snapshot across thread boundary only on success
                auto payload = std::make_unique<TriggerGuiPayload>();
                payload->report = std::move(report);
                payload->raw_window = snapshot_buffer;
                if (hwnd_ && IsWindow(hwnd_)) {
                    if (PostMessage(hwnd_, WM_STUTTO_TRIGGER, 0, reinterpret_cast<LPARAM>(payload.get()))) {
                        payload.release();
                    }
                }
            } catch (const std::exception& ex) {
                std::cerr << "[STUTTOMETER] Exception during correlation: " << ex.what() << "\n";
            }
        }

        std::this_thread::sleep_for(std::chrono::milliseconds(gui_constants::SESSION_LOOP_SLEEP_MS));
    }

    {
        std::lock_guard<std::mutex> lock(watcher_lifecycle_mutex_);
        watcher_stopping_ = true;
        watcher_.stop();
    }

    // Snapshot session-level provider & cache diagnostics BEFORE end_capture() clears them.
    const ProviderContext final_p_ctx_base = session_helpers::build_provider_context(*session_mgr, etw_config);
    const uint64_t final_unpaired_evicts = session_mgr->unpaired_evictions();
    const uint64_t final_ins_failures = session_mgr->insertion_failures();
    const uint32_t final_dwm_pid = session_mgr->dwm_pid();

    // End capture (keeps persistent sessions warm when prewarm_policy_enabled_ is true).
    // Clear resolved antimalware paths strictly after post-quiescence judder correlation finishes.
    capture_guard.finish();
    struct ResolvedPathCacheGuard {
        EtwSessionManager* mgr{nullptr};
        ~ResolvedPathCacheGuard() noexcept {
            if (mgr) {
                mgr->clear_resolved_path_cache();
            }
        }
    } path_cache_guard{session_mgr};
    std::vector<TriggerEngine::FlushedTrigger> flushed_judder;
    double final_present_thresh = trig_config.present_threshold_ms;
    double final_vblank_ms = trig_config.vblank_interval_ms;
    bool final_is_targeted = (trig_config.target_pid != 0 || !trig_config.target_process_name.empty());
    {
        std::lock_guard<std::mutex> lock(trigger_engine_mutex_);
        if (active_trigger_engine_) {
            final_present_thresh = active_trigger_engine_->present_threshold_ms();
            final_vblank_ms = active_trigger_engine_->vblank_interval_ms();
            final_is_targeted = active_trigger_engine_->is_targeted_mode();
            active_trigger_engine_->flush_pending_judder_episodes(get_current_qpc(), flushed_judder);
        }
    }

    for (const auto& ft : flushed_judder) {
        try {
            uint64_t drops = 0;
            flight_recorder.snapshot(ft.from_qpc, ft.to_qpc, snapshot_buffer, &drops);

            ProviderContext p_ctx = final_p_ctx_base;
            p_ctx.etw_events_lost_delta = (p_ctx.etw_events_lost >= last_report_events_lost)
                ? (p_ctx.etw_events_lost - last_report_events_lost)
                : p_ctx.etw_events_lost;
            p_ctx.etw_buffers_lost_delta = (p_ctx.etw_buffers_lost >= last_report_buffers_lost)
                ? (p_ctx.etw_buffers_lost - last_report_buffers_lost)
                : p_ctx.etw_buffers_lost;
            last_report_events_lost = p_ctx.etw_events_lost;
            last_report_buffers_lost = p_ctx.etw_buffers_lost;

            const double effective_post_ms = (ft.to_qpc > ft.info.trigger_timestamp_qpc)
                ? qpc_delta_to_ms(ft.to_qpc - ft.info.trigger_timestamp_qpc, qpc_freq)
                : config.window_post_ms;

            CorrelateOptions correlate_opts{
                .window_pre_ms = config.window_pre_ms,
                .window_post_ms = effective_post_ms,
                .present_threshold_ms = final_present_thresh,
                .hardware_vblank_ms = final_vblank_ms,
                .provider_tier = config.provider_tier,
                .redact = config.redact,
                .judder_swing_ratio = config.judder_swing_ratio,
                .enable_transition_salience = config.enable_transition_salience,
                .dwm_pid = final_dwm_pid,
                .correlation_post_ms = config.window_post_ms,
                .configured_warn_ratio = resolve_configured_warn_ratio(
                    trig_config.pacing_profile, trig_config.spike_multiplier),
                .capture_mode = final_is_targeted ? CaptureMode::TARGETED : CaptureMode::MONITOR_ALL
            };

            auto report = correlator.correlate(
                snapshot_buffer, ft.info, qpc_freq, correlate_opts, p_ctx,
                drops, final_unpaired_evicts, final_ins_failures, flight_recorder.total_dropped_events());

            if (!config.output_dir.empty()) {
                const uint32_t seq_idx = report_count;
                const uint64_t flush_qpc = get_current_qpc();
                const bool use_bundle = (config.auto_save_mode == AutoSaveMode::SESSION_BUNDLE);
                const bool bundle_open = bundle_writer.is_open();
                async_writer.enqueue([report_copy = report,
                                      output_dir = config.output_dir,
                                      use_bundle,
                                      bundle_open,
                                      seq_idx,
                                      flush_qpc,
                                      redact = config.redact,
                                      &reporter,
                                      &per_trigger_remapper,
                                      &bundle_writer]() {
                    if (use_bundle) {
                        if (bundle_open && bundle_writer.is_open() && !bundle_writer.write_report(report_copy, redact)) {
                            std::cerr << "[STUTTOMETER] Warning: Failed to append report to session bundle.\n";
                        }
                    } else {
                        session_helpers::save_per_trigger_reports(
                            report_copy, std::filesystem::path(output_dir), seq_idx, flush_qpc, redact, reporter,
                            "[STUTTOMETER] Warning: ", redact ? &per_trigger_remapper : nullptr);
                    }
                });
            }
            ++report_count;

            if (session_benchmark_) {
                session_benchmark_->ingest_report(report);
            }

            if (!shutting_down_.load(std::memory_order_acquire) && hwnd_ && IsWindow(hwnd_)) {
                auto payload = std::make_unique<TriggerGuiPayload>();
                payload->report = std::move(report);
                payload->raw_window = snapshot_buffer;
                if (PostMessage(hwnd_, WM_STUTTO_TRIGGER, 0, reinterpret_cast<LPARAM>(payload.get()))) {
                    payload.release();
                }
            }
        } catch (const std::exception& ex) {
            std::cerr << "[STUTTOMETER] Exception during flushed judder correlation: " << ex.what() << "\n";
        }
    }

    // Drain any queued report writes before closing the session bundle
    async_writer.stop();

    if (session_benchmark_) {
        session_benchmark_->freeze_duration();
    }

    if (bundle_writer.is_open()) {
        if (session_benchmark_) {
            // Pass unredacted summary so SessionBundleWriter::write_summary remaps target_pid
            // through the shared session IdRemapper (aligning summary.target_pid with reports[]).
            bundle_writer.write_summary(session_benchmark_->get_summary(false));
        } else {
            bundle_writer.write_cli_summary(report_count, 0.0);
        }
        bundle_writer.close();
    }

    finish_session_idle();
    } catch (const std::exception& ex) {
        std::cerr << "[STUTTOMETER] Fatal error in session worker loop: " << ex.what() << "\n";
        finish_session_idle(/*stop_watcher=*/true);
    } catch (...) {
        std::cerr << "[STUTTOMETER] Unknown fatal error in session worker loop.\n";
        finish_session_idle(/*stop_watcher=*/true);
    }
}

void GuiController::finish_session_idle(bool stop_watcher) noexcept {
    if (stop_watcher) {
        std::lock_guard<std::mutex> lock(watcher_lifecycle_mutex_);
        watcher_stopping_ = true;
        watcher_.stop();
    }
    {
        std::unique_ptr<TriggerEngine> engine_to_destroy;
        {
            std::lock_guard<std::mutex> lock(trigger_engine_mutex_);
            engine_to_destroy = std::move(active_trigger_engine_);
        }
    }
    {
        std::lock_guard<std::mutex> state_lock(state_notify_mutex_);
        state_.store(GuiSessionState::IDLE, std::memory_order_release);
        post_state_change_locked(GuiSessionState::IDLE);
    }
}

// -----------------------------------------------------------------------------
// Graphical Process Enumerator (EnumWindows)
// -----------------------------------------------------------------------------
namespace {
struct EnumContext {
    std::atomic<bool>* cancel_flag{nullptr};
    ProcessList list;
    std::set<uint32_t> seen_pids;
    std::unordered_map<DWORD, std::wstring> toolhelp_fallback_map;
    bool toolhelp_loaded{false};
};

BOOL CALLBACK EnumWindowsProc(HWND hwnd, LPARAM lParam) {
    auto* ctx = reinterpret_cast<EnumContext*>(lParam);
    if (ctx && ctx->cancel_flag && ctx->cancel_flag->load(std::memory_order_relaxed)) {
        return FALSE;
    }

    if (!IsWindowVisible(hwnd)) return TRUE;

    // Check window style (exclude tool windows and zero-size windows)
    LONG_PTR ex_style = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
    if (ex_style & WS_EX_TOOLWINDOW) return TRUE;

    RECT rc;
    GetWindowRect(hwnd, &rc);
    if ((rc.right - rc.left) <= 0 || (rc.bottom - rc.top) <= 0) return TRUE;

    DWORD pid = 0;
    GetWindowThreadProcessId(hwnd, &pid);
    if (pid == 0 || pid == GetCurrentProcessId()) return TRUE;

    if (ctx->seen_pids.contains(pid)) return TRUE;

    // Guard against hung processes blocking cross-process WM_GETTEXT
    if (IsHungAppWindow(hwnd)) return TRUE;

    wchar_t title_buf[256] = {0};
    DWORD_PTR result_len = 0;
    LRESULT lr = SendMessageTimeoutW(
        hwnd,
        WM_GETTEXT,
        static_cast<WPARAM>(std::size(title_buf)),
        reinterpret_cast<LPARAM>(title_buf),
        SMTO_ABORTIFHUNG | SMTO_BLOCK,
        100,
        &result_len
    );
    if (lr == 0 || result_len == 0) return TRUE;
    title_buf[std::size(title_buf) - 1] = L'\0';

    std::wstring exe_name;
    HANDLE hProcess = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (hProcess) {
        std::wstring full_path(4096, L'\0');
        DWORD path_size = static_cast<DWORD>(full_path.size());
        if (QueryFullProcessImageNameW(hProcess, 0, full_path.data(), &path_size)) {
            full_path.resize(path_size);
            size_t last_slash = full_path.find_last_of(L"\\/");
            exe_name = (last_slash != std::wstring::npos) ? full_path.substr(last_slash + 1) : full_path;
        }
        CloseHandle(hProcess);
    } else if (GetLastError() == ERROR_ACCESS_DENIED) {
        // Lazy Toolhelp32 fallback for anti-cheat / PPL processes (A-25)
        if (!ctx->toolhelp_loaded) {
            ctx->toolhelp_loaded = true;
            HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
            if (snap != INVALID_HANDLE_VALUE) {
                PROCESSENTRY32W pe{};
                pe.dwSize = sizeof(pe);
                if (Process32FirstW(snap, &pe)) {
                    do {
                        if (pe.th32ProcessID != 0 && pe.th32ProcessID != 4) {
                            ctx->toolhelp_fallback_map.emplace(pe.th32ProcessID, pe.szExeFile);
                        }
                    } while (Process32NextW(snap, &pe));
                }
                CloseHandle(snap);
            }
        }
        auto it = ctx->toolhelp_fallback_map.find(pid);
        if (it != ctx->toolhelp_fallback_map.end()) {
            exe_name = it->second;
        }
    }

    if (!exe_name.empty()) {
        ProcessEntry entry;
        entry.pid = pid;
        entry.name = std::move(exe_name);
        entry.window_title = std::wstring(title_buf);
        ctx->seen_pids.insert(pid);
        ctx->list.push_back(std::move(entry));
    }

    return TRUE;
}
} // namespace

void GuiController::enumerate_graphical_processes_async() {
    bool expected = false;
    if (!is_enumerating_.compare_exchange_strong(expected, true, std::memory_order_acq_rel)) {
        return; // Scan already in flight, ignore rapid clicks
    }

    try {
        std::lock_guard<std::mutex> lock(worker_mutex_);
        if (process_enum_thread_.joinable()) {
            process_enum_thread_.join();
        }
        if (cancel_enumeration_.load(std::memory_order_acquire)) {
            is_enumerating_.store(false, std::memory_order_release);
            return;
        }
        process_enum_thread_ = std::thread([this]() {
            EnumContext ctx;
            ctx.cancel_flag = &cancel_enumeration_;
            EnumWindows(EnumWindowsProc, reinterpret_cast<LPARAM>(&ctx));

            if (cancel_enumeration_.load(std::memory_order_acquire)) {
                is_enumerating_.store(false, std::memory_order_release);
                return;
            }

            // Sort alphabetically by exe name (case-insensitive)
            std::sort(ctx.list.begin(), ctx.list.end(), [](const ProcessEntry& a, const ProcessEntry& b) {
                return _wcsicmp(a.name.c_str(), b.name.c_str()) < 0;
            });

            is_enumerating_.store(false, std::memory_order_release);

            if (cancel_enumeration_.load(std::memory_order_acquire)) {
                return;
            }

            auto p_list = std::make_unique<ProcessList>(std::move(ctx.list));
            if (hwnd_ && IsWindow(hwnd_)) {
                if (PostMessage(hwnd_, WM_STUTTO_PROCESSES_UPDATED, 0, reinterpret_cast<LPARAM>(p_list.get()))) {
                    p_list.release();
                }
            }
        });
    } catch (const std::exception& ex) {
        std::cerr << "[STUTTOMETER] Error: Failed to start process enumeration thread: " << ex.what() << "\n";
        is_enumerating_.store(false, std::memory_order_release);
    }
}

} // namespace stuttometer::gui
