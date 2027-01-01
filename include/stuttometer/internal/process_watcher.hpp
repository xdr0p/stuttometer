#pragma once

#include <string>
#include <string_view>
#include <thread>
#include <atomic>
#include <mutex>
#include <cstdint>
#include <optional>

namespace stuttometer {

struct WatcherCallbacks {
    // Query & state transition interface (allows ProcessWatcher to interact with TriggerEngine or GUI state)
    // - try_attach: Idempotent attach request. Returns true if target is attached to `pid` (either transitioning
    //   from waiting state or confirming engine is already attached to `pid`).
    // - try_detach: Idempotent detach request. Returns true if target is detached (either transitioning
    //   from attached to waiting or confirming engine is already waiting for `pid`).
    // - is_waiting: Returns true if target engine is waiting for process launch.
    // - get_active_pid: Retained for signature compatibility; ProcessWatcher uses local attached_pid_ tracking.
    // - confirm_attach: Optional confirm-only reconciliation check (returns true iff engine is already attached to `pid`).
    // - get_transition_epoch: Optional monotonic transition epoch counter for detecting same-PID Stop(P)->Start(P)
    //   and recovering from detach-ring overflow.
    bool     (*try_attach)(uint32_t pid, void* user_data) = nullptr;
    bool     (*try_detach)(uint32_t pid, void* user_data) = nullptr;
    bool     (*is_waiting)(void* user_data) = nullptr;
    uint32_t (*get_active_pid)(void* user_data) = nullptr;
    bool     (*confirm_attach)(uint32_t pid, void* user_data) = nullptr;
    uint64_t (*get_transition_epoch)(void* user_data) = nullptr;
    void     (*get_target_snapshot)(uint32_t& out_pid, uint64_t& out_epoch, void* user_data) = nullptr;

    // Notification callbacks (for logging)
    // Note: 'name' is a view into target_process_ which persists for the watcher's lifetime.
    void     (*on_attach_success)(uint32_t pid, std::string_view name, void* user_data) = nullptr;
    void     (*on_detach_success)(uint32_t pid, std::string_view name, void* user_data) = nullptr;

    void*    user_data = nullptr;
};

class ProcessWatcher {
public:
    ProcessWatcher() = default;
    ~ProcessWatcher() { stop(); }

    ProcessWatcher(const ProcessWatcher&) = delete;
    ProcessWatcher& operator=(const ProcessWatcher&) = delete;
    ProcessWatcher(ProcessWatcher&&) = delete;
    ProcessWatcher& operator=(ProcessWatcher&&) = delete;

    void start(std::string target_process, WatcherCallbacks callbacks, bool exact_match_only = false, uint32_t initial_attached_pid = 0);
    void stop();
    bool is_running() const noexcept { return is_running_.load(std::memory_order_acquire); }

    // Public for synchronous zero-allocation test validation
    // noexcept: all Win32 calls + stack math, no dynamic allocation-capable operations
    uint32_t find_target_pid_snapshot() const noexcept;
    uint64_t get_poll_count_for_test() const noexcept { return poll_count_for_test_.load(std::memory_order_acquire); }
    bool is_exact_match_mode_for_test() const noexcept { return exact_match_only_; }
    uint32_t attached_pid_for_test() const noexcept { return attached_pid_.load(std::memory_order_relaxed); }
    bool set_target_for_test(std::string_view target_process);

private:
    std::optional<uint32_t> try_find_target_pid_snapshot(uint32_t preferred_pid = 0) const noexcept;
    void worker_loop(WatcherCallbacks callbacks);
    void stop_locked();
    bool prepare_target(std::string_view target_process);

    std::mutex watcher_mutex_;
    std::string target_process_;
    std::wstring target_wide_;
    std::wstring target_wide_exe_;
    std::wstring target_wide_lower_;
    bool target_has_exe_{false};
    bool exact_match_only_{false};
    std::atomic<uint32_t> attached_pid_{0};
    uint64_t attached_epoch_{0};
    std::atomic<uint64_t> poll_count_for_test_{0};
    std::thread worker_thread_;
    std::atomic<bool> stop_flag_{false};
    std::atomic<bool> is_running_{false};
};

} // namespace stuttometer
