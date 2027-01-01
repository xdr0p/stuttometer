#include "stuttometer/flight_recorder.hpp"
#include "stuttometer/trigger_engine.hpp"
#include "stuttometer/correlator.hpp"
#include "stuttometer/json_reporter.hpp"
#include "stuttometer/etw_session.hpp"
#include "stuttometer/internal/session_helpers.hpp"
#include "stuttometer/internal/async_report_writer.hpp"
#include "stuttometer/privilege_utils.hpp"
#include "stuttometer/ndjson_writer.hpp"
#include "stuttometer/csv_exporter.hpp"
#include "stuttometer/session_bundle.hpp"

#include "stuttometer/cli_parser.hpp"
#include "stuttometer/version.hpp"
#include "stuttometer/constants.hpp"
#include "stuttometer/internal/gui_constants.hpp"
#include "stuttometer/internal/process_watcher.hpp"
#include <iostream>
#include <iomanip>
#include <atomic>
#include <thread>
#include <chrono>
#include <filesystem>
#include <mutex>
#include <syncstream>
#include <type_traits>
#if defined(_WIN32)
#include <fcntl.h>
#include <io.h>
#endif

static std::atomic<bool> g_stop_requested{false};
#if defined(_WIN32)
static std::atomic<uint32_t> g_shutdown_done{0};
static_assert(std::is_trivially_destructible_v<std::atomic<uint32_t>>,
              "Shutdown flag must be trivially destructible to avoid CRT teardown races");
#endif

static BOOL WINAPI console_ctrl_handler(DWORD ctrl_type) {
    if (ctrl_type == CTRL_C_EVENT || ctrl_type == CTRL_BREAK_EVENT) {
        g_stop_requested.store(true, std::memory_order_release);
        return TRUE;
    } else if (ctrl_type == CTRL_CLOSE_EVENT || ctrl_type == CTRL_LOGOFF_EVENT || ctrl_type == CTRL_SHUTDOWN_EVENT) {
        g_stop_requested.store(true, std::memory_order_release);
        // Block until main() stops trace sessions or until 4s timeout expires to prevent orphaned kernel logger.
        // Uses WaitOnAddress on a trivially-destructible atomic to avoid handle-close and CRT teardown races.
#if defined(_WIN32)
        uint32_t undesired = 0;
        const ULONGLONG deadline = GetTickCount64() + 4000ULL;
        while (g_shutdown_done.load(std::memory_order_acquire) == 0) {
            const ULONGLONG now = GetTickCount64();
            if (now >= deadline) {
                break;
            }
            const DWORD remaining = static_cast<DWORD>(deadline - now);
            WaitOnAddress(&g_shutdown_done, &undesired, sizeof(undesired), remaining);
        }
#endif
        return TRUE;
    }
    return FALSE;
}

namespace {
class NullStreambuf : public std::streambuf {
    int overflow(int c) override { return c; }
};
NullStreambuf s_null_buf;
std::ostream  s_null_stream(&s_null_buf);
std::ostream* g_info_stream = &std::cout;
std::mutex    g_info_stream_mutex;

template <typename Fn>
void with_info_stream(Fn&& fn) {
    std::lock_guard<std::mutex> lock(g_info_stream_mutex);
    fn(*g_info_stream);
}
}

struct ConsoleCtrlHandlerGuard {
    bool installed{false};
    ConsoleCtrlHandlerGuard() {
        g_stop_requested.store(false, std::memory_order_release);
#if defined(_WIN32)
        g_shutdown_done.store(0, std::memory_order_release);
#endif
        installed = (SetConsoleCtrlHandler(console_ctrl_handler, TRUE) != FALSE);
    }
    ~ConsoleCtrlHandlerGuard() {
#if defined(_WIN32)
        g_shutdown_done.store(1, std::memory_order_release);
        WakeByAddressAll(&g_shutdown_done);
#endif
        if (installed) {
            SetConsoleCtrlHandler(console_ctrl_handler, FALSE);
        }
    }
    ConsoleCtrlHandlerGuard(const ConsoleCtrlHandlerGuard&) = delete;
    ConsoleCtrlHandlerGuard& operator=(const ConsoleCtrlHandlerGuard&) = delete;
};

static int run_stuttometer_cli(int argc, const char* const* argv) {
#if defined(_WIN32)
    if (argc <= 1) {
        DWORD console_pids[2]{};
        if (GetConsoleProcessList(console_pids, 2) == 1) {
            std::cout << "\n==========================================================\n"
                      << "  Stuttometer CLI (stuttometer.exe)\n"
                      << "==========================================================\n\n"
                      << "You launched the command-line tool. For the desktop app,\n"
                      << "double-click stuttometer_gui.exe instead.\n\n"
                      << "To use the CLI:\n"
                      << "  1. Right-click Start -> Terminal (Admin) or PowerShell (Admin)\n"
                      << "  2. cd to this folder\n"
                      << "  3. Run: .\\stuttometer.exe --help\n"
                      << "     Example: .\\stuttometer.exe --output stutto_report.json\n\n"
                      << "Press Enter to exit...";
            std::cin.get();
            return 0;
        }
    }
#endif

    stuttometer::CliConfig config;
    auto parse_res = stuttometer::parse_cli_args(argc, argv, config, std::cout, std::cerr);
    if (parse_res == stuttometer::CliParseResult::EXIT_HANDLED) {
        return 0;
    }
    if (parse_res == stuttometer::CliParseResult::ERROR_USAGE) {
        return 2;
    }

    if (config.run_self_check) {
        if (config.dump_events_path == "-") {
            std::cerr << "info: [STUTTOMETER] Self-check output redirected to stderr because --dump-events - is active\n";
            bool ok = stuttometer::run_environment_self_check(std::cerr);
            return ok ? 0 : 3;
        } else {
            bool ok = stuttometer::run_environment_self_check(std::cout);
            return ok ? 0 : 3;
        }
    }

    double window_pre_ms = config.window_pre_ms;
    double window_post_ms = config.window_post_ms;
    double present_threshold_ms = config.present_threshold_ms;
    bool enable_audio = config.enable_audio;
    double cooldown_ms = config.cooldown_ms;
    uint32_t buffer_slots = config.buffer_slots;
    uint32_t target_pid = config.target_pid;
    std::string target_process_name = config.target_process_name;
    std::string output_file = config.output_file;
    std::string output_dir = config.output_dir;
    uint32_t max_reports = config.max_reports;
    std::string provider_tier = config.provider_tier;
    bool redact = config.redact;
    bool verbose = config.verbose;
    bool quiet = config.quiet;
    std::ostream& info = quiet ? s_null_stream : std::cout;
    g_info_stream = &info;
    std::string trigger_mode_str = config.trigger_mode_str;
    stuttometer::PacingProfile pacing_profile = config.pacing_profile;
    double spike_multiplier = config.spike_multiplier;
    double min_spike_delta_ms = config.min_spike_delta_ms;
    bool enable_judder = config.enable_judder;
    double judder_swing_ratio = config.judder_swing_ratio;
    uint8_t judder_min_alternations = config.judder_min_alternations;
    std::string dump_events_path = config.dump_events_path;
    size_t dump_max_mb = config.dump_max_mb;
    size_t dump_max_files = config.dump_max_files;
    std::string export_csv_path = config.export_csv_path;
    const bool target_pid_manual = config.target_pid_manual;

    const bool is_admin = stuttometer::is_running_as_admin();
    if (!is_admin) {
        std::cerr << "\nerror: [STUTTOMETER] Running in Standard (Non-Elevated) Mode.\n";
        std::cerr << "Kernel ETW providers (DPC, ISR, Disk I/O, Context Switches) require Administrator privileges.\n\n";
        std::cerr << "To verify your system ETW providers and environment before elevating, run:\n";
        std::cerr << "  .\\stuttometer.exe --self-check\n\n";
        std::cerr << "To run live capture, please launch PowerShell as Administrator and run:\n";
        std::cerr << "  .\\stuttometer.exe [OPTIONS]\n\n";
        return 1;
    }

    if (!output_dir.empty()) {
        std::error_code ec;
        std::filesystem::create_directories(std::filesystem::path(stuttometer::utf8_to_utf16(output_dir)), ec);
        if (ec) {
            std::cerr << "error: [STUTTOMETER] Failed to create output directory '" << output_dir << "': " << ec.message() << "\n";
            return 1;
        }
    }
    if (!output_file.empty()) {
        std::filesystem::path p(stuttometer::utf8_to_utf16(output_file));
        if (p.has_parent_path()) {
            std::error_code ec;
            std::filesystem::create_directories(p.parent_path(), ec);
            if (ec) {
                std::cerr << "error: [STUTTOMETER] Failed to create parent directory for output file '" << output_file << "': " << ec.message() << "\n";
                return 1;
            }
        }
    }
    if (!export_csv_path.empty()) {
        std::filesystem::path p(stuttometer::utf8_to_utf16(export_csv_path));
        if (p.has_parent_path()) {
            std::error_code ec;
            std::filesystem::create_directories(p.parent_path(), ec);
            if (ec) {
                std::cerr << "error: [STUTTOMETER] Failed to create parent directory for CSV export '" << export_csv_path << "': " << ec.message() << "\n";
                return 1;
            }
        }
    }

    // Untie stderr from stdout so synchronized background stderr writes never deadlock or interleave.
    std::cerr.tie(nullptr);

    // Declared FIRST so session_mgr, trigger_engine, flight_recorder, and ndjson_writer
    // always stop and unwind completely before g_shutdown_done unblocks Windows termination
    // and unregisters console_ctrl_handler.
    ConsoleCtrlHandlerGuard ctrl_guard;

    struct CoutRedirectGuard {
        std::streambuf* old_rdbuf{nullptr};
        ~CoutRedirectGuard() {
            if (old_rdbuf) {
                std::cout.rdbuf(old_rdbuf);
            }
        }
    } cout_guard;

    if (dump_events_path == "-") {
#if defined(_WIN32)
        _setmode(_fileno(stdout), _O_BINARY);
#endif
        cout_guard.old_rdbuf = std::cout.rdbuf(std::cerr.rdbuf());
    }

    std::unique_ptr<stuttometer::NdjsonWriter> ndjson_writer;
    if (!dump_events_path.empty()) {
        const size_t ndjson_ring_cap = (provider_tier == "full")
            ? stuttometer::NdjsonWriter::FULL_TIER_RING_CAPACITY
            : stuttometer::NdjsonWriter::DEFAULT_RING_CAPACITY;
        if (dump_events_path == "-") {
            ndjson_writer = stuttometer::NdjsonWriter::create_for_stream(stdout, ndjson_ring_cap);
            if (!ndjson_writer) {
                std::cerr << "error: [STUTTOMETER] Failed to initialize NDJSON stdout stream writer.\n";
                return 1;
            }
        } else {
            ndjson_writer = stuttometer::NdjsonWriter::create_for_file(
                std::filesystem::path(stuttometer::utf8_to_utf16(dump_events_path)),
                dump_max_mb * 1024 * 1024,
                dump_max_files,
                ndjson_ring_cap
            );
            if (!ndjson_writer) {
                std::cerr << "error: [STUTTOMETER] Failed to create NDJSON output file: " << dump_events_path << "\n";
                return 1;
            }
        }
    }

    if (!target_pid_manual && !target_process_name.empty()) {
        target_pid = stuttometer::resolve_process_name_to_pid(target_process_name);
        if (target_pid != 0) {
            if (redact) {
                info << "info: [STUTTOMETER] Target process 'Process_REDACTED' matched.\n";
            } else {
                info << "info: [STUTTOMETER] Target process '" << target_process_name << "' matched PID " << target_pid << "\n";
            }
        } else {
            info << "info: [STUTTOMETER] Target process '"
                 << (redact ? std::string_view("Process_REDACTED") : std::string_view(target_process_name))
                 << "' not currently running. Waiting for process to launch...\n";
        }
    }

    if (!stuttometer::enable_system_profile_privilege()) {
        std::cerr << "warn: [STUTTOMETER] Failed to enable SeSystemProfilePrivilege. Kernel trace session may fail or be degraded.\n";
    }

    info << "info: [STUTTOMETER] Initializing Stuttometer v" << stuttometer::TOOL_VERSION << " (Elevated Mode)...\n";
    const uint64_t qpc_freq = stuttometer::get_qpc_frequency();

    stuttometer::EtwSessionConfig etw_config = stuttometer::session_helpers::make_etw_config(provider_tier, enable_audio);

    const uint32_t requested_slots = buffer_slots;
    buffer_slots = stuttometer::compute_recommended_buffer_slots(etw_config, requested_slots);
    if (buffer_slots > requested_slots) {
        info << "info: [STUTTOMETER] Buffer capacity automatically bumped to " << buffer_slots << " slots for active providers\n";
    }

    stuttometer::FlightRecorder flight_recorder(buffer_slots);
    if (flight_recorder.capacity() != buffer_slots) {
        info << "info: [STUTTOMETER] Buffer capacity rounded up to " << flight_recorder.capacity() << " slots\n";
    }

    stuttometer::FrameTriggerMode frame_trig_mode = stuttometer::FrameTriggerMode::HYBRID;
    if (trigger_mode_str == "dynamic") frame_trig_mode = stuttometer::FrameTriggerMode::DYNAMIC_ONLY;
    else if (trigger_mode_str == "static") frame_trig_mode = stuttometer::FrameTriggerMode::STATIC_ONLY;

    stuttometer::TriggerConfig trig_config;
    trig_config.window_pre_ms = window_pre_ms;
    trig_config.window_post_ms = window_post_ms;
    trig_config.present_threshold_ms = present_threshold_ms;
    trig_config.audio_trigger_enabled = enable_audio;
    trig_config.cooldown_ms = cooldown_ms;
    trig_config.target_pid = target_pid;
    trig_config.target_process_name = target_process_name;
    trig_config.frame_trigger_mode = frame_trig_mode;
    trig_config.pacing_profile = pacing_profile;
    trig_config.spike_multiplier = spike_multiplier;
    trig_config.min_spike_delta_ms = min_spike_delta_ms;
    trig_config.enable_judder_detection = enable_judder;
    trig_config.judder_swing_ratio = judder_swing_ratio;
    trig_config.judder_min_alternations = judder_min_alternations;
    trig_config.min_report_severity = config.min_report_severity;
    trig_config.dwm_min_missed_vblanks = config.dwm_min_missed_vblanks;
    trig_config.kernel_frame_stall_min_missed_vblanks = config.kernel_frame_stall_min_missed_vblanks;

    stuttometer::DisplayRefreshInfo disp_info = stuttometer::query_display_refresh_info(target_pid);
    trig_config.vblank_interval_ms = disp_info.vblank_interval_ms;
    if (!config.present_threshold_manual) {
        present_threshold_ms = disp_info.vblank_interval_ms;
        trig_config.present_threshold_ms = present_threshold_ms;
    }
    if (disp_info.query_succeeded) {
        info << "info: [STUTTOMETER] Auto-detected display refresh: " 
             << disp_info.refresh_rate_hz << " Hz (vblank: " 
             << std::fixed << std::setprecision(2) << disp_info.vblank_interval_ms << " ms)\n";
    } else {
        info << "info: [STUTTOMETER] Notice: Display refresh detection unavailable; defaulting to 60.0 Hz ("
             << stuttometer::DEFAULT_60HZ_VBLANK_MS << " ms).\n";
    }
    if (config.present_threshold_manual && (present_threshold_ms > stuttometer::VBLANK_WARNING_FACTOR * disp_info.vblank_interval_ms)) {
        info << "info: [STUTTOMETER] Notice: Configured stutter threshold (" 
             << std::fixed << std::setprecision(1) << present_threshold_ms << " ms) is >"
             << std::setprecision(1) << stuttometer::VBLANK_WARNING_FACTOR << "x "
             << "the detected display refresh interval ("
             << disp_info.vblank_interval_ms << " ms, "
             << std::setprecision(0) << disp_info.refresh_rate_hz << " Hz). "
             << "Stutters under " << std::setprecision(1) << present_threshold_ms << " ms will not be reported.\n";
    }

    // Open session bundle after query_display_refresh_info() and before session_mgr.start() (M-20).
    stuttometer::SessionBundleWriter bundle_writer;
    if (!config.session_file.empty() || (!output_dir.empty() && config.auto_save_mode == "session_bundle")) {
        const stuttometer::CaptureMode initial_capture_mode =
            (target_pid != 0)
                ? stuttometer::CaptureMode::TARGETED
                : (!target_process_name.empty()
                       ? stuttometer::CaptureMode::WAITING_FOR_PROCESS
                       : stuttometer::CaptureMode::MONITOR_ALL);
        const nlohmann::json cfg_snap = {
            {"provider_tier", provider_tier},
            {"capture_mode", stuttometer::capture_mode_to_string(initial_capture_mode)},
            {"window_pre_ms", window_pre_ms},
            {"window_post_ms", window_post_ms},
            {"cooldown_ms", cooldown_ms},
            {"present_threshold_ms", present_threshold_ms},
            {"hardware_vblank_ms", trig_config.vblank_interval_ms},
            {"target_process", target_process_name},
            {"output_dir", output_dir},
            {"session_file", config.session_file}
        };
        const bool bundle_ok = !config.session_file.empty()
            ? bundle_writer.open(
                  std::filesystem::path(stuttometer::utf8_to_utf16(config.session_file)),
                  cfg_snap,
                  redact,
                  stuttometer::SessionBundleWriter::DEFAULT_MAX_RETAINED_FILES,
                  false,
                  config.redact_addresses)
            : bundle_writer.open_in_dir(
                  std::filesystem::path(stuttometer::utf8_to_utf16(output_dir)),
                  cfg_snap,
                  redact,
                  stuttometer::SessionBundleWriter::DEFAULT_MAX_RETAINED_FILES,
                  config.redact_addresses);
        if (!bundle_ok) {
            if (!config.session_file.empty()) {
                std::cerr << "error: [STUTTOMETER] Failed to open session file '" << config.session_file << "'\n";
            } else {
                std::cerr << "error: [STUTTOMETER] Failed to open session bundle in '" << output_dir << "'\n";
            }
            if (ndjson_writer) {
                ndjson_writer->stop();
            }
            return 1;
        }
    }

    stuttometer::TriggerEngine trigger_engine(trig_config, qpc_freq);
    stuttometer::EtwSessionManager session_mgr(flight_recorder, trigger_engine, etw_config);
    session_mgr.set_target_pid(trig_config.target_pid);
    session_mgr.prime_sync_time();
    if (ndjson_writer) {
        session_mgr.set_ndjson_writer(ndjson_writer.get());
    }

    const auto start_result = session_mgr.start();
    if (start_result == stuttometer::SessionStartResult::FAILED) {
        const uint32_t uerr = session_mgr.user_start_error();
        const uint32_t kerr = session_mgr.kernel_start_error();
        std::cerr << "error: [STUTTOMETER] Failed to start ETW sessions.";
        if (uerr != 0 || kerr != 0) {
            std::cerr << " (";
            if (uerr != 0) {
                std::cerr << "User: " << stuttometer::format_etw_start_error(uerr);
            }
            if (uerr != 0 && kerr != 0) {
                std::cerr << "; ";
            }
            if (kerr != 0) {
                std::cerr << "Kernel: " << stuttometer::format_etw_start_error(kerr);
            }
            std::cerr << ")";
        }
        std::cerr << " Run --self-check for diagnostics.\n";
        session_mgr.set_ndjson_writer(nullptr);
        if (ndjson_writer) {
            ndjson_writer->stop();
        }
        return 1;
    } else if (start_result == stuttometer::SessionStartResult::DEGRADED_USER_ONLY) {
        std::cerr << "warn: [STUTTOMETER] Running in DEGRADED USER-ONLY mode (Kernel ETW session unavailable";
        const uint32_t kerr = session_mgr.kernel_start_error();
        if (kerr != 0) {
            std::cerr << ": " << stuttometer::format_etw_start_error(kerr);
        }
        std::cerr << "). DPC/ISR, Disk I/O, Context Switch, and Page Fault tracking disabled. Run --self-check for diagnostics.\n";
    } else if (start_result == stuttometer::SessionStartResult::DEGRADED_KERNEL_ONLY) {
        std::cerr << "warn: [STUTTOMETER] Running in DEGRADED KERNEL-ONLY mode (User DXGI/Audio session unavailable";
        const uint32_t uerr = session_mgr.user_start_error();
        if (uerr != 0) {
            std::cerr << ": " << stuttometer::format_etw_start_error(uerr);
        }
        std::cerr << "). Run --self-check for diagnostics.\n";
    }

    int exit_code = 0;
    try {
        const auto ps = session_mgr.provider_status();
        auto warn_provider = [&info](bool active, bool requested, const char* name) {
            if (requested && !active) {
                info << "warn: [STUTTOMETER] Notice: " << name << " provider failed to enable.\n";
            }
        };
        warn_provider(ps.dxgi_enabled, etw_config.enable_dxgi, "DXGI");
        warn_provider(ps.audio_enabled, etw_config.enable_audio, "Audio");
        warn_provider(ps.dxgkrnl_enabled, etw_config.enable_dxgkrnl, "DxgKrnl");
        warn_provider(ps.dwm_core_enabled, etw_config.enable_dwm_core, "DWM-Core");
        warn_provider(ps.kernel_dpc_enabled, etw_config.enable_kernel_dpc, "Kernel DPC/ISR");
        warn_provider(ps.kernel_disk_enabled, etw_config.enable_kernel_disk, "Kernel Disk I/O");
        warn_provider(ps.kernel_cswitch_enabled, etw_config.enable_kernel_cswitch, "Kernel Context Switch");
        warn_provider(ps.kernel_pagefault_enabled, etw_config.enable_kernel_pagefault, "Kernel Page Fault");
        warn_provider(ps.processor_power_enabled, etw_config.enable_processor_power, "Processor Power");
        warn_provider(ps.antimalware_enabled, etw_config.enable_antimalware, "Antimalware Engine");
        warn_provider(ps.d3d12_enabled, etw_config.enable_d3d12, "Direct3D 12");
        warn_provider(ps.kernel_memory_enabled, etw_config.enable_kernel_memory, "Kernel Memory");
        warn_provider(ps.kernel_process_enabled, etw_config.enable_kernel_process_events, "Kernel Process");

        info << "info: [STUTTOMETER] Active. Monitoring frame delivery (Mode: " << stuttometer::frame_trigger_mode_to_string(frame_trig_mode)
             << ", Spike: " << spike_multiplier << "x, Static Threshold: " << present_threshold_ms << "ms)...\n";
        info << "Press Ctrl+C to stop.\n\n";

        stuttometer::DriverSymbolResolver driver_resolver;
        stuttometer::CorrelatorThresholds thresholds = stuttometer::session_helpers::make_correlator_thresholds(config);

        stuttometer::CorrelationEngine correlator(driver_resolver, thresholds, &session_mgr);
        stuttometer::JsonReporter reporter(config.redact_addresses);
        // Declared strictly before async_writer so it outlives async_writer.stop();
        // per_trigger_remapper and bundle_writer are mutated on async_writer's single worker thread.
        stuttometer::IdRemapper per_trigger_remapper;
        stuttometer::session_helpers::AsyncReportWriter async_writer;
        // Stack-local watcher declared after trigger_engine & session_mgr so it stops before them on unwind.
        stuttometer::ProcessWatcher watcher;

        const uint64_t session_start_qpc = stuttometer::get_current_qpc();
        uint32_t report_count = 0;
        uint32_t bundle_report_count = 0;
        uint32_t loop_counter = 0;
        std::atomic<bool> async_io_failed{false};

        // Dedicated background thread for CLI process name watcher (eliminates main loop jitter)
        if (!target_pid_manual && !target_process_name.empty()) {
            stuttometer::WatcherCallbacks callbacks;
            callbacks.user_data = &trigger_engine;
            callbacks.try_attach = [](uint32_t pid, void* ud) -> bool {
                return static_cast<stuttometer::TriggerEngine*>(ud)->try_attach_pid(pid);
            };
            callbacks.try_detach = [](uint32_t pid, void* ud) -> bool {
                return static_cast<stuttometer::TriggerEngine*>(ud)->try_detach_pid(pid);
            };
            callbacks.is_waiting = [](void* ud) -> bool {
                return static_cast<stuttometer::TriggerEngine*>(ud)->is_target_waiting();
            };
            callbacks.get_active_pid = [](void* ud) -> uint32_t {
                return static_cast<stuttometer::TriggerEngine*>(ud)->active_target_pid();
            };
            callbacks.confirm_attach = [](uint32_t pid, void* ud) -> bool {
                return static_cast<stuttometer::TriggerEngine*>(ud)->confirm_attached_pid(pid);
            };
            callbacks.get_transition_epoch = [](void* ud) -> uint64_t {
                return static_cast<stuttometer::TriggerEngine*>(ud)->target_transition_epoch();
            };
            callbacks.get_target_snapshot = [](uint32_t& out_pid, uint64_t& out_epoch, void* ud) {
                static_cast<stuttometer::TriggerEngine*>(ud)->get_target_snapshot(out_pid, out_epoch);
            };
            static std::atomic<bool> s_cli_present_manual{false};
            static std::atomic<bool> s_cli_redact{false};
            s_cli_present_manual.store(config.present_threshold_manual, std::memory_order_release);
            s_cli_redact.store(redact, std::memory_order_release);
            callbacks.on_attach_success = [](uint32_t pid, std::string_view name, void* ud) {
                const bool red = s_cli_redact.load(std::memory_order_acquire);
                with_info_stream([&](std::ostream& os) {
                    if (red) {
                        os << "info: [STUTTOMETER] Target process 'Process_REDACTED' active\n";
                    } else {
                        os << "info: [STUTTOMETER] Target process '" << name << "' active (PID " << pid << ")\n";
                    }
                });
                stuttometer::DisplayRefreshInfo disp = stuttometer::query_display_refresh_info(pid);
                if (disp.query_succeeded && disp.vblank_interval_ms > 0.0 && ud) {
                    auto* eng = static_cast<stuttometer::TriggerEngine*>(ud);
                    eng->update_display_timing(
                        disp.vblank_interval_ms,
                        !s_cli_present_manual.load(std::memory_order_acquire) ? disp.vblank_interval_ms : 0.0);
                }
            };
            callbacks.on_detach_success = [](uint32_t, std::string_view name, void*) {
                const bool red = s_cli_redact.load(std::memory_order_acquire);
                with_info_stream([&](std::ostream& os) {
                    os << "info: [STUTTOMETER] Target process '"
                       << (red ? std::string_view("Process_REDACTED") : name)
                       << "' closed. Waiting for restart...\n";
                });
            };
            watcher.start(target_process_name, callbacks);
        }

        std::vector<stuttometer::EtwEventRecord> snapshot_buffer;
        snapshot_buffer.reserve(4096);
        uint32_t last_report_events_lost = 0;
        uint32_t last_report_buffers_lost = 0;
        bool short_dpc_warned = false;
        bool user_failure_handled = false;
        bool kernel_failure_handled = false;
        auto last_refresh_query_tp = std::chrono::steady_clock::now();

        while (!g_stop_requested.load(std::memory_order_relaxed)) {
            const uint64_t current_qpc = stuttometer::get_current_qpc();
            stuttometer::TriggerInfo trigger_info;
            uint64_t from_qpc = 0;
            uint64_t to_qpc = 0;

            ++loop_counter;
            session_mgr.set_target_pid(trigger_engine.active_target_pid());

            if (!short_dpc_warned && session_mgr.short_dpc_drops() > 0) {
                short_dpc_warned = true;
                const uint32_t info_packed = session_mgr.short_dpc_first_info();
                const unsigned opcode = (info_packed >> 16) & 0xFFFFU;
                const unsigned len = info_packed & 0xFFFFU;
                std::cerr << "[ETW] Warning: DPC/ISR event opcode=" << opcode
                          << " UserDataLength=" << len
                          << " (< 16 bytes; 32-bit InitialTime schema unsupported, dropping).\n";
            }

            if (session_mgr.consumer_failed()) {
                if (session_mgr.kernel_consumer_failed() && !kernel_failure_handled) {
                    kernel_failure_handled = true;
                    session_mgr.stop_kernel_session();
                    if (session_mgr.is_user_session_active()) {
                        std::cerr << "warn: [STUTTOMETER] Kernel ETW consumer stopped unexpectedly; "
                                  << "continuing in DEGRADED USER-ONLY mode (DPC/ISR, Disk I/O, Context Switch, and Page Fault disabled).\n";
                    }
                }
                if (session_mgr.user_consumer_failed() && !user_failure_handled) {
                    user_failure_handled = true;
                    session_mgr.stop_user_session();
                    if (session_mgr.is_kernel_session_active()) {
                        std::cerr << "warn: [STUTTOMETER] User ETW consumer stopped unexpectedly; "
                                  << "continuing in DEGRADED KERNEL-ONLY mode (DXGI Present, Audio, DxgKrnl, and DWM disabled).\n";
                    }
                }
                if (!session_mgr.is_user_session_active() && !session_mgr.is_kernel_session_active()) {
                    std::cerr << "error: [STUTTOMETER] All active ETW trace consumers terminated unexpectedly. Stopping monitoring.\n";
                    exit_code = 1;
                    break;
                }
            }

            // Periodic ~10s display refresh & DWM PID re-query (catches monitor drags & dwm.exe restarts)
            const auto now_tp = std::chrono::steady_clock::now();
            if (now_tp - last_refresh_query_tp >= std::chrono::seconds(10)) {
                last_refresh_query_tp = now_tp;
                session_mgr.refresh_dwm_pid();
                const uint32_t active_pid = trigger_engine.active_target_pid();
                if (active_pid != 0) {
                    stuttometer::DisplayRefreshInfo disp = stuttometer::query_display_refresh_info(active_pid);
                    if (disp.query_succeeded && disp.vblank_interval_ms > 0.0) {
                        trigger_engine.update_display_timing(
                            disp.vblank_interval_ms,
                            !config.present_threshold_manual ? disp.vblank_interval_ms : 0.0);
                    }
                }
            }

            if (verbose && loop_counter % stuttometer::gui_constants::VERBOSE_LOG_INTERVAL_LOOPS == 0) {
                with_info_stream([&](std::ostream& os) {
                    os << "[VERBOSE] Head: " << flight_recorder.current_head()
                       << " | Upstream Lost Events: " << session_mgr.events_lost()
                       << " | Lost Buffers: " << session_mgr.buffers_lost()
                       << " | Unpaired Evictions: " << session_mgr.unpaired_evictions()
                       << " | Insertion Failures: " << session_mgr.insertion_failures()
                       << " | Suppressed Triggers: " << trigger_engine.suppressed_trigger_count() << "\n";
                });
            }

            if (ndjson_writer) {
                stuttometer::session_helpers::drain_filtered_events(trigger_engine, *ndjson_writer, 64);
            }

            if (trigger_engine.poll_state(current_qpc, trigger_info, from_qpc, to_qpc)) {
                struct ReportScopeGuard {
                    stuttometer::TriggerEngine& engine;
                    bool skip_cooldown{false};
                    ~ReportScopeGuard() {
                        engine.on_report_completed(stuttometer::get_current_qpc(), skip_cooldown);
                    }
                } guard{trigger_engine};

                try {
                    uint64_t drops = 0;
                    stuttometer::session_helpers::capture_trigger_snapshot(session_mgr, flight_recorder, from_qpc, to_qpc, snapshot_buffer, drops);

                    stuttometer::ProviderContext p_ctx = stuttometer::session_helpers::build_provider_context(session_mgr, etw_config);
                    p_ctx.etw_events_lost_delta = (p_ctx.etw_events_lost >= last_report_events_lost)
                        ? (p_ctx.etw_events_lost - last_report_events_lost)
                        : p_ctx.etw_events_lost;
                    p_ctx.etw_buffers_lost_delta = (p_ctx.etw_buffers_lost >= last_report_buffers_lost)
                        ? (p_ctx.etw_buffers_lost - last_report_buffers_lost)
                        : p_ctx.etw_buffers_lost;
                    last_report_events_lost = p_ctx.etw_events_lost;
                    last_report_buffers_lost = p_ctx.etw_buffers_lost;

                    uint64_t unpaired_evicts = session_mgr.unpaired_evictions();
                    uint64_t ins_failures = session_mgr.insertion_failures();

                    const double effective_post_ms = (to_qpc > trigger_info.trigger_timestamp_qpc)
                        ? stuttometer::qpc_delta_to_ms(to_qpc - trigger_info.trigger_timestamp_qpc, qpc_freq)
                        : window_post_ms;

                    stuttometer::CorrelateOptions correlate_opts{
                        .window_pre_ms = window_pre_ms,
                        .window_post_ms = effective_post_ms,
                        .present_threshold_ms = trigger_engine.present_threshold_ms(),
                        .hardware_vblank_ms = trigger_engine.vblank_interval_ms(),
                        .provider_tier = provider_tier,
                        .redact = redact,
                        .judder_swing_ratio = judder_swing_ratio,
                        .enable_transition_salience = config.enable_transition_salience,
                        .dwm_pid = session_mgr.dwm_pid(),
                        .correlation_post_ms = window_post_ms,
                        .configured_warn_ratio = stuttometer::resolve_configured_warn_ratio(
                            trig_config.pacing_profile, trig_config.spike_multiplier),
                        .capture_mode = trigger_engine.is_targeted_mode()
                            ? stuttometer::CaptureMode::TARGETED
                            : stuttometer::CaptureMode::MONITOR_ALL
                    };

                    auto report = correlator.correlate(snapshot_buffer, trigger_info, qpc_freq, correlate_opts, p_ctx, drops, unpaired_evicts, ins_failures, flight_recorder.total_dropped_events());

                    const bool transition_suppressed = stuttometer::should_suppress_event_context(report.event_context);
                    guard.skip_cooldown = transition_suppressed;

                    if (transition_suppressed) {
                        if (verbose) {
                            with_info_stream([&](std::ostream& os) {
                                os << "info: [STUTTOMETER] Suppressed transition/loading event ("
                                   << stuttometer::event_context_class_to_string(report.event_context.classification)
                                   << ", " << std::fixed << std::setprecision(1) << report.trigger.duration_ms << "ms).\n";
                            });
                        }
                        if (bundle_writer.is_open()) {
                            const bool enqueued = async_writer.enqueue([report_copy = std::move(report),
                                                                        redact,
                                                                        &bundle_writer,
                                                                        &async_io_failed]() {
                                if (bundle_writer.is_open() && !bundle_writer.write_report(report_copy, redact)) {
                                    std::osyncstream(std::cerr) << "error: [STUTTOMETER] Failed to append report to session bundle\n";
                                    async_io_failed.store(true, std::memory_order_release);
                                }
                            });
                            if (enqueued) {
                                ++bundle_report_count;
                            } else {
                                std::osyncstream(std::cerr) << "warn: [STUTTOMETER] Background report writer queue full; suppressed transition was dropped from session bundle.\n";
                                async_io_failed.store(true, std::memory_order_release);
                            }
                        }
                    } else {
                        with_info_stream([&](std::ostream& os) {
                            reporter.print_console_summary(report, os, redact);
                        });

                        const bool has_disk_outputs = !output_file.empty() ||
                                                      !export_csv_path.empty() ||
                                                      bundle_writer.is_open() ||
                                                      (!output_dir.empty() && config.auto_save_mode == "per_trigger");
                        if (has_disk_outputs) {
                            const uint32_t seq_idx = report_count;
                            const bool bundle_open = bundle_writer.is_open();
                            const bool enqueued = async_writer.enqueue([report_copy = report,
                                                                        output_file,
                                                                        export_csv_path,
                                                                        output_dir,
                                                                        auto_save_mode = config.auto_save_mode,
                                                                        bundle_open,
                                                                        seq_idx,
                                                                        current_qpc,
                                                                        redact,
                                                                        &reporter,
                                                                        &per_trigger_remapper,
                                                                        &bundle_writer,
                                                                        &async_io_failed]() {
                                if (!output_file.empty()) {
                                    // Standalone overwritten --output file uses a fresh local remapper (nullptr)
                                    if (!reporter.save_to_file(report_copy, std::filesystem::path(stuttometer::utf8_to_utf16(output_file)), redact)) {
                                        std::osyncstream(std::cerr) << "error: [STUTTOMETER] Failed to write report to '" << output_file << "'\n";
                                        async_io_failed.store(true, std::memory_order_release);
                                    }
                                }
                                if (!export_csv_path.empty()) {
                                    if (!stuttometer::csv::export_to_file(report_copy, std::filesystem::path(stuttometer::utf8_to_utf16(export_csv_path)))) {
                                        std::osyncstream(std::cerr) << "error: [STUTTOMETER] Failed to export CSV to '" << export_csv_path << "'\n";
                                        async_io_failed.store(true, std::memory_order_release);
                                    }
                                }
                                if (bundle_open && bundle_writer.is_open()) {
                                    if (!bundle_writer.write_report(report_copy, redact)) {
                                        std::osyncstream(std::cerr) << "error: [STUTTOMETER] Failed to append report to session bundle\n";
                                        async_io_failed.store(true, std::memory_order_release);
                                    }
                                }
                                if (!output_dir.empty() && auto_save_mode == "per_trigger") {
                                    if (!stuttometer::session_helpers::save_per_trigger_reports(
                                            report_copy, std::filesystem::path(stuttometer::utf8_to_utf16(output_dir)), seq_idx, current_qpc, redact, reporter,
                                            "error: [STUTTOMETER] ", redact ? &per_trigger_remapper : nullptr)) {
                                        async_io_failed.store(true, std::memory_order_release);
                                    }
                                }
                            });
                            if (enqueued) {
                                if (bundle_open) {
                                    ++bundle_report_count;
                                }
                            } else {
                                std::osyncstream(std::cerr) << "warn: [STUTTOMETER] Background report writer queue full; report #"
                                          << (seq_idx + 1) << " was dropped from disk output.\n";
                                async_io_failed.store(true, std::memory_order_release);
                            }
                        }

                        ++report_count;

                        if (max_reports > 0 && report_count >= max_reports) {
                            break;
                        }
                    }
                } catch (const std::exception& ex) {
                    std::cerr << "error: [STUTTOMETER] Exception during report processing: " << ex.what() << "\n";
                }
            }

            std::this_thread::sleep_for(std::chrono::milliseconds(stuttometer::gui_constants::SESSION_LOOP_SLEEP_MS));
        }

        watcher.stop();

        info << "\ninfo: [STUTTOMETER] Stopping trace sessions and cleaning up...\n";
        const stuttometer::ProviderContext final_p_ctx_base =
            stuttometer::session_helpers::build_provider_context(session_mgr, etw_config);
        const uint64_t final_unpaired_evicts = session_mgr.unpaired_evictions();
        const uint64_t final_ins_failures = session_mgr.insertion_failures();
        const uint32_t final_dwm_pid = session_mgr.dwm_pid();
        session_mgr.stop();

        std::vector<stuttometer::TriggerEngine::FlushedTrigger> flushed_judder;
        trigger_engine.flush_pending_judder_episodes(stuttometer::get_current_qpc(), flushed_judder);
        for (const auto& ft : flushed_judder) {
            if (max_reports > 0 && report_count >= max_reports) {
                break;
            }
            try {
                uint64_t drops = 0;
                flight_recorder.snapshot(ft.from_qpc, ft.to_qpc, snapshot_buffer, &drops);

                stuttometer::ProviderContext p_ctx = final_p_ctx_base;
                p_ctx.etw_events_lost_delta = (p_ctx.etw_events_lost >= last_report_events_lost)
                    ? (p_ctx.etw_events_lost - last_report_events_lost)
                    : p_ctx.etw_events_lost;
                p_ctx.etw_buffers_lost_delta = (p_ctx.etw_buffers_lost >= last_report_buffers_lost)
                    ? (p_ctx.etw_buffers_lost - last_report_buffers_lost)
                    : p_ctx.etw_buffers_lost;
                last_report_events_lost = p_ctx.etw_events_lost;
                last_report_buffers_lost = p_ctx.etw_buffers_lost;

                const double effective_post_ms = (ft.to_qpc > ft.info.trigger_timestamp_qpc)
                    ? stuttometer::qpc_delta_to_ms(ft.to_qpc - ft.info.trigger_timestamp_qpc, qpc_freq)
                    : window_post_ms;

                stuttometer::CorrelateOptions correlate_opts{
                    .window_pre_ms = window_pre_ms,
                    .window_post_ms = effective_post_ms,
                    .present_threshold_ms = trigger_engine.present_threshold_ms(),
                    .hardware_vblank_ms = trigger_engine.vblank_interval_ms(),
                    .provider_tier = provider_tier,
                    .redact = redact,
                    .judder_swing_ratio = judder_swing_ratio,
                    .enable_transition_salience = config.enable_transition_salience,
                    .dwm_pid = final_dwm_pid,
                    .correlation_post_ms = window_post_ms,
                    .configured_warn_ratio = stuttometer::resolve_configured_warn_ratio(
                        trig_config.pacing_profile, trig_config.spike_multiplier),
                    .capture_mode = trigger_engine.is_targeted_mode()
                        ? stuttometer::CaptureMode::TARGETED
                        : stuttometer::CaptureMode::MONITOR_ALL
                };

                auto report = correlator.correlate(
                    snapshot_buffer, ft.info, qpc_freq, correlate_opts, p_ctx,
                    drops, final_unpaired_evicts, final_ins_failures, flight_recorder.total_dropped_events());

                with_info_stream([&](std::ostream& os) {
                    reporter.print_console_summary(report, os, redact);
                });

                const bool has_disk_outputs = !output_file.empty() ||
                                              !export_csv_path.empty() ||
                                              bundle_writer.is_open() ||
                                              (!output_dir.empty() && config.auto_save_mode == "per_trigger");
                if (has_disk_outputs) {
                    const uint32_t seq_idx = report_count;
                    const uint64_t flush_qpc = stuttometer::get_current_qpc();
                    const bool bundle_open = bundle_writer.is_open();
                    const bool enqueued = async_writer.enqueue([report_copy = std::move(report),
                                                                output_file,
                                                                export_csv_path,
                                                                output_dir,
                                                                auto_save_mode = config.auto_save_mode,
                                                                bundle_open,
                                                                seq_idx,
                                                                flush_qpc,
                                                                redact,
                                                                &reporter,
                                                                &per_trigger_remapper,
                                                                &bundle_writer,
                                                                &async_io_failed]() {
                        if (!output_file.empty()) {
                            if (!reporter.save_to_file(report_copy, std::filesystem::path(stuttometer::utf8_to_utf16(output_file)), redact)) {
                                std::osyncstream(std::cerr) << "error: [STUTTOMETER] Failed to write report to '" << output_file << "'\n";
                                async_io_failed.store(true, std::memory_order_release);
                            }
                        }
                        if (!export_csv_path.empty()) {
                            if (!stuttometer::csv::export_to_file(report_copy, std::filesystem::path(stuttometer::utf8_to_utf16(export_csv_path)))) {
                                std::osyncstream(std::cerr) << "error: [STUTTOMETER] Failed to export CSV to '" << export_csv_path << "'\n";
                                async_io_failed.store(true, std::memory_order_release);
                            }
                        }
                        if (bundle_open && bundle_writer.is_open()) {
                            if (!bundle_writer.write_report(report_copy, redact)) {
                                std::osyncstream(std::cerr) << "error: [STUTTOMETER] Failed to append report to session bundle\n";
                                async_io_failed.store(true, std::memory_order_release);
                            }
                        }
                        if (!output_dir.empty() && auto_save_mode == "per_trigger") {
                            if (!stuttometer::session_helpers::save_per_trigger_reports(
                                    report_copy, std::filesystem::path(stuttometer::utf8_to_utf16(output_dir)), seq_idx, flush_qpc, redact, reporter,
                                    "error: [STUTTOMETER] ", redact ? &per_trigger_remapper : nullptr)) {
                                async_io_failed.store(true, std::memory_order_release);
                            }
                        }
                    });
                    if (enqueued) {
                        if (bundle_open) {
                            ++bundle_report_count;
                        }
                    } else {
                        std::osyncstream(std::cerr) << "warn: [STUTTOMETER] Background report writer queue full; report #"
                                  << (seq_idx + 1) << " was dropped from disk output.\n";
                        async_io_failed.store(true, std::memory_order_release);
                    }
                }
                ++report_count;
            } catch (const std::exception& ex) {
                std::cerr << "error: [STUTTOMETER] Exception during flushed judder report processing: " << ex.what() << "\n";
            }
        }
        session_mgr.set_ndjson_writer(nullptr);
        async_writer.stop();
        bool exit_with_io_error = async_io_failed.load(std::memory_order_acquire);
        if (async_writer.dropped_tasks() > 0) {
            std::osyncstream(std::cerr) << "warn: [STUTTOMETER] Background report writer dropped "
                      << async_writer.dropped_tasks() << " disk write task(s) due to queue saturation.\n";
            exit_with_io_error = true;
        }
        if (bundle_writer.is_open()) {
            const double session_dur_ms = stuttometer::qpc_delta_to_ms(stuttometer::get_current_qpc() - session_start_qpc, qpc_freq);
            const bool ever_attached = (target_pid != 0) ||
                                       (trigger_engine.active_target_pid() != 0) ||
                                       (trigger_engine.target_transition_epoch() > 0);
            const stuttometer::CaptureMode final_capture_mode =
                ever_attached
                    ? stuttometer::CaptureMode::TARGETED
                    : (!target_process_name.empty()
                           ? stuttometer::CaptureMode::WAITING_FOR_PROCESS
                           : stuttometer::CaptureMode::MONITOR_ALL);
            if (!bundle_writer.write_cli_summary(bundle_report_count, session_dur_ms, final_capture_mode)) {
                std::osyncstream(std::cerr) << "error: [STUTTOMETER] Failed to write session bundle CLI summary.\n";
                exit_with_io_error = true;
            }
            bundle_writer.close();
        }
        if (ndjson_writer) {
            stuttometer::session_helpers::drain_filtered_events(trigger_engine, *ndjson_writer);
            ndjson_writer->stop();
            info << "info: [STUTTOMETER] NDJSON writer: " << ndjson_writer->written_records()
                 << " written, " << ndjson_writer->dropped_records() << " dropped";
            if (ndjson_writer->io_errors() > 0) {
                info << ", " << ndjson_writer->io_errors() << " I/O error(s)";
                std::osyncstream(std::cerr) << "error: [STUTTOMETER] NDJSON writer encountered "
                          << ndjson_writer->io_errors() << " I/O error(s).\n";
                exit_with_io_error = true;
            }
            info << ".\n";
        }
        info << "info: [STUTTOMETER] Done. Total reports generated: " << report_count << "\n";
        if (exit_with_io_error) {
            return 1;
        }
    } catch (const std::exception& ex) {
        std::cerr << "error: [STUTTOMETER] Fatal exception in monitoring session: " << ex.what() << "\n";
        session_mgr.stop();
        session_mgr.set_ndjson_writer(nullptr);
        if (ndjson_writer) {
            stuttometer::session_helpers::drain_filtered_events(trigger_engine, *ndjson_writer);
            ndjson_writer->stop();
        }
        return 1;
    } catch (...) {
        std::cerr << "error: [STUTTOMETER] Fatal unknown exception in monitoring session.\n";
        session_mgr.stop();
        session_mgr.set_ndjson_writer(nullptr);
        if (ndjson_writer) {
            stuttometer::session_helpers::drain_filtered_events(trigger_engine, *ndjson_writer);
            ndjson_writer->stop();
        }
        return 1;
    }

    return exit_code;
}

#if defined(_WIN32)
int wmain(int argc, wchar_t** argv) {
    std::vector<std::string> utf8_args;
    utf8_args.reserve(static_cast<size_t>(argc > 0 ? argc : 0));
    std::vector<const char*> utf8_argv;
    utf8_argv.reserve(static_cast<size_t>(argc > 0 ? argc : 0));
    for (int i = 0; i < argc; ++i) {
        utf8_args.push_back(argv[i] ? stuttometer::utf16_to_utf8(argv[i]) : std::string{});
        utf8_argv.push_back(utf8_args.back().c_str());
    }
    return run_stuttometer_cli(argc, utf8_argv.data());
}
#else
int main(int argc, char** argv) {
    return run_stuttometer_cli(argc, argv);
}
#endif
