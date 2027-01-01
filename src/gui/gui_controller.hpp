#pragma once

#include "stuttometer/flight_recorder.hpp"
#include "stuttometer/trigger_engine.hpp"
#include "stuttometer/session_benchmark.hpp"
#include "stuttometer/correlator.hpp"
#include "stuttometer/json_reporter.hpp"
#include "stuttometer/etw_session.hpp"
#include "stuttometer/privilege_utils.hpp"
#include "stuttometer/internal/process_watcher.hpp"
#include <stuttometer/gui_config.hpp>

#include <windows.h>
#include <string>
#include <vector>
#include <memory>
#include <atomic>
#include <thread>
#include <mutex>
#include <iostream>
#include <sstream>

namespace stuttometer::gui {

struct TriggerGuiPayload {
    DiagnosticReport report;
    std::vector<EtwEventRecord> raw_window;
};

// Custom Win32 notification messages
constexpr UINT WM_STUTTO_STATE_CHANGE        = WM_USER + 101; // WPARAM: GuiSessionState
constexpr UINT WM_STUTTO_TRIGGER             = WM_USER + 102; // LPARAM: TriggerGuiPayload* (caller takes ownership)
constexpr UINT WM_STUTTO_METRICS             = WM_USER + 103; // LPARAM: GuiMetrics* (caller takes ownership)
constexpr UINT WM_STUTTO_PROCESSES_UPDATED   = WM_USER + 104; // LPARAM: ProcessList* (caller takes ownership)
constexpr UINT WM_STUTTO_LOG                 = WM_USER + 105; // LPARAM: std::string* (caller takes ownership)
constexpr UINT WM_STUTTO_TARGET_ATTACHED     = WM_USER + 106; // WPARAM: uint32_t pid
constexpr UINT WM_STUTTO_TARGET_DETACHED     = WM_USER + 107; // WPARAM: uint32_t pid
constexpr UINT WM_STUTTO_PREWARM_STATUS      = WM_USER + 108; // Scalar notification: pre-warm state changed
constexpr UINT WM_STUTTO_LANGUAGE_CHANGED    = WM_USER + 109; // Active UI language changed; refresh live surfaces

enum class GuiSessionState : uint32_t {
    IDLE = 0,
    STARTING = 1,
    RUNNING = 2,
    DEGRADED_USER_ONLY = 3,
    DEGRADED_KERNEL_ONLY = 4,
    STOPPING = 5
};

using stuttometer::GuiConfig;
using stuttometer::OsdPosition;

struct GuiMetrics {
    uint64_t total_events_recorded{0};
};

struct ProcessEntry {
    uint32_t pid{0};
    std::wstring name;
    std::wstring window_title;

    bool operator==(const ProcessEntry& other) const = default;
};

using ProcessList = std::vector<ProcessEntry>;

// Thread-safe streambuf redirector to intercept std::cout and std::cerr in WIN32 subsystem
class GuiLogRedirector : public std::streambuf {
public:
    explicit GuiLogRedirector(HWND target_hwnd);
    ~GuiLogRedirector() override;

    void set_shutting_down(bool val) noexcept { shutting_down_.store(val, std::memory_order_release); }

protected:
    int_type overflow(int_type c) override;
    std::streamsize xsputn(const char* s, std::streamsize count) override;
    int sync() override;

private:
    void flush_buffer();
    void emit_line(std::string&& line);

    HWND hwnd_{nullptr};
    std::streambuf* old_cout_buf_{nullptr};
    std::streambuf* old_cerr_buf_{nullptr};
    std::string line_buffer_;
    std::mutex mutex_;
    std::atomic<bool> shutting_down_{false};
};

class GuiController {
public:
    explicit GuiController(HWND main_hwnd);
    ~GuiController();

    // Start background ETW session asynchronously
    bool start_session_async(const GuiConfig& config);

    // Stop background ETW session asynchronously and join worker threads
    void stop_session_async();

    // Scan running graphical applications asynchronously (EnumWindows)
    void enumerate_graphical_processes_async();

    // Update target PID/process while running
    void update_target_filter(uint32_t pid, const std::string& process_name);

    // Apply persistent ETW pre-warm policy asynchronously (on launch, settings save, or resume)
    void apply_prewarm_policy_async(bool enabled, bool include_kernel);

    // Clean shutdown: stops and joins all threads, drains queue, tears down pre-warmed sessions
    void shutdown();

    GuiSessionState current_state() const noexcept {
        return state_.load(std::memory_order_acquire);
    }

    bool is_busy() const noexcept {
        auto s = current_state();
        return s != GuiSessionState::IDLE;
    }

    bool is_capturing() const noexcept {
        auto s = current_state();
        return s == GuiSessionState::RUNNING || s == GuiSessionState::DEGRADED_USER_ONLY || s == GuiSessionState::DEGRADED_KERNEL_ONLY || s == GuiSessionState::STARTING;
    }

    std::shared_ptr<SessionBenchmark> get_session_benchmark() const noexcept {
        return session_benchmark_;
    }

    // Lock-free / synchronized foreground hints from UI thread and worker loop.
    void notify_gui_activated() noexcept;
    void notify_gui_deactivated() noexcept;
    void sync_target_foreground_now(bool latch_ever_focused = true) noexcept;
    void clear_degraded_state() noexcept;

    [[nodiscard]] uint32_t last_kernel_start_error() const noexcept {
        return last_kernel_start_error_.load(std::memory_order_acquire);
    }
    [[nodiscard]] uint32_t last_user_start_error() const noexcept {
        return last_user_start_error_.load(std::memory_order_acquire);
    }
    [[nodiscard]] bool session_degraded_kernel() const noexcept {
        return session_degraded_kernel_.load(std::memory_order_acquire);
    }
    [[nodiscard]] bool session_degraded_user() const noexcept {
        return session_degraded_user_.load(std::memory_order_acquire);
    }
    [[nodiscard]] bool last_start_failed() const noexcept {
        return last_start_failed_.load(std::memory_order_acquire);
    }
    [[nodiscard]] bool last_start_was_elevated() const noexcept {
        return last_start_was_elevated_.load(std::memory_order_acquire);
    }
    [[nodiscard]] std::string last_anticheat_driver_hint() const {
        std::lock_guard<std::mutex> lock(state_notify_mutex_);
        return last_anticheat_driver_hint_;
    }
    [[nodiscard]] bool prewarm_failed() const noexcept {
        return prewarm_failed_.load(std::memory_order_acquire);
    }
    [[nodiscard]] uint32_t prewarm_user_error() const noexcept {
        return prewarm_user_error_.load(std::memory_order_acquire);
    }
    [[nodiscard]] uint32_t prewarm_kernel_error() const noexcept {
        return prewarm_kernel_error_.load(std::memory_order_acquire);
    }
    [[nodiscard]] std::string prewarm_anticheat_driver_hint() const {
        std::lock_guard<std::mutex> lock(state_notify_mutex_);
        return prewarm_anticheat_driver_hint_;
    }

private:
    void session_worker_loop(GuiConfig config);
    void finish_session_idle(bool stop_watcher = false) noexcept;
    void refresh_display_timing_for_pid(uint32_t pid) noexcept;
    void sync_target_foreground_for_engine(TriggerEngine* engine, uint32_t target_pid, bool latch_ever_focused = true) noexcept;
    void post_state_change_locked(GuiSessionState s) noexcept {
        if (hwnd_ && IsWindow(hwnd_)) {
            PostMessage(hwnd_, WM_STUTTO_STATE_CHANGE, static_cast<WPARAM>(s), 0);
        }
    }

    HWND hwnd_{nullptr};
    std::atomic<GuiSessionState> state_{GuiSessionState::IDLE};
    mutable std::mutex state_notify_mutex_; // Strictly leaf lock serializing (state_ update + PostMessage)
    std::atomic<bool> stop_worker_requested_{false};
    std::atomic<uint32_t> last_kernel_start_error_{0};
    std::atomic<uint32_t> last_user_start_error_{0};
    std::atomic<bool> session_degraded_kernel_{false};
    std::atomic<bool> session_degraded_user_{false};
    std::atomic<bool> last_start_failed_{false};
    std::atomic<bool> last_start_was_elevated_{false};
    std::string last_anticheat_driver_hint_;
    std::atomic<bool> prewarm_failed_{false};
    std::atomic<uint32_t> prewarm_user_error_{0};
    std::atomic<uint32_t> prewarm_kernel_error_{0};
    std::string prewarm_anticheat_driver_hint_;
    std::atomic<bool> prewarm_policy_enabled_{true};
    std::atomic<uint64_t> session_epoch_{0};
    std::atomic<bool> shutting_down_{false};
    std::atomic<uint64_t> gui_activated_seq_{0};
    std::atomic<bool> is_enumerating_{false};
    std::atomic<bool> cancel_enumeration_{false};

    std::thread session_thread_;
    std::thread prewarm_thread_;
    std::thread process_enum_thread_;
    std::mutex worker_mutex_;

    std::unique_ptr<GuiLogRedirector> log_redirector_;
    std::unique_ptr<EtwSessionManager> persistent_session_mgr_;
    ProcessWatcher watcher_;
    std::mutex watcher_lifecycle_mutex_;
    bool watcher_stopping_{false};
    WatcherCallbacks make_watcher_callbacks();
    // Declared before active_trigger_engine_ to guarantee session_benchmark_ outlives the engine (Resolves M-10-5)
    std::shared_ptr<SessionBenchmark> session_benchmark_;
    std::unique_ptr<TriggerEngine> active_trigger_engine_;
    std::mutex trigger_engine_mutex_;
    uint32_t desired_target_pid_{0};
    std::string desired_target_name_;
    bool has_desired_target_override_{false};
    std::atomic<bool> present_threshold_manual_{false};
    PacingProfile active_pacing_profile_{PacingProfile::AUTO_ADAPTIVE};
    FrameTriggerMode active_frame_trigger_mode_{FrameTriggerMode::HYBRID};
    double active_spike_multiplier_{2.0};
    double active_min_spike_delta_ms_{4.0};
};

} // namespace stuttometer::gui
