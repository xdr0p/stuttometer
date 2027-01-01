#include "stuttometer/internal/process_watcher.hpp"
#include <windows.h>
#include <tlhelp32.h>
#include <cwctype>
#include <chrono>
#include <climits>

namespace stuttometer {

bool ProcessWatcher::prepare_target(std::string_view target_process) {
    if (target_process.empty() || target_process.size() > 32768) {
        target_wide_.clear();
        target_wide_exe_.clear();
        target_wide_lower_.clear();
        target_has_exe_ = false;
        return false;
    }

    size_t slash = target_process.find_last_of("/\\:");
    std::string_view clean_name = (slash != std::string_view::npos) ? target_process.substr(slash + 1) : target_process;
    if (clean_name.empty()) {
        clean_name = target_process;
    }

    if (clean_name.empty() || clean_name.size() + 4 > 270) {
        target_wide_.clear();
        target_wide_exe_.clear();
        target_wide_lower_.clear();
        target_has_exe_ = false;
        return false;
    }

    if (clean_name.size() > static_cast<size_t>(INT_MAX)) {
        target_wide_.clear();
        target_wide_exe_.clear();
        target_wide_lower_.clear();
        target_has_exe_ = false;
        return false;
    }

    int needed = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, clean_name.data(), static_cast<int>(clean_name.size()), nullptr, 0);
    if (needed <= 0) {
        target_wide_.clear();
        target_wide_exe_.clear();
        target_wide_lower_.clear();
        target_has_exe_ = false;
        return false;
    }

    target_wide_.resize(needed);
    int written = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, clean_name.data(), static_cast<int>(clean_name.size()), target_wide_.data(), needed);
    if (written <= 0) {
        target_wide_.clear();
        target_wide_exe_.clear();
        target_wide_lower_.clear();
        target_has_exe_ = false;
        return false;
    }
    target_wide_.resize(written);

    if (target_wide_.length() >= 4 && _wcsicmp(target_wide_.c_str() + target_wide_.length() - 4, L".exe") == 0) {
        target_has_exe_ = true;
        target_wide_exe_ = target_wide_;
    } else {
        target_has_exe_ = false;
        target_wide_exe_ = target_wide_ + L".exe";
    }

    target_wide_lower_ = target_wide_;
    for (auto& ch : target_wide_lower_) {
        ch = static_cast<wchar_t>(std::towlower(static_cast<wint_t>(ch)));
    }

    return true;
}

void ProcessWatcher::start(std::string target_process, WatcherCallbacks callbacks, bool exact_match_only, uint32_t initial_attached_pid) {
    std::lock_guard<std::mutex> lock(watcher_mutex_);
    stop_locked();
    if (!prepare_target(target_process)) {
        return;
    }

    target_process_ = std::move(target_process);
    exact_match_only_ = exact_match_only;
    attached_pid_.store(initial_attached_pid, std::memory_order_release);
    if (callbacks.get_target_snapshot) {
        uint32_t ignored_pid = 0;
        uint64_t init_epoch = 0;
        callbacks.get_target_snapshot(ignored_pid, init_epoch, callbacks.user_data);
        attached_epoch_ = init_epoch;
    } else {
        attached_epoch_ = callbacks.get_transition_epoch ? callbacks.get_transition_epoch(callbacks.user_data) : 0;
    }
    stop_flag_.store(false, std::memory_order_release);
    is_running_.store(true, std::memory_order_release);
    worker_thread_ = std::thread(&ProcessWatcher::worker_loop, this, callbacks);
}

bool ProcessWatcher::set_target_for_test(std::string_view target_process) {
    std::lock_guard<std::mutex> lock(watcher_mutex_);
    if (is_running_.load(std::memory_order_acquire)) {
        return false;
    }
    return prepare_target(target_process);
}

void ProcessWatcher::stop() {
    std::lock_guard<std::mutex> lock(watcher_mutex_);
    stop_locked();
}

void ProcessWatcher::stop_locked() {
    stop_flag_.store(true, std::memory_order_release);
    if (worker_thread_.joinable()) {
        worker_thread_.join();
    }
    attached_pid_.store(0, std::memory_order_release);
    attached_epoch_ = 0;
    is_running_.store(false, std::memory_order_release);
}

std::optional<uint32_t> ProcessWatcher::try_find_target_pid_snapshot(uint32_t preferred_pid) const noexcept {
    if (target_wide_.empty()) {
        return 0;
    }

    HANDLE raw_snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (raw_snapshot == INVALID_HANDLE_VALUE) {
        return std::nullopt;
    }

    struct SnapshotGuard {
        HANDLE h;
        ~SnapshotGuard() {
            if (h && h != INVALID_HANDLE_VALUE) {
                CloseHandle(h);
            }
        }
    } guard{raw_snapshot};

    PROCESSENTRY32W pe{};
    pe.dwSize = sizeof(PROCESSENTRY32W);

    if (!Process32FirstW(raw_snapshot, &pe)) {
        if (GetLastError() == ERROR_NO_MORE_FILES) return 0;
        return std::nullopt;
    }

    uint32_t first_exact_pid = 0;

    // Pass 2: Prefix match (only when !target_has_exe_)
    uint32_t best_prefix_pid = 0;
    size_t best_prefix_len = static_cast<size_t>(-1);

    // Pass 3: Substring match (towlower scan)
    uint32_t best_substr_pid = 0;
    size_t best_substr_len = static_cast<size_t>(-1);

    bool broke_early = false;
    do {
        if (pe.th32ProcessID == 0 || pe.th32ProcessID == 4 || pe.cntThreads == 0) {
            continue;
        }

        const size_t exe_len = wcsnlen(pe.szExeFile, MAX_PATH);

        // Pass 1: Exact Match
        if (_wcsicmp(pe.szExeFile, target_wide_.c_str()) == 0 ||
            (!target_has_exe_ && _wcsicmp(pe.szExeFile, target_wide_exe_.c_str()) == 0)) {
            if (preferred_pid != 0 && pe.th32ProcessID == preferred_pid) {
                return preferred_pid;
            }
            if (first_exact_pid == 0) {
                first_exact_pid = pe.th32ProcessID;
            }
            if (preferred_pid == 0) {
                broke_early = true;
                break;
            }
            continue;
        }

        if (exact_match_only_) {
            continue; // Skip prefix (Pass 2) and expensive towlower scan (Pass 3)
        }

        // Pass 2: Prefix match (only when !target_has_exe_)
        if (!target_has_exe_) {
            if (_wcsnicmp(pe.szExeFile, target_wide_.c_str(), target_wide_.length()) == 0) {
                const bool is_better = (exe_len < best_prefix_len) ||
                    (exe_len == best_prefix_len &&
                     ((preferred_pid != 0 && pe.th32ProcessID == preferred_pid) ||
                      ((preferred_pid == 0 || best_prefix_pid != preferred_pid) && pe.th32ProcessID < best_prefix_pid)));
                if (is_better) {
                    best_prefix_len = exe_len;
                    best_prefix_pid = pe.th32ProcessID;
                }
            }
        }

        // Pass 3: Substring match (zero allocation)
        const size_t target_len = target_wide_lower_.length();
        if (target_len <= exe_len) {
            for (size_t i = 0; i <= exe_len - target_len; ++i) {
                bool match = true;
                for (size_t j = 0; j < target_len; ++j) {
                    if (std::towlower(static_cast<wint_t>(pe.szExeFile[i + j])) != 
                        static_cast<wint_t>(target_wide_lower_[j])) {
                        match = false;
                        break;
                    }
                }
                if (match) {
                    const bool is_better = (exe_len < best_substr_len) ||
                        (exe_len == best_substr_len &&
                         ((preferred_pid != 0 && pe.th32ProcessID == preferred_pid) ||
                          ((preferred_pid == 0 || best_substr_pid != preferred_pid) && pe.th32ProcessID < best_substr_pid)));
                    if (is_better) {
                        best_substr_len = exe_len;
                        best_substr_pid = pe.th32ProcessID;
                    }
                    break;
                }
            }
        }
    } while (Process32NextW(raw_snapshot, &pe));

    if (!broke_early && GetLastError() != ERROR_NO_MORE_FILES) {
        return std::nullopt;
    }

    if (first_exact_pid != 0) return first_exact_pid;
    if (exact_match_only_) return 0;
    if (best_prefix_pid != 0) return best_prefix_pid;
    if (best_substr_pid != 0) return best_substr_pid;
    return 0;
}

uint32_t ProcessWatcher::find_target_pid_snapshot() const noexcept {
    return try_find_target_pid_snapshot().value_or(0);
}

void ProcessWatcher::worker_loop(WatcherCallbacks callbacks) {
    const std::string_view name_view{target_process_};

    // Invariant: All engine/local PID divergences—including ETW-won attach/detach races
    // (100ms user-session flush beating the watcher poll)—are routed through the same
    // idempotent try_attach / try_detach callbacks. This guarantees GUI side effects
    // (WM_STUTTO_TARGET_ATTACHED/DETACHED, benchmark retarget/freeze, auto-stop)
    // execute exactly once regardless of which subsystem observed the transition first.
    // Edge case note: If a target launches and terminates within a single 250ms watcher interval,
    // ETW handles both transitions in the engine, but the GUI never sees the transient process.
    while (!stop_flag_.load(std::memory_order_relaxed)) {
        // Reconcile local attached_pid_ against TriggerEngine's live active PID on every poll,
        // routing ETW-won transitions through the idempotent transition callbacks.
        uint32_t just_detached_pid = 0;
        if (callbacks.get_target_snapshot || callbacks.get_active_pid) {
            uint32_t engine_pid = 0;
            uint64_t engine_epoch = 0;
            bool has_epoch = false;
            if (callbacks.get_target_snapshot) {
                callbacks.get_target_snapshot(engine_pid, engine_epoch, callbacks.user_data);
                has_epoch = true;
            } else {
                engine_pid = callbacks.get_active_pid(callbacks.user_data);
                if (callbacks.get_transition_epoch) {
                    engine_epoch = callbacks.get_transition_epoch(callbacks.user_data);
                    has_epoch = true;
                }
            }
            const uint32_t current_attached = attached_pid_.load(std::memory_order_relaxed);
            const bool epoch_changed = has_epoch && (engine_epoch != attached_epoch_);

            if (engine_pid != current_attached || (current_attached != 0 && epoch_changed)) {
                if (current_attached != 0 && engine_pid == current_attached && epoch_changed && callbacks.confirm_attach) {
                    if (callbacks.confirm_attach(engine_pid, callbacks.user_data)) {
                        // Confirmed new live instance of same PID P: do not set just_detached_pid
                        // and do not run the trailing detach/attach path.
                        attached_pid_.store(engine_pid, std::memory_order_release);
                        attached_epoch_ = engine_epoch;
                        if (callbacks.on_detach_success) {
                            callbacks.on_detach_success(current_attached, name_view, callbacks.user_data);
                        }
                        if (callbacks.on_attach_success) {
                            callbacks.on_attach_success(engine_pid, name_view, callbacks.user_data);
                        }
                    } else if (callbacks.try_detach &&
                               callbacks.try_detach(current_attached, callbacks.user_data)) {
                        // P exited right after snapshot (or legacy torn read): route through try_detach
                        // so GUI/benchmark detach notifications always fire.
                        attached_pid_.store(0, std::memory_order_release);
                        just_detached_pid = current_attached;
                        uint32_t refreshed_pid = 0;
                        uint64_t refreshed_epoch = engine_epoch;
                        if (callbacks.get_target_snapshot) {
                            callbacks.get_target_snapshot(refreshed_pid, refreshed_epoch, callbacks.user_data);
                        } else if (callbacks.get_transition_epoch) {
                            refreshed_epoch = callbacks.get_transition_epoch(callbacks.user_data);
                        }
                        attached_epoch_ = refreshed_epoch;
                        if (callbacks.on_detach_success) {
                            callbacks.on_detach_success(current_attached, name_view, callbacks.user_data);
                        }
                    }
                } else {
                    bool detached_ok = (current_attached == 0);
                    if (current_attached != 0) {
                        if (engine_pid == current_attached && epoch_changed) {
                            // Legacy mock without confirm_attach
                            detached_ok = true;
                        } else {
                            detached_ok = callbacks.try_detach &&
                                          callbacks.try_detach(current_attached, callbacks.user_data);
                            if (!detached_ok && epoch_changed && (engine_pid == 0 || engine_pid != current_attached)) {
                                // Engine already transitioned away from current_attached and detach ring overflowed;
                                // recover via monotonic transition epoch without livelocking.
                                detached_ok = true;
                            }
                        }
                        if (detached_ok) {
                            attached_pid_.store(0, std::memory_order_release);
                            just_detached_pid = current_attached;
                            if (callbacks.on_detach_success) {
                                callbacks.on_detach_success(current_attached, name_view, callbacks.user_data);
                            }
                        }
                    }
                    if (detached_ok && engine_pid != 0) {
                        const bool attached_ok = callbacks.confirm_attach
                            ? callbacks.confirm_attach(engine_pid, callbacks.user_data)
                            : (callbacks.try_attach && callbacks.try_attach(engine_pid, callbacks.user_data));
                        if (attached_ok) {
                            attached_pid_.store(engine_pid, std::memory_order_release);
                            if (has_epoch) {
                                attached_epoch_ = engine_epoch;
                            }
                            if (callbacks.on_attach_success) {
                                callbacks.on_attach_success(engine_pid, name_view, callbacks.user_data);
                            }
                        }
                    } else if (detached_ok && has_epoch) {
                        attached_epoch_ = engine_epoch;
                    }
                }
            } else if (has_epoch && engine_epoch != attached_epoch_) {
                attached_epoch_ = engine_epoch;
            }
        }

        const uint32_t current_attached = attached_pid_.load(std::memory_order_relaxed);
        const std::optional<uint32_t> opt_pid = try_find_target_pid_snapshot(current_attached);

        if (opt_pid.has_value()) {
            const uint32_t found_pid = opt_pid.value();

            if (found_pid != 0) {
                // Case 2c: Process restarted with a different PID; detach old PID first
                if (current_attached != 0 && current_attached != found_pid) {
                    if (callbacks.try_detach && callbacks.try_detach(current_attached, callbacks.user_data)) {
                        attached_pid_.store(0, std::memory_order_release);
                        if (callbacks.on_detach_success) {
                            callbacks.on_detach_success(current_attached, name_view, callbacks.user_data);
                        }
                    }
                    // If try_detach failed (e.g., ETW switched PID concurrently), leave attached_pid_
                    // unchanged so the next poll's reconciliation resolves it with full GUI callbacks.
                }

                // Case 2a: Initial attach or re-attach after restart
                if (attached_pid_.load(std::memory_order_relaxed) == 0 && found_pid != just_detached_pid) {
                    if (callbacks.try_attach && callbacks.try_attach(found_pid, callbacks.user_data)) {
                        attached_pid_.store(found_pid, std::memory_order_release);
                        if (callbacks.get_transition_epoch) {
                            attached_epoch_ = callbacks.get_transition_epoch(callbacks.user_data);
                        }
                        if (callbacks.on_attach_success) {
                            callbacks.on_attach_success(found_pid, name_view, callbacks.user_data);
                        }
                    }
                }
                // Case 2b: Steady state (current_attached == found_pid) -> no-op
            } else {
                // Case 3a: Target just exited (found_pid == 0 but was attached)
                if (current_attached != 0) {
                    if (callbacks.try_detach && callbacks.try_detach(current_attached, callbacks.user_data)) {
                        attached_pid_.store(0, std::memory_order_release);
                        if (callbacks.get_transition_epoch) {
                            attached_epoch_ = callbacks.get_transition_epoch(callbacks.user_data);
                        }
                        if (callbacks.on_detach_success) {
                            callbacks.on_detach_success(current_attached, name_view, callbacks.user_data);
                        }
                    }
                    // If try_detach failed, leave attached_pid_ unchanged so the next poll's
                    // reconciliation resolves it through the standard transition callbacks.
                }
                // Case 3b: Steady state waiting (found_pid == 0 and attached_pid_ == 0) -> no-op
            }
        }

        poll_count_for_test_.fetch_add(1, std::memory_order_release);

        // Poll 250ms (5 * 50ms) while waiting for target to launch; poll ~2s once attached
        const bool is_waiting = callbacks.is_waiting ? callbacks.is_waiting(callbacks.user_data) : false;
        const int sleep_steps = is_waiting ? 5 : 40;
        for (int i = 0; i < sleep_steps && !stop_flag_.load(std::memory_order_relaxed); ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }
    }
}

} // namespace stuttometer
