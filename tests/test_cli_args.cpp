#include "test_common.hpp"
#include "test_alloc_guard.hpp"
#include "stuttometer/cli_parser.hpp"
#include "stuttometer/gui_config.hpp"
#include "stuttometer/trigger_engine.hpp"
#include "stuttometer/version.hpp"
#include "stuttometer/internal/process_watcher.hpp"
#include "stuttometer/privilege_utils.hpp"
#include <nlohmann/json.hpp>
#include <windows.h>
#include <iostream>
#include <sstream>
#include <vector>
#include <string>
#include <cmath>
#include <chrono>
#include <thread>
#include <algorithm>
#include <filesystem>
#include <fstream>
#include <atomic>

using namespace stuttometer;

static void test_pacing_profile_parsing() {
    std::cout << "[TEST] Testing --pacing-profile parsing...\n";

    {
        const char* argv[] = { "stuttometer.exe", "--pacing-profile", "auto" };
        CliConfig config;
        std::ostringstream out, err;
        auto res = parse_cli_args(3, argv, config, out, err);
        STUTTO_ASSERT(res == CliParseResult::OK);
        STUTTO_ASSERT(config.pacing_profile == PacingProfile::AUTO_ADAPTIVE);
    }

    {
        const char* argv[] = { "stuttometer.exe", "--pacing-profile", "high-refresh" };
        CliConfig config;
        std::ostringstream out, err;
        auto res = parse_cli_args(3, argv, config, out, err);
        STUTTO_ASSERT(res == CliParseResult::OK);
        STUTTO_ASSERT(config.pacing_profile == PacingProfile::HIGH_REFRESH);
        STUTTO_ASSERT(config.spike_multiplier == HIGH_REFRESH_SPIKE_MULTIPLIER);
        STUTTO_ASSERT(config.min_spike_delta_ms == HIGH_REFRESH_MIN_DELTA_MS);
    }

    {
        const char* argv[] = { "stuttometer.exe", "--pacing-profile", "conservative" };
        CliConfig config;
        std::ostringstream out, err;
        auto res = parse_cli_args(3, argv, config, out, err);
        STUTTO_ASSERT(res == CliParseResult::OK);
        STUTTO_ASSERT(config.pacing_profile == PacingProfile::CONSERVATIVE);
        STUTTO_ASSERT(config.spike_multiplier == CONSERVATIVE_SPIKE_MULTIPLIER);
        STUTTO_ASSERT(config.min_spike_delta_ms == CONSERVATIVE_MIN_DELTA_MS);
    }

    std::cout << "  -> --pacing-profile parsing passed.\n";
}

static void test_rejection_of_invalid_profiles() {
    std::cout << "[TEST] Testing rejection of invalid profile names...\n";

    {
        const char* argv[] = { "stuttometer.exe", "--pacing-profile", "custom" };
        CliConfig config;
        std::ostringstream out, err;
        auto res = parse_cli_args(3, argv, config, out, err);
        STUTTO_ASSERT(res == CliParseResult::ERROR_USAGE);
        STUTTO_ASSERT(err.str().find("Invalid --pacing-profile") != std::string::npos);
    }

    {
        const char* argv[] = { "stuttometer.exe", "--pacing-profile", "invalid" };
        CliConfig config;
        std::ostringstream out, err;
        auto res = parse_cli_args(3, argv, config, out, err);
        STUTTO_ASSERT(res == CliParseResult::ERROR_USAGE);
        STUTTO_ASSERT(err.str().find("Invalid --pacing-profile") != std::string::npos);
    }

    std::cout << "  -> Invalid profile names rejected.\n";
}

static void test_high_refresh_alias() {
    std::cout << "[TEST] Testing --high-refresh alias resolution...\n";

    const char* argv[] = { "stuttometer.exe", "--high-refresh" };
    CliConfig config;
    std::ostringstream out, err;
    auto res = parse_cli_args(2, argv, config, out, err);
    STUTTO_ASSERT(res == CliParseResult::OK);
    STUTTO_ASSERT(config.pacing_profile == PacingProfile::HIGH_REFRESH);
    STUTTO_ASSERT(config.spike_multiplier == HIGH_REFRESH_SPIKE_MULTIPLIER);
    STUTTO_ASSERT(config.min_spike_delta_ms == HIGH_REFRESH_MIN_DELTA_MS);

    std::cout << "  -> --high-refresh alias resolved.\n";
}

static void test_pacing_profile_precedence_over_alias() {
    std::cout << "[TEST] Testing --pacing-profile taking precedence over --high-refresh (NM3)...\n";

    const char* argv[] = { "stuttometer.exe", "--pacing-profile", "auto", "--high-refresh" };
    CliConfig config;
    std::ostringstream out, err;
    auto res = parse_cli_args(4, argv, config, out, err);
    STUTTO_ASSERT(res == CliParseResult::OK);
    STUTTO_ASSERT(config.pacing_profile == PacingProfile::AUTO_ADAPTIVE);
    STUTTO_ASSERT(err.str().find("[Config] Note: --pacing-profile took precedence over --high-refresh") != std::string::npos);

    std::cout << "  -> Precedence over alias verified.\n";
}

static void test_precedence_explicit_override() {
    std::cout << "[TEST] Testing explicit parameter overrides...\n";

    {
        // --high-refresh --spike-multiplier 3.0 -> CUSTOM with 3.0 / 4.0
        const char* argv[] = { "stuttometer.exe", "--high-refresh", "--spike-multiplier", "3.0" };
        CliConfig config;
        std::ostringstream out, err;
        auto res = parse_cli_args(4, argv, config, out, err);
        STUTTO_ASSERT(res == CliParseResult::OK);
        STUTTO_ASSERT(config.pacing_profile == PacingProfile::CUSTOM);
        STUTTO_ASSERT(config.spike_multiplier == 3.0);
        STUTTO_ASSERT(config.min_spike_delta_ms == 4.0);
        STUTTO_ASSERT(err.str().find("[Config] Note: Explicit parameter override active; operating in CUSTOM profile.") != std::string::npos);
    }

    {
        // Implicit custom: --spike-multiplier 3.0 without --pacing-profile
        const char* argv[] = { "stuttometer.exe", "--spike-multiplier", "3.0" };
        CliConfig config;
        std::ostringstream out, err;
        auto res = parse_cli_args(3, argv, config, out, err);
        STUTTO_ASSERT(res == CliParseResult::OK);
        STUTTO_ASSERT(config.pacing_profile == PacingProfile::CUSTOM);
        STUTTO_ASSERT(config.spike_multiplier == 3.0);
        STUTTO_ASSERT(config.min_spike_delta_ms == 4.0);
    }

    std::cout << "  -> Explicit parameter overrides verified.\n";
}

static void test_version_and_self_check() {
    std::cout << "[TEST] Testing --version vs --self-check...\n";

    {
        // --version beats --self-check and returns EXIT_SUCCESS
        const char* argv[] = { "stuttometer.exe", "--version", "--self-check" };
        CliConfig config;
        std::ostringstream out, err;
        auto res = parse_cli_args(3, argv, config, out, err);
        STUTTO_ASSERT(res == CliParseResult::EXIT_HANDLED);
        std::string expected_banner = "Stuttometer v" + std::string(stuttometer::TOOL_VERSION);
        STUTTO_ASSERT(out.str().find(expected_banner) != std::string::npos);
    }

    {
        // --dump-events - combined with --version returns EXIT_FAILURE
        const char* argv[] = { "stuttometer.exe", "--dump-events", "-", "--version" };
        CliConfig config;
        std::ostringstream out, err;
        auto res = parse_cli_args(4, argv, config, out, err);
        STUTTO_ASSERT(res == CliParseResult::ERROR_USAGE);
        STUTTO_ASSERT(err.str().find("--dump-events - cannot be combined with --version") != std::string::npos);
    }

    {
        // --dump-events - combined with --self-check returns SUCCESS with config.run_self_check == true, dump_events_path == "-", no out text
        const char* argv[] = { "stuttometer.exe", "--dump-events", "-", "--self-check" };
        CliConfig config;
        std::ostringstream out, err;
        auto res = parse_cli_args(4, argv, config, out, err);
        STUTTO_ASSERT(res == CliParseResult::OK);
        STUTTO_ASSERT(config.run_self_check == true);
        STUTTO_ASSERT(config.dump_events_path == "-");
        STUTTO_ASSERT(out.str().empty());
    }

    std::cout << "  -> --version and --self-check verified.\n";
}

static void test_range_validations() {
    std::cout << "[TEST] Testing range validations...\n";

    {
        const char* argv[] = { "stuttometer.exe", "--window-ms", "10" };
        CliConfig config;
        std::ostringstream out, err;
        auto res = parse_cli_args(3, argv, config, out, err);
        STUTTO_ASSERT(res == CliParseResult::ERROR_USAGE);
        STUTTO_ASSERT(err.str().find("--window-ms") != std::string::npos);
    }

    {
        const char* argv[] = { "stuttometer.exe", "--present-threshold-ms", "1.0" };
        CliConfig config;
        std::ostringstream out, err;
        auto res = parse_cli_args(3, argv, config, out, err);
        STUTTO_ASSERT(res == CliParseResult::ERROR_USAGE);
        STUTTO_ASSERT(err.str().find("--present-threshold-ms") != std::string::npos);
    }

    {
        const char* argv[] = { "stuttometer.exe", "--spike-multiplier", "0.5" };
        CliConfig config;
        std::ostringstream out, err;
        auto res = parse_cli_args(3, argv, config, out, err);
        STUTTO_ASSERT(res == CliParseResult::ERROR_USAGE);
        STUTTO_ASSERT(err.str().find("--spike-multiplier") != std::string::npos);
    }

    std::cout << "  -> Range validations verified.\n";
}

static bool is_integer_option(std::string_view name) {
    return name == "--dpc-threshold-us" ||
           name == "--isr-threshold-us" ||
           name == "--disk-threshold-ms" ||
           name == "--cswitch-threshold-ms" ||
           name == "--d3d12-pso-threshold-ms" ||
           name == "--vram-threshold-mb" ||
           name == "--mem-alloc-threshold-mb" ||
           name == "--mem-trim-threshold-mb" ||
           name == "--mem-physical-latency-us" ||
           name == "--buffer-slots" ||
           name == "--judder-min-alternations";
}

static std::string format_cli_val(double val, bool is_int) {
    if (is_int) {
        return std::to_string(static_cast<int64_t>(val));
    }
    std::ostringstream oss;
    oss << val;
    return oss.str();
}

static double get_cli_eps(std::string_view name) {
    if (is_integer_option(name)) return 1.0;
    if (name == "--judder-swing-ratio") return 0.05;
    if (name == "--spike-multiplier" || name == "--min-spike-delta-ms" || name == "--present-threshold-ms") return 0.1;
    if (name == "--smi-threshold-ms") return 0.5;
    return 1.0;
}

struct CliTestRange {
    const char* name;
    double min_val;
    double max_val;
    double (*getter)(const CliConfig&);
};

static const CliTestRange CLI_TEST_RANGES[] = {
    {"--window-ms",               50.0,    1000.0,   [](const CliConfig& c) { return c.window_pre_ms; }},
    {"--post-trigger-ms",         0.0,     200.0,    [](const CliConfig& c) { return c.window_post_ms; }},
    {"--present-threshold-ms",    2.0,     200.0,    [](const CliConfig& c) { return c.present_threshold_ms; }},
    {"--cooldown-ms",             100.0,   10000.0,  [](const CliConfig& c) { return c.cooldown_ms; }},
    {"--dpc-threshold-us",        100.0,   50000.0,  [](const CliConfig& c) { return static_cast<double>(c.dpc_threshold_us); }},
    {"--isr-threshold-us",        50.0,    50000.0,  [](const CliConfig& c) { return static_cast<double>(c.isr_threshold_us); }},
    {"--disk-threshold-ms",       1.0,     1000.0,   [](const CliConfig& c) { return static_cast<double>(c.disk_threshold_ms); }},
    {"--cswitch-threshold-ms",    1.0,     500.0,    [](const CliConfig& c) { return static_cast<double>(c.cswitch_preempt_ms); }},
    {"--smi-threshold-ms",        10.0,    100.0,    [](const CliConfig& c) { return c.smi_severity_threshold_ms; }},
    {"--d3d12-pso-threshold-ms",  1.0,     500.0,    [](const CliConfig& c) { return static_cast<double>(c.d3d12_pso_threshold_ms); }},
    {"--vram-threshold-mb",       1.0,     1024.0,   [](const CliConfig& c) { return static_cast<double>(c.vram_demoted_threshold_mb); }},
    {"--mem-alloc-threshold-mb",  1.0,     1024.0,   [](const CliConfig& c) { return static_cast<double>(c.mem_alloc_threshold_mb); }},
    {"--mem-trim-threshold-mb",   1.0,     1024.0,   [](const CliConfig& c) { return static_cast<double>(c.mem_trim_threshold_mb); }},
    {"--mem-physical-latency-us", 50.0,    50000.0,  [](const CliConfig& c) { return static_cast<double>(c.mem_physical_latency_us); }},
    {"--buffer-slots",            static_cast<double>(MIN_BUFFER_SLOTS), static_cast<double>(MAX_BUFFER_SLOTS), [](const CliConfig& c) { return static_cast<double>(c.buffer_slots); }},
    {"--spike-multiplier",        1.2,     10.0,     [](const CliConfig& c) { return c.spike_multiplier; }},
    {"--min-spike-delta-ms",      1.0,     50.0,     [](const CliConfig& c) { return c.min_spike_delta_ms; }},
    {"--judder-swing-ratio",      0.1,     1.0,      [](const CliConfig& c) { return c.judder_swing_ratio; }},
    {"--judder-min-alternations", 1.0,     50.0,     [](const CliConfig& c) { return static_cast<double>(c.judder_min_alternations); }}
};

static void test_cli_ranges_table() {
    std::cout << "[TEST] Testing CLI option boundary and range validation...\n";

    for (const auto& r : CLI_TEST_RANGES) {
        const bool is_int = is_integer_option(r.name);
        const double eps = get_cli_eps(r.name);

        const std::string min_str = format_cli_val(r.min_val, is_int);
        const std::string max_str = format_cli_val(r.max_val, is_int);
        const std::string below_str = format_cli_val(r.min_val - eps, is_int);
        const std::string above_str = format_cli_val(r.max_val + eps, is_int);

        // Min bound CLI test
        {
            const char* argv[] = { "stuttometer.exe", r.name, min_str.c_str() };
            CliConfig config;
            std::ostringstream out, err;
            auto res = parse_cli_args(3, argv, config, out, err);
            STUTTO_ASSERT(res == CliParseResult::OK);
            STUTTO_ASSERT(std::abs(r.getter(config) - r.min_val) < 0.001);
        }

        // Max bound CLI test
        {
            const char* argv[] = { "stuttometer.exe", r.name, max_str.c_str() };
            CliConfig config;
            std::ostringstream out, err;
            auto res = parse_cli_args(3, argv, config, out, err);
            STUTTO_ASSERT(res == CliParseResult::OK);
            STUTTO_ASSERT(std::abs(r.getter(config) - r.max_val) < 0.001);
        }

        // Below min CLI test
        {
            const char* argv[] = { "stuttometer.exe", r.name, below_str.c_str() };
            CliConfig config;
            std::ostringstream out, err;
            auto res = parse_cli_args(3, argv, config, out, err);
            STUTTO_ASSERT(res == CliParseResult::ERROR_USAGE);
            STUTTO_ASSERT(err.str().find(r.name) != std::string::npos);
        }

        // Above max CLI test
        {
            const char* argv[] = { "stuttometer.exe", r.name, above_str.c_str() };
            CliConfig config;
            std::ostringstream out, err;
            auto res = parse_cli_args(3, argv, config, out, err);
            STUTTO_ASSERT(res == CliParseResult::ERROR_USAGE);
            STUTTO_ASSERT(err.str().find(r.name) != std::string::npos);
        }
    }

    std::cout << "  -> All 19 CLI range boundaries and violations verified successfully.\n";
}

static void test_help_flags() {
    std::cout << "[TEST] Testing -h and --help flags (NB4)...\n";

    {
        const char* argv[] = { "stuttometer.exe", "-h" };
        CliConfig config;
        std::ostringstream out, err;
        auto res = parse_cli_args(2, argv, config, out, err);
        STUTTO_ASSERT(res == CliParseResult::EXIT_HANDLED);
        STUTTO_ASSERT(out.str().find("Stuttometer") != std::string::npos);
        STUTTO_ASSERT(out.str().find("--pacing-profile") != std::string::npos);
    }

    {
        const char* argv[] = { "stuttometer.exe", "--help" };
        CliConfig config;
        std::ostringstream out, err;
        auto res = parse_cli_args(2, argv, config, out, err);
        STUTTO_ASSERT(res == CliParseResult::EXIT_HANDLED);
        STUTTO_ASSERT(out.str().find("Stuttometer") != std::string::npos);
        STUTTO_ASSERT(out.str().find("--pacing-profile") != std::string::npos);
    }

    std::cout << "  -> Help flags verified.\n";
}

static void test_manual_threshold_flags() {
    std::cout << "[TEST] Testing manual threshold tracking flags...\n";

    // 1. Defaults: neither flag present
    {
        const char* argv[] = { "stuttometer.exe" };
        CliConfig config;
        std::ostringstream out, err;
        auto res = parse_cli_args(1, argv, config, out, err);
        STUTTO_ASSERT(res == CliParseResult::OK);
        STUTTO_ASSERT(!config.present_threshold_manual);
        STUTTO_ASSERT(!config.smi_threshold_manual);
        STUTTO_ASSERT(config.present_threshold_ms == 16.67);
        STUTTO_ASSERT(config.smi_severity_threshold_ms == 33.3);
    }

    // 2. Explicit --present-threshold-ms
    {
        const char* argv[] = { "stuttometer.exe", "--present-threshold-ms", "20.0" };
        CliConfig config;
        std::ostringstream out, err;
        auto res = parse_cli_args(3, argv, config, out, err);
        STUTTO_ASSERT(res == CliParseResult::OK);
        STUTTO_ASSERT(config.present_threshold_manual);
        STUTTO_ASSERT(!config.smi_threshold_manual);
        STUTTO_ASSERT(config.present_threshold_ms == 20.0);
    }

    // 3. Explicit --smi-threshold-ms
    {
        const char* argv[] = { "stuttometer.exe", "--smi-threshold-ms", "45.0" };
        CliConfig config;
        std::ostringstream out, err;
        auto res = parse_cli_args(3, argv, config, out, err);
        STUTTO_ASSERT(res == CliParseResult::OK);
        STUTTO_ASSERT(!config.present_threshold_manual);
        STUTTO_ASSERT(config.smi_threshold_manual);
        STUTTO_ASSERT(config.smi_severity_threshold_ms == 45.0);
    }

    // 4. Both flags together
    {
        const char* argv[] = { "stuttometer.exe", "--present-threshold-ms", "8.33", "--smi-threshold-ms", "25.0" };
        CliConfig config;
        std::ostringstream out, err;
        auto res = parse_cli_args(5, argv, config, out, err);
        STUTTO_ASSERT(res == CliParseResult::OK);
        STUTTO_ASSERT(config.present_threshold_manual);
        STUTTO_ASSERT(config.smi_threshold_manual);
        STUTTO_ASSERT(config.present_threshold_ms == 8.33);
        STUTTO_ASSERT(config.smi_severity_threshold_ms == 25.0);
    }

    std::cout << "  -> Manual threshold tracking flags verified.\n";
}

static void test_min_report_severity_flag() {
    std::cout << "[TEST] Testing --min-report-severity flag...\n";

    // 1. Default (no flag passed)
    {
        const char* argv[] = { "stuttometer.exe" };
        CliConfig config;
        std::ostringstream out, err;
        auto res = parse_cli_args(1, argv, config, out, err);
        STUTTO_ASSERT(res == CliParseResult::OK);
        STUTTO_ASSERT(!config.min_report_severity_manual);
        STUTTO_ASSERT(config.min_report_severity == ReportSeverity::WARNING);
    }

    // 2. Explicit 'all'
    {
        const char* argv[] = { "stuttometer.exe", "--min-report-severity", "all" };
        CliConfig config;
        std::ostringstream out, err;
        auto res = parse_cli_args(3, argv, config, out, err);
        STUTTO_ASSERT(res == CliParseResult::OK);
        STUTTO_ASSERT(config.min_report_severity_manual);
        STUTTO_ASSERT(config.min_report_severity == ReportSeverity::ALL);
    }

    // 3. Explicit 'warning'
    {
        const char* argv[] = { "stuttometer.exe", "--min-report-severity", "warning" };
        CliConfig config;
        std::ostringstream out, err;
        auto res = parse_cli_args(3, argv, config, out, err);
        STUTTO_ASSERT(res == CliParseResult::OK);
        STUTTO_ASSERT(config.min_report_severity_manual);
        STUTTO_ASSERT(config.min_report_severity == ReportSeverity::WARNING);
    }

    // 4. Explicit 'danger'
    {
        const char* argv[] = { "stuttometer.exe", "--min-report-severity", "danger" };
        CliConfig config;
        std::ostringstream out, err;
        auto res = parse_cli_args(3, argv, config, out, err);
        STUTTO_ASSERT(res == CliParseResult::OK);
        STUTTO_ASSERT(config.min_report_severity_manual);
        STUTTO_ASSERT(config.min_report_severity == ReportSeverity::DANGER);
    }

    // 5. Invalid severity value
    {
        const char* argv[] = { "stuttometer.exe", "--min-report-severity", "ultra" };
        CliConfig config;
        std::ostringstream out, err;
        auto res = parse_cli_args(3, argv, config, out, err);
        STUTTO_ASSERT(res == CliParseResult::ERROR_USAGE);
    }

    std::cout << "  -> --min-report-severity flag parsing verified.\n";
}

static void test_presets_and_cli_flags() {
    std::cout << "[TEST] Testing --preset, --osd-min-severity, and --judder-min-alternations flags...\n";

    // 1. Default preset is BALANCED
    {
        const char* argv[] = { "stuttometer.exe" };
        CliConfig config;
        std::ostringstream out, err;
        auto res = parse_cli_args(1, argv, config, out, err);
        STUTTO_ASSERT(res == CliParseResult::OK);
        STUTTO_ASSERT(!config.preset_manual);
        STUTTO_ASSERT(config.preset == DetectionPreset::BALANCED);
        STUTTO_ASSERT(config.min_report_severity == ReportSeverity::WARNING);
        STUTTO_ASSERT(config.osd_min_severity == ReportSeverity::DANGER);
        STUTTO_ASSERT(config.judder_min_alternations == 5);
        STUTTO_ASSERT(config.judder_swing_ratio == 0.50);
    }

    // 2. --preset competitive
    {
        const char* argv[] = { "stuttometer.exe", "--preset", "competitive" };
        CliConfig config;
        std::ostringstream out, err;
        auto res = parse_cli_args(3, argv, config, out, err);
        STUTTO_ASSERT(res == CliParseResult::OK);
        STUTTO_ASSERT(config.preset_manual);
        STUTTO_ASSERT(config.preset == DetectionPreset::COMPETITIVE);
        STUTTO_ASSERT(config.min_report_severity == ReportSeverity::WARNING);
        STUTTO_ASSERT(config.judder_min_alternations == 3);
        STUTTO_ASSERT(config.judder_swing_ratio == 0.35);
    }

    // 3. --preset conservative
    {
        const char* argv[] = { "stuttometer.exe", "--preset", "conservative" };
        CliConfig config;
        std::ostringstream out, err;
        auto res = parse_cli_args(3, argv, config, out, err);
        STUTTO_ASSERT(res == CliParseResult::OK);
        STUTTO_ASSERT(config.preset_manual);
        STUTTO_ASSERT(config.preset == DetectionPreset::CONSERVATIVE);
        STUTTO_ASSERT(config.min_report_severity == ReportSeverity::DANGER);
        STUTTO_ASSERT(config.judder_min_alternations == 8);
        STUTTO_ASSERT(config.judder_swing_ratio == 0.60);
    }

    // 4. --preset forensic
    {
        const char* argv[] = { "stuttometer.exe", "--preset", "forensic" };
        CliConfig config;
        std::ostringstream out, err;
        auto res = parse_cli_args(3, argv, config, out, err);
        STUTTO_ASSERT(res == CliParseResult::OK);
        STUTTO_ASSERT(config.preset_manual);
        STUTTO_ASSERT(config.preset == DetectionPreset::FORENSIC);
        STUTTO_ASSERT(config.min_report_severity == ReportSeverity::ALL);
        STUTTO_ASSERT(config.judder_min_alternations == 3);
        STUTTO_ASSERT(config.judder_swing_ratio == 0.35);
    }

    // 5. Invalid --preset
    {
        const char* argv[] = { "stuttometer.exe", "--preset", "invalid_preset" };
        CliConfig config;
        std::ostringstream out, err;
        auto res = parse_cli_args(3, argv, config, out, err);
        STUTTO_ASSERT(res == CliParseResult::ERROR_USAGE);
    }

    // 6. --osd-min-severity
    {
        const char* argv[] = { "stuttometer.exe", "--osd-min-severity", "warning" };
        CliConfig config;
        std::ostringstream out, err;
        auto res = parse_cli_args(3, argv, config, out, err);
        STUTTO_ASSERT(res == CliParseResult::OK);
        STUTTO_ASSERT(config.osd_min_severity_manual);
        STUTTO_ASSERT(config.osd_min_severity == ReportSeverity::WARNING);
    }
    {
        const char* argv[] = { "stuttometer.exe", "--osd-min-severity", "bogus" };
        CliConfig config;
        std::ostringstream out, err;
        auto res = parse_cli_args(3, argv, config, out, err);
        STUTTO_ASSERT(res == CliParseResult::ERROR_USAGE);
    }

    // 7. --judder-min-alternations
    {
        const char* argv[] = { "stuttometer.exe", "--judder-min-alternations", "10" };
        CliConfig config;
        std::ostringstream out, err;
        auto res = parse_cli_args(3, argv, config, out, err);
        STUTTO_ASSERT(res == CliParseResult::OK);
        STUTTO_ASSERT(config.judder_min_alternations_manual);
        STUTTO_ASSERT(config.judder_min_alternations == 10);
    }
    {
        const char* argv[] = { "stuttometer.exe", "--judder-min-alternations", "0" };
        CliConfig config;
        std::ostringstream out, err;
        auto res = parse_cli_args(3, argv, config, out, err);
        STUTTO_ASSERT(res == CliParseResult::ERROR_USAGE);
    }
    {
        const char* argv[] = { "stuttometer.exe", "--judder-min-alternations", "51" };
        CliConfig config;
        std::ostringstream out, err;
        auto res = parse_cli_args(3, argv, config, out, err);
        STUTTO_ASSERT(res == CliParseResult::ERROR_USAGE);
    }

    // 8. Override flips preset to CUSTOM
    {
        const char* argv[] = { "stuttometer.exe", "--preset", "competitive", "--spike-multiplier", "3.0" };
        CliConfig config;
        std::ostringstream out, err;
        auto res = parse_cli_args(5, argv, config, out, err);
        STUTTO_ASSERT(res == CliParseResult::OK);
        STUTTO_ASSERT(config.preset == DetectionPreset::CUSTOM);
        STUTTO_ASSERT(config.spike_multiplier == 3.0);
        STUTTO_ASSERT(err.str().find("CUSTOM preset") != std::string::npos);
    }

    // 9. Override with judder swing ratio flips to CUSTOM
    {
        const char* argv[] = { "stuttometer.exe", "--preset", "balanced", "--judder-swing-ratio", "0.45" };
        CliConfig config;
        std::ostringstream out, err;
        auto res = parse_cli_args(5, argv, config, out, err);
        STUTTO_ASSERT(res == CliParseResult::OK);
        STUTTO_ASSERT(config.preset == DetectionPreset::CUSTOM);
        STUTTO_ASSERT(config.judder_swing_ratio == 0.45);
        STUTTO_ASSERT(err.str().find("CUSTOM preset") != std::string::npos);
    }

    // 10. Preset propagation for vblank floors (F1)
    {
        const char* argv[] = { "stuttometer.exe", "--preset", "conservative" };
        CliConfig config;
        std::ostringstream out, err;
        auto res = parse_cli_args(3, argv, config, out, err);
        STUTTO_ASSERT(res == CliParseResult::OK);
        STUTTO_ASSERT(config.preset == DetectionPreset::CONSERVATIVE);
        STUTTO_ASSERT(config.dwm_min_missed_vblanks == 3);
        STUTTO_ASSERT(config.kernel_frame_stall_min_missed_vblanks == 3);
    }
    {
        const char* argv[] = { "stuttometer.exe", "--preset", "balanced" };
        CliConfig config;
        std::ostringstream out, err;
        auto res = parse_cli_args(3, argv, config, out, err);
        STUTTO_ASSERT(res == CliParseResult::OK);
        STUTTO_ASSERT(config.preset == DetectionPreset::BALANCED);
        STUTTO_ASSERT(config.dwm_min_missed_vblanks == 2);
        STUTTO_ASSERT(config.kernel_frame_stall_min_missed_vblanks == 2);
    }

    std::cout << "  -> Presets and new CLI flags verified successfully.\n";
}

static void test_process_watcher_lifecycle() {
    std::cout << "[TEST] Testing ProcessWatcher lifecycle and query interface...\n";

    struct MockState {
        uint32_t active_pid = 0;
        uint32_t last_detached_pid = 0;
        bool waiting = true;
        std::vector<std::string> log;
    } mock;

    stuttometer::WatcherCallbacks cb;
    cb.user_data = &mock;
    cb.try_attach = [](uint32_t pid, void* ud) -> bool {
        auto* m = static_cast<MockState*>(ud);
        if (m->active_pid == pid && !m->waiting) {
            return true; // idempotent
        }
        if (m->active_pid == 0 && m->waiting) {
            m->active_pid = pid;
            m->last_detached_pid = 0;
            m->waiting = false;
            return true;
        }
        return false;
    };
    cb.try_detach = [](uint32_t pid, void* ud) -> bool {
        auto* m = static_cast<MockState*>(ud);
        if (m->active_pid == 0 && m->waiting && m->last_detached_pid == pid) {
            return true; // idempotent
        }
        if (m->active_pid == pid) {
            m->active_pid = 0;
            m->last_detached_pid = pid;
            m->waiting = true;
            return true;
        }
        return false;
    };
    cb.is_waiting = [](void* ud) -> bool {
        return static_cast<MockState*>(ud)->waiting;
    };
    cb.get_active_pid = [](void* ud) -> uint32_t {
        return static_cast<MockState*>(ud)->active_pid;
    };
    cb.on_attach_success = [](uint32_t pid, std::string_view name, void* ud) {
        auto* m = static_cast<MockState*>(ud);
        m->log.push_back("ATTACH:" + std::string(name) + ":" + std::to_string(pid));
    };
    cb.on_detach_success = [](uint32_t pid, std::string_view name, void* ud) {
        auto* m = static_cast<MockState*>(ud);
        m->log.push_back("DETACH:" + std::string(name) + ":" + std::to_string(pid));
    };

    stuttometer::ProcessWatcher watcher;
    STUTTO_ASSERT(!watcher.is_running());

    // 1. Starting with empty target should not launch thread
    watcher.start("", cb);
    STUTTO_ASSERT(!watcher.is_running());

    // 2. Stop is idempotent on unstarted watcher
    watcher.stop();
    STUTTO_ASSERT(!watcher.is_running());

    // 3. Start with non-existent process (polling path exercised)
    watcher.start("nonexistent_test_proc_123456789.exe", cb);
    STUTTO_ASSERT(watcher.is_running());
    std::this_thread::sleep_for(std::chrono::milliseconds(120));
    STUTTO_ASSERT(mock.active_pid == 0);
    STUTTO_ASSERT(mock.waiting);

    // 4. Clean stop
    watcher.stop();
    STUTTO_ASSERT(!watcher.is_running());

    // 5. Repeated stop is idempotent
    watcher.stop();
    STUTTO_ASSERT(!watcher.is_running());

    std::cout << "  -> ProcessWatcher lifecycle and query interface PASSED.\n";
}

static void test_process_watcher_parity() {
    std::cout << "[TEST] Testing ProcessWatcher parity with resolve_process_name_to_pid...\n";

    wchar_t self_path[MAX_PATH];
    DWORD len = GetModuleFileNameW(nullptr, self_path, MAX_PATH);
    STUTTO_ASSERT(len > 0);

    std::string self_full_backslash = stuttometer::utf16_to_utf8(self_path);
    std::string self_full_forward = self_full_backslash;
    std::replace(self_full_forward.begin(), self_full_forward.end(), '\\', '/');

    size_t last_slash = self_full_backslash.find_last_of('\\');
    std::string self_name_exe = (last_slash != std::string::npos) ? self_full_backslash.substr(last_slash + 1) : self_full_backslash;
    std::string self_name_no_exe = self_name_exe;
    if (self_name_no_exe.length() > 4 && _stricmp(self_name_no_exe.c_str() + self_name_no_exe.length() - 4, ".exe") == 0) {
        self_name_no_exe = self_name_no_exe.substr(0, self_name_no_exe.length() - 4);
    }

    std::string self_prefix = (self_name_no_exe.length() > 3) ? self_name_no_exe.substr(0, self_name_no_exe.length() - 2) : self_name_no_exe;
    std::string self_substr = (self_name_no_exe.length() > 4) ? self_name_no_exe.substr(1, self_name_no_exe.length() - 2) : self_name_no_exe;

    std::string self_drive_relative = (self_full_backslash.length() >= 2 && self_full_backslash[1] == ':')
                                          ? self_full_backslash.substr(0, 2) + self_name_exe
                                          : self_name_exe;
    std::string self_long_path = "C:\\" + std::string(220, 'a') + "\\..\\" + self_name_exe;

    std::vector<std::string> test_variants = {
        self_name_exe,
        self_name_no_exe,
        self_full_backslash,
        self_full_forward,
        self_prefix,
        self_substr,
        self_drive_relative,
        self_long_path,
        "stutto_nonexistent_proc_987654321.exe",
        ""
    };

    stuttometer::ProcessWatcher watcher;
    for (size_t i = 0; i < test_variants.size(); ++i) {
        const auto& variant = test_variants[i];
        bool ok = false;
        for (int retry = 0; retry < 2; ++retry) {
            uint32_t expected_pid = stuttometer::resolve_process_name_to_pid(variant);
            watcher.set_target_for_test(variant);
            uint32_t watcher_pid = watcher.find_target_pid_snapshot();
            if (expected_pid == watcher_pid) {
                if (i < 8) {
                    if (expected_pid != 0) {
                        ok = true;
                        break;
                    }
                } else {
                    if (expected_pid == 0) {
                        ok = true;
                        break;
                    }
                }
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
        STUTTO_ASSERT_MSG(ok, ("Parity mismatch for variant: " + variant).c_str());
    }

    std::cout << "  -> ProcessWatcher parity verified across " << test_variants.size() << " target variants.\n";
}

static void test_process_watcher_cadence() {
    std::cout << "[TEST] Testing ProcessWatcher adaptive cadence (50ms waiting vs ~2000ms attached)...\n";

    std::atomic<bool> is_waiting_flag{true};
    stuttometer::WatcherCallbacks cb;
    cb.user_data = &is_waiting_flag;
    cb.is_waiting = [](void* ud) -> bool {
        return static_cast<std::atomic<bool>*>(ud)->load(std::memory_order_relaxed);
    };

    stuttometer::ProcessWatcher watcher;
    watcher.start("stutto_cadence_test_proc_987654321.exe", cb);
    STUTTO_ASSERT(watcher.is_running());
    STUTTO_ASSERT(!watcher.is_exact_match_mode_for_test());

    // Verify set_target_for_test rejects modification while running to prevent data races
    STUTTO_ASSERT(!watcher.set_target_for_test("other.exe"));

    // 1. Waiting mode (~250ms cadence)
    is_waiting_flag.store(true);
    std::this_thread::sleep_for(std::chrono::milliseconds(40));
    uint64_t c0 = watcher.get_poll_count_for_test();
    std::this_thread::sleep_for(std::chrono::milliseconds(650));
    uint64_t c1 = watcher.get_poll_count_for_test();
    uint64_t delta_waiting = c1 - c0;
    STUTTO_ASSERT(delta_waiting >= 1 && delta_waiting <= 6);

    // 2. Attached mode (~2000ms cadence)
    is_waiting_flag.store(false);
    std::this_thread::sleep_for(std::chrono::milliseconds(40));
    uint64_t c2 = watcher.get_poll_count_for_test();
    std::this_thread::sleep_for(std::chrono::milliseconds(250));
    uint64_t c3 = watcher.get_poll_count_for_test();
    uint64_t delta_attached = c3 - c2;
    STUTTO_ASSERT(delta_attached <= 2);

    watcher.stop();
    STUTTO_ASSERT(!watcher.is_running());

    // Verify exact match mode flag
    watcher.start("stutto_cadence_test_proc_987654321.exe", cb, /* exact_match_only= */ true);
    STUTTO_ASSERT(watcher.is_exact_match_mode_for_test());
    watcher.stop();

    std::cout << "  -> ProcessWatcher adaptive cadence verified (waiting delta: " 
              << delta_waiting << ", attached delta: " << delta_attached << ").\n";
}

static void test_process_watcher_zero_allocation() {
    std::cout << "[TEST] Testing ProcessWatcher zero-allocation in find_target_pid_snapshot...\n";

    stuttometer::ProcessWatcher watcher;
    wchar_t self_path[MAX_PATH];
    DWORD len = GetModuleFileNameW(nullptr, self_path, MAX_PATH);
    STUTTO_ASSERT(len > 0);
    std::string self_full = stuttometer::utf16_to_utf8(self_path);
    size_t last_slash = self_full.find_last_of('\\');
    std::string self_name = (last_slash != std::string::npos) ? self_full.substr(last_slash + 1) : "test_cli_args.exe";

    std::string self_name_no_exe = self_name;
    if (self_name_no_exe.length() > 4 && _stricmp(self_name_no_exe.c_str() + self_name_no_exe.length() - 4, ".exe") == 0) {
        self_name_no_exe = self_name_no_exe.substr(0, self_name_no_exe.length() - 4);
    }
    std::string self_prefix = (self_name_no_exe.length() > 3) ? self_name_no_exe.substr(0, self_name_no_exe.length() - 2) : self_name_no_exe;
    std::string self_substr = (self_name_no_exe.length() > 4) ? self_name_no_exe.substr(1, self_name_no_exe.length() - 2) : self_name_no_exe;

    // Warm-up call (page-in code / CRT tables)
    watcher.set_target_for_test(self_name);
    uint32_t warm_pid = watcher.find_target_pid_snapshot();
    STUTTO_ASSERT(warm_pid != 0);

    // 1. Pass 1: Exact match zero-allocation
    watcher.set_target_for_test(self_name);
    g_allocation_detected = false;
    g_disallow_allocations = true;
    uint32_t pid_exact = watcher.find_target_pid_snapshot();
    g_disallow_allocations = false;
    STUTTO_ASSERT(pid_exact == warm_pid);
    STUTTO_ASSERT(!g_allocation_detected);

    // 2. Pass 2: Prefix match zero-allocation
    watcher.set_target_for_test(self_prefix);
    g_allocation_detected = false;
    g_disallow_allocations = true;
    uint32_t pid_prefix = watcher.find_target_pid_snapshot();
    g_disallow_allocations = false;
    STUTTO_ASSERT(pid_prefix != 0);
    STUTTO_ASSERT(!g_allocation_detected);

    // 3. Pass 3: Substring match zero-allocation
    watcher.set_target_for_test(self_substr);
    g_allocation_detected = false;
    g_disallow_allocations = true;
    uint32_t pid_substr = watcher.find_target_pid_snapshot();
    g_disallow_allocations = false;
    STUTTO_ASSERT(pid_substr != 0);
    STUTTO_ASSERT(!g_allocation_detected);

    // 4. Non-existent process (exhaustive full-snapshot scan across all passes)
    watcher.set_target_for_test("stutto_nonexistent_proc_987654321.exe");
    g_allocation_detected = false;
    g_disallow_allocations = true;
    uint32_t pid_none = watcher.find_target_pid_snapshot();
    g_disallow_allocations = false;
    STUTTO_ASSERT(pid_none == 0);
    STUTTO_ASSERT(!g_allocation_detected);

    // 5. Empty target
    watcher.set_target_for_test("");
    g_allocation_detected = false;
    g_disallow_allocations = true;
    uint32_t pid_empty = watcher.find_target_pid_snapshot();
    g_disallow_allocations = false;
    STUTTO_ASSERT(pid_empty == 0);
    STUTTO_ASSERT(!g_allocation_detected);

    std::cout << "  -> ProcessWatcher find_target_pid_snapshot zero dynamic allocation verified across all matching passes and full table scans.\n";
}

struct TempConfigFile {
    std::filesystem::path path;
    std::string str_path;

    explicit TempConfigFile(const std::string& content) {
        static std::atomic<uint64_t> s_counter{0};
        const auto temp_dir = std::filesystem::temp_directory_path();
        const auto filename = "stutto_test_config_" + std::to_string(++s_counter) + "_" +
                              std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) + ".json";
        path = temp_dir / filename;
        str_path = path.string();

        std::ofstream ofs(path);
        STUTTO_ASSERT(ofs.is_open());
        ofs << content;
        ofs.close();
    }

    ~TempConfigFile() {
        std::error_code ec;
        std::filesystem::remove(path, ec);
    }

    const std::string& string() const {
        return str_path;
    }

    const char* c_str() const {
        return str_path.c_str();
    }
};

static void test_config_file_support() {
    std::cout << "[TEST] Testing JSON configuration file support (--config / -c)...\n";

    // 1. File-sourced pacing parameters preservation
    {
        TempConfigFile f(R"({
            "settings_version": 2,
            "spike_multiplier": 3.5,
            "min_spike_delta_ms": 6.0,
            "judder_swing_ratio": 0.45,
            "judder_min_alternations": 8
        })");
        const char* argv[] = { "stuttometer.exe", "-c", f.c_str() };
        CliConfig config;
        std::ostringstream out, err;
        auto res = parse_cli_args(3, argv, config, out, err);
        STUTTO_ASSERT(res == CliParseResult::OK);
        STUTTO_ASSERT(config.spike_multiplier == 3.5);
        STUTTO_ASSERT(config.min_spike_delta_ms == 6.0);
        STUTTO_ASSERT(config.judder_swing_ratio == 0.45);
        STUTTO_ASSERT(config.judder_min_alternations == 8);
    }

    // 2. File-sourced pacing_profile: "custom" -> CUSTOM without error
    {
        TempConfigFile f(R"({
            "settings_version": 2,
            "pacing_profile": "custom"
        })");
        const char* argv[] = { "stuttometer.exe", "-c", f.c_str() };
        CliConfig config;
        std::ostringstream out, err;
        auto res = parse_cli_args(3, argv, config, out, err);
        STUTTO_ASSERT(res == CliParseResult::OK);
        STUTTO_ASSERT(config.pacing_profile == PacingProfile::CUSTOM);
    }

    // 3. Preset preserved as BALANCED when no parameters diverge
    {
        TempConfigFile f(R"({
            "settings_version": 2,
            "detection_preset": "balanced"
        })");
        const char* argv[] = { "stuttometer.exe", "-c", f.string().c_str() };
        CliConfig config;
        std::ostringstream out, err;
        auto res = parse_cli_args(3, argv, config, out, err);
        STUTTO_ASSERT(res == CliParseResult::OK);
        STUTTO_ASSERT(config.preset == DetectionPreset::BALANCED);
        STUTTO_ASSERT(err.str().find("demoting to CUSTOM") == std::string::npos);
    }

    // 4. Divergent judder_min_alternations: 10 -> preset_intact demotion note and demotes to CUSTOM
    {
        TempConfigFile f(R"({
            "settings_version": 2,
            "detection_preset": "balanced",
            "judder_min_alternations": 10
        })");
        const char* argv[] = { "stuttometer.exe", "-c", f.string().c_str() };
        CliConfig config;
        std::ostringstream out, err;
        auto res = parse_cli_args(3, argv, config, out, err);
        STUTTO_ASSERT(res == CliParseResult::OK);
        STUTTO_ASSERT(config.preset == DetectionPreset::CUSTOM);
        STUTTO_ASSERT(err.str().find("[Config] Note: Config file values diverge from preset 'balanced'; demoting to CUSTOM.") != std::string::npos);
    }

    // 5. Out-of-range numerical rejection
    {
        TempConfigFile f(R"({
            "settings_version": 2,
            "window_pre_ms": 10000.0
        })");
        const char* argv[] = { "stuttometer.exe", "-c", f.string().c_str() };
        CliConfig config;
        std::ostringstream out, err;
        auto res = parse_cli_args(3, argv, config, out, err);
        STUTTO_ASSERT(res == CliParseResult::ERROR_USAGE);
        STUTTO_ASSERT(err.str().find("Config value for 'window_pre_ms' (--window-ms) out of range") != std::string::npos);
    }

    // 6. Invalid enum rejection
    {
        TempConfigFile f(R"({
            "settings_version": 2,
            "detection_preset": "typo"
        })");
        const char* argv[] = { "stuttometer.exe", "-c", f.string().c_str() };
        CliConfig config;
        std::ostringstream out, err;
        auto res = parse_cli_args(3, argv, config, out, err);
        STUTTO_ASSERT(res == CliParseResult::ERROR_USAGE);
        STUTTO_ASSERT(err.str().find("Invalid detection preset 'typo'") != std::string::npos);
    }

    // 7. CLI override precedence over config file values
    {
        TempConfigFile f(R"({
            "settings_version": 2,
            "spike_multiplier": 3.5,
            "window_pre_ms": 400.0
        })");
        const char* argv[] = { "stuttometer.exe", "-c", f.string().c_str(), "--spike-multiplier", "5.0" };
        CliConfig config;
        std::ostringstream out, err;
        auto res = parse_cli_args(5, argv, config, out, err);
        STUTTO_ASSERT(res == CliParseResult::OK);
        STUTTO_ASSERT(config.spike_multiplier == 5.0);
        STUTTO_ASSERT(config.window_pre_ms == 400.0);
    }

    // 8. CLI --pacing-profile custom continues to be rejected
    {
        const char* argv[] = { "stuttometer.exe", "--pacing-profile", "custom" };
        CliConfig config;
        std::ostringstream out, err;
        auto res = parse_cli_args(3, argv, config, out, err);
        STUTTO_ASSERT(res == CliParseResult::ERROR_USAGE);
        STUTTO_ASSERT(err.str().find("Invalid --pacing-profile 'custom'") != std::string::npos);
    }

    // 9. --dump-effective-config JSON output
    {
        const char* argv[] = { "stuttometer.exe", "--spike-multiplier", "3.0", "--dump-effective-config" };
        CliConfig config;
        std::ostringstream out, err;
        auto res = parse_cli_args(4, argv, config, out, err);
        STUTTO_ASSERT(res == CliParseResult::EXIT_HANDLED);
        auto j = nlohmann::json::parse(out.str());
        STUTTO_ASSERT(j.is_object());
        STUTTO_ASSERT(j["spike_multiplier"].get<double>() == 3.0);
    }

    // 10. Matching-value spike_multiplier still demotes (presence, not divergence rule)
    {
        TempConfigFile f(R"({
            "settings_version": 2,
            "detection_preset": "balanced",
            "spike_multiplier": 2.0
        })");
        const char* argv[] = { "stuttometer.exe", "-c", f.string().c_str() };
        CliConfig config;
        std::ostringstream out, err;
        auto res = parse_cli_args(3, argv, config, out, err);
        STUTTO_ASSERT(res == CliParseResult::OK);
        STUTTO_ASSERT(config.preset == DetectionPreset::CUSTOM);
        STUTTO_ASSERT(config.spike_multiplier == 2.0);
    }

    // 11. Legacy schema warning (settings_version: 1)
    {
        TempConfigFile f(R"({
            "settings_version": 1,
            "spike_multiplier": 3.5
        })");
        const char* argv[] = { "stuttometer.exe", "-c", f.string().c_str() };
        CliConfig config;
        std::ostringstream out, err;
        auto res = parse_cli_args(3, argv, config, out, err);
        STUTTO_ASSERT(res == CliParseResult::OK);
        STUTTO_ASSERT(config.spike_multiplier == 3.5);
        STUTTO_ASSERT(err.str().find("[Config] Warning: Config file uses legacy schema v1") != std::string::npos);
    }

    // 12. Malformed JSON rejection
    {
        TempConfigFile f(R"({ "settings_version": )");
        const char* argv[] = { "stuttometer.exe", "-c", f.string().c_str() };
        CliConfig config;
        std::ostringstream out, err;
        auto res = parse_cli_args(3, argv, config, out, err);
        STUTTO_ASSERT(res == CliParseResult::ERROR_USAGE);
        STUTTO_ASSERT(err.str().find("Failed to parse config JSON") != std::string::npos);
    }

    // 13. Missing config file rejection
    {
        const char* argv[] = { "stuttometer.exe", "-c", "./nonexistent_path_xyz_123456.json" };
        CliConfig config;
        std::ostringstream out, err;
        auto res = parse_cli_args(3, argv, config, out, err);
        STUTTO_ASSERT(res == CliParseResult::ERROR_USAGE);
        STUTTO_ASSERT(err.str().find("File does not exist") != std::string::npos);
    }

    // 14. --config + --dump-effective-config combined round-trip
    {
        TempConfigFile f(R"({
            "settings_version": 2,
            "spike_multiplier": 3.5,
            "window_pre_ms": 400.0
        })");
        const char* argv[] = { "stuttometer.exe", "-c", f.string().c_str(), "--dump-effective-config" };
        CliConfig config;
        std::ostringstream out, err;
        auto res = parse_cli_args(4, argv, config, out, err);
        STUTTO_ASSERT(res == CliParseResult::EXIT_HANDLED);
        auto j = nlohmann::json::parse(out.str());
        STUTTO_ASSERT(j.is_object());
        STUTTO_ASSERT(j["spike_multiplier"].get<double>() == 3.5);
        STUTTO_ASSERT(j["window_pre_ms"].get<double>() == 400.0);
        STUTTO_ASSERT(j["enable_transition_salience"].get<bool>() == false);
    }

    // 15. --transition-salience / --no-transition-salience + config overlay
    {
        TempConfigFile f(R"({ "enable_transition_salience": true })");
        const char* argv_cfg[] = { "stuttometer.exe", "-c", f.string().c_str() };
        CliConfig cfg1;
        std::ostringstream out1, err1;
        STUTTO_ASSERT(parse_cli_args(3, argv_cfg, cfg1, out1, err1) == CliParseResult::OK);
        STUTTO_ASSERT(cfg1.enable_transition_salience == true);

        const char* argv_ovr[] = { "stuttometer.exe", "-c", f.string().c_str(), "--no-transition-salience" };
        CliConfig cfg2;
        std::ostringstream out2, err2;
        STUTTO_ASSERT(parse_cli_args(4, argv_ovr, cfg2, out2, err2) == CliParseResult::OK);
        STUTTO_ASSERT(cfg2.enable_transition_salience == false);
    }

    std::cout << "  -> All 15 configuration file support cases passed.\n";
}

static void test_cli_config_precedence_and_manual_regressions() {
    std::cout << "[TEST] Testing CLI > config precedence, present_threshold_manual, and judder_min_alternations bounds...\n";
    using namespace stuttometer;

    const auto tmp_dir = std::filesystem::temp_directory_path() / "stuttometer_test_cli_reg";
    std::error_code ec;
    std::filesystem::create_directories(tmp_dir, ec);

    // 1. CLI --high-refresh must beat config-file pacing_profile (both named and "custom")
    {
        const auto f = tmp_dir / "hr_vs_file.json";
        std::ofstream(f) << R"({"pacing_profile": "conservative"})";
        const std::string path_s = f.string();
        const char* argv[] = { "stuttometer.exe", "-c", path_s.c_str(), "--high-refresh" };
        CliConfig cfg{};
        std::ostringstream out, err;
        STUTTO_ASSERT(parse_cli_args(4, argv, cfg, out, err) == CliParseResult::OK);
        STUTTO_ASSERT(cfg.pacing_profile == PacingProfile::HIGH_REFRESH);
        STUTTO_ASSERT(err.str().find("--pacing-profile took precedence over --high-refresh") == std::string::npos);
    }
    {
        const auto f = tmp_dir / "hr_vs_custom.json";
        std::ofstream(f) << R"({"pacing_profile": "custom"})";
        const std::string path_s = f.string();
        const char* argv[] = { "stuttometer.exe", "-c", path_s.c_str(), "--high-refresh" };
        CliConfig cfg{};
        std::ostringstream out, err;
        STUTTO_ASSERT(parse_cli_args(4, argv, cfg, out, err) == CliParseResult::OK);
        STUTTO_ASSERT(cfg.pacing_profile == PacingProfile::HIGH_REFRESH);
    }

    // 2. CLI --preset competitive beats config-file Balanced pacing fields
    {
        const auto f = tmp_dir / "preset_vs_file.json";
        std::ofstream(f) << R"({
            "detection_preset": "balanced",
            "pacing_profile": "conservative",
            "spike_multiplier": 3.5,
            "min_spike_delta_ms": 6.0,
            "judder_min_alternations": 9
        })";
        const std::string path_s = f.string();
        const char* argv[] = { "stuttometer.exe", "-c", path_s.c_str(), "--preset", "competitive" };
        CliConfig cfg{};
        std::ostringstream out, err;
        STUTTO_ASSERT(parse_cli_args(5, argv, cfg, out, err) == CliParseResult::OK);
        STUTTO_ASSERT(cfg.preset == DetectionPreset::COMPETITIVE);
        STUTTO_ASSERT(cfg.pacing_profile == PacingProfile::AUTO_ADAPTIVE);
        STUTTO_ASSERT(cfg.judder_min_alternations == 3);
        STUTTO_ASSERT(err.str().find("overrides config-file pacing fields") != std::string::npos);
    }

    // 3. present_threshold_manual: false + numeric min_fps_threshold stays false
    {
        const auto f = tmp_dir / "manual_false_with_fps.json";
        std::ofstream(f) << R"({"present_threshold_manual": false, "min_fps_threshold": 60.0})";
        const std::string path_s = f.string();
        const char* argv[] = { "stuttometer.exe", "-c", path_s.c_str() };
        CliConfig cfg{};
        std::ostringstream out, err;
        STUTTO_ASSERT(parse_cli_args(3, argv, cfg, out, err) == CliParseResult::OK);
        STUTTO_ASSERT(cfg.present_threshold_manual == false);
    }

    // 4. present_threshold_manual: true + null min_fps_threshold resets to false with warning
    {
        const auto f = tmp_dir / "manual_true_null_fps.json";
        std::ofstream(f) << R"({"present_threshold_manual": true, "min_fps_threshold": null})";
        const std::string path_s = f.string();
        const char* argv[] = { "stuttometer.exe", "-c", path_s.c_str() };
        CliConfig cfg{};
        std::ostringstream out, err;
        STUTTO_ASSERT(parse_cli_args(3, argv, cfg, out, err) == CliParseResult::OK);
        STUTTO_ASSERT(cfg.present_threshold_manual == false);
        STUTTO_ASSERT(err.str().find("present_threshold_manual=true without a valid min_fps_threshold") != std::string::npos);
    }

    // 5. Negative judder_min_alternations in JSON is rejected cleanly (no uint32_t wrap)
    {
        const auto f = tmp_dir / "neg_judder_alt.json";
        std::ofstream(f) << R"({"judder_min_alternations": -1})";
        const std::string path_s = f.string();
        const char* argv[] = { "stuttometer.exe", "-c", path_s.c_str() };
        CliConfig cfg{};
        std::ostringstream out, err;
        STUTTO_ASSERT(parse_cli_args(3, argv, cfg, out, err) == CliParseResult::ERROR_USAGE);
    }

    std::filesystem::remove_all(tmp_dir, ec);
    std::cout << "  -> CLI config precedence & manual-flag regressions PASSED.\n";
}

static void test_cli_balanced_defaults_and_custom_preset_seeding() {
    std::cout << "[TEST] Testing CliConfig BALANCED defaults and --preset custom seeding...\n";
    stuttometer::CliConfig raw_defaults{};
    STUTTO_ASSERT(std::abs(raw_defaults.judder_swing_ratio - 0.50) < 1e-9);
    STUTTO_ASSERT(raw_defaults.min_report_severity == stuttometer::ReportSeverity::WARNING);
    STUTTO_ASSERT(raw_defaults.judder_min_alternations == 5);
    STUTTO_ASSERT(raw_defaults.dwm_min_missed_vblanks == 2);
    STUTTO_ASSERT(raw_defaults.kernel_frame_stall_min_missed_vblanks == 2);

    const char* argv[] = { "stuttometer.exe", "--preset", "custom" };
    stuttometer::CliConfig cfg{};
    std::ostringstream out, err;
    STUTTO_ASSERT(stuttometer::parse_cli_args(3, argv, cfg, out, err) == stuttometer::CliParseResult::OK);
    STUTTO_ASSERT(cfg.preset == stuttometer::DetectionPreset::CUSTOM);
    STUTTO_ASSERT(cfg.min_report_severity == stuttometer::ReportSeverity::WARNING);
    STUTTO_ASSERT(std::abs(cfg.judder_swing_ratio - 0.50) < 1e-9);
    STUTTO_ASSERT(cfg.judder_min_alternations == 5);
    STUTTO_ASSERT(cfg.dwm_min_missed_vblanks == 2);
    STUTTO_ASSERT(cfg.kernel_frame_stall_min_missed_vblanks == 2);

    std::cout << "  -> CliConfig BALANCED defaults & --preset custom seeding PASSED.\n";
}

static void test_process_watcher_reconciliation_and_fast_switch() {
    std::cout << "[TEST] Testing ProcessWatcher reconciliation, ETW-won notifications & Case 2c/3a (C4-2)...\n";

    auto wait_for_polls = [](const stuttometer::ProcessWatcher& w, uint64_t target_polls) {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(4);
        while (w.get_poll_count_for_test() < target_polls && std::chrono::steady_clock::now() < deadline) {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        STUTTO_ASSERT(w.get_poll_count_for_test() >= target_polls);
    };

    // Subtest 1: Top-of-loop reconciliation (11111 -> 22222 -> 0) routed through idempotent try_attach/try_detach
    {
        struct MockState {
            std::atomic<uint32_t> active_pid{11111};
            std::mutex mtx;
            std::vector<std::string> log;
        } mock;

        stuttometer::WatcherCallbacks cb{};
        cb.user_data = &mock;
        cb.is_waiting = [](void*) -> bool { return true; }; // keep 250ms cadence
        cb.get_active_pid = [](void* ud) -> uint32_t {
            return static_cast<MockState*>(ud)->active_pid.load(std::memory_order_acquire);
        };
        cb.try_attach = [](uint32_t pid, void* ud) -> bool {
            return static_cast<MockState*>(ud)->active_pid.load(std::memory_order_acquire) == pid;
        };
        cb.try_detach = [](uint32_t pid, void* ud) -> bool {
            // Return true only when engine already transitioned away from pid (ETW-won detach/switch)
            return static_cast<MockState*>(ud)->active_pid.load(std::memory_order_acquire) != pid;
        };
        cb.on_attach_success = [](uint32_t pid, std::string_view, void* ud) {
            auto* m = static_cast<MockState*>(ud);
            std::lock_guard<std::mutex> lk(m->mtx);
            m->log.push_back("ATTACH:" + std::to_string(pid));
        };
        cb.on_detach_success = [](uint32_t pid, std::string_view, void* ud) {
            auto* m = static_cast<MockState*>(ud);
            std::lock_guard<std::mutex> lk(m->mtx);
            m->log.push_back("DETACH:" + std::to_string(pid));
        };

        stuttometer::ProcessWatcher watcher;
        watcher.start("stutto_reconcile_none_999.exe", cb);
        wait_for_polls(watcher, 1);
        STUTTO_ASSERT(watcher.attached_pid_for_test() == 11111);

        const uint64_t p1 = watcher.get_poll_count_for_test();
        mock.active_pid.store(22222, std::memory_order_release);
        wait_for_polls(watcher, p1 + 2);
        STUTTO_ASSERT(watcher.attached_pid_for_test() == 22222);

        const uint64_t p2 = watcher.get_poll_count_for_test();
        mock.active_pid.store(0, std::memory_order_release);
        wait_for_polls(watcher, p2 + 2);
        STUTTO_ASSERT(watcher.attached_pid_for_test() == 0);

        watcher.stop();

        std::lock_guard<std::mutex> lk(mock.mtx);
        STUTTO_ASSERT(mock.log.size() == 4);
        STUTTO_ASSERT(mock.log[0] == "ATTACH:11111");
        STUTTO_ASSERT(mock.log[1] == "DETACH:11111");
        STUTTO_ASSERT(mock.log[2] == "ATTACH:22222");
        STUTTO_ASSERT(mock.log[3] == "DETACH:22222");
    }

    // Subtest 2 (Case 2c): Concurrent ETW switch when try_detach(old) returns false
    {
        wchar_t exe_path[MAX_PATH]{};
        STUTTO_ASSERT(GetModuleFileNameW(nullptr, exe_path, MAX_PATH) > 0);
        const std::string self_exe = stuttometer::utf16_to_utf8(std::filesystem::path(exe_path).filename().wstring());
        const uint32_t self_pid = GetCurrentProcessId();

        struct MockState {
            std::atomic<uint32_t> active_pid{999999};
            uint32_t self_pid{0};
            std::mutex mtx;
            std::vector<std::string> log;
        } mock;
        mock.self_pid = self_pid;

        stuttometer::WatcherCallbacks cb{};
        cb.user_data = &mock;
        cb.is_waiting = [](void*) -> bool { return true; };
        cb.get_active_pid = [](void* ud) -> uint32_t {
            return static_cast<MockState*>(ud)->active_pid.load(std::memory_order_acquire);
        };
        cb.try_attach = [](uint32_t pid, void* ud) -> bool {
            return static_cast<MockState*>(ud)->active_pid.load(std::memory_order_acquire) == pid;
        };
        cb.try_detach = [](uint32_t pid, void* ud) -> bool {
            auto* m = static_cast<MockState*>(ud);
            // First call simulates ETW concurrently switching engine to self_pid before try_detach completes;
            // subsequent reconciliation call sees engine already switched away from old pid and succeeds.
            return m->active_pid.exchange(m->self_pid, std::memory_order_acq_rel) != pid
                ? true
                : false;
        };
        cb.on_attach_success = [](uint32_t pid, std::string_view, void* ud) {
            auto* m = static_cast<MockState*>(ud);
            std::lock_guard<std::mutex> lk(m->mtx);
            m->log.push_back("ATTACH:" + std::to_string(pid));
        };
        cb.on_detach_success = [](uint32_t pid, std::string_view, void* ud) {
            auto* m = static_cast<MockState*>(ud);
            std::lock_guard<std::mutex> lk(m->mtx);
            m->log.push_back("DETACH:" + std::to_string(pid));
        };

        stuttometer::ProcessWatcher watcher;
        watcher.start(self_exe, cb);
        wait_for_polls(watcher, 3);
        STUTTO_ASSERT(watcher.attached_pid_for_test() == self_pid);
        watcher.stop();

        std::lock_guard<std::mutex> lk(mock.mtx);
        bool saw_detach_old = false;
        bool saw_attach_self = false;
        for (const auto& s : mock.log) {
            if (s == "DETACH:999999") saw_detach_old = true;
            if (s == "ATTACH:" + std::to_string(self_pid)) saw_attach_self = true;
        }
        STUTTO_ASSERT(saw_detach_old);
        STUTTO_ASSERT(saw_attach_self);
    }

    // Subtest 3 (Case 3a): found_pid == 0 and try_detach returns false after ETW already detached
    {
        struct MockState {
            std::atomic<uint32_t> active_pid{33333};
            std::mutex mtx;
            std::vector<std::string> log;
        } mock;

        stuttometer::WatcherCallbacks cb{};
        cb.user_data = &mock;
        cb.is_waiting = [](void*) -> bool { return true; };
        cb.get_active_pid = [](void* ud) -> uint32_t {
            return static_cast<MockState*>(ud)->active_pid.load(std::memory_order_acquire);
        };
        cb.try_attach = [](uint32_t pid, void* ud) -> bool {
            return static_cast<MockState*>(ud)->active_pid.load(std::memory_order_acquire) == pid;
        };
        cb.try_detach = [](uint32_t, void* ud) -> bool {
            // First call simulates concurrent ETW detach racing Case 3a;
            // subsequent reconciliation call sees engine_pid == 0 and succeeds idempotently.
            return static_cast<MockState*>(ud)->active_pid.exchange(0, std::memory_order_acq_rel) == 0;
        };
        cb.on_detach_success = [](uint32_t pid, std::string_view, void* ud) {
            auto* m = static_cast<MockState*>(ud);
            std::lock_guard<std::mutex> lk(m->mtx);
            m->log.push_back("DETACH:" + std::to_string(pid));
        };

        stuttometer::ProcessWatcher watcher;
        watcher.start("stutto_reconcile_case3a_999.exe", cb);
        wait_for_polls(watcher, 3);
        STUTTO_ASSERT(watcher.attached_pid_for_test() == 0);
        watcher.stop();

        std::lock_guard<std::mutex> lk(mock.mtx);
        STUTTO_ASSERT(std::find(mock.log.begin(), mock.log.end(), "DETACH:33333") != mock.log.end());
    }

    std::cout << "  -> ProcessWatcher reconciliation & fast switch (C4-2) PASSED.\n";
}

static void test_non_finite_double_cli_rejection() {
    std::cout << "[TEST] Testing non-finite (NaN/Inf) rejection across all 8 double CLI flags (C4-5)...\n";
    const char* flags[8] = {
        "--window-ms",
        "--post-trigger-ms",
        "--cooldown-ms",
        "--present-threshold-ms",
        "--spike-multiplier",
        "--min-spike-delta-ms",
        "--judder-swing-ratio",
        "--smi-threshold-ms"
    };
    const char* bad_vals[5] = {"nan", "NaN", "-nan", "inf", "-inf"};

    for (const char* flag : flags) {
        for (const char* val : bad_vals) {
            const char* argv[] = {"stuttometer.exe", flag, val};
            stuttometer::CliConfig cfg{};
            std::ostringstream out, err;
            const auto res = stuttometer::parse_cli_args(3, argv, cfg, out, err);
            STUTTO_ASSERT(res == stuttometer::CliParseResult::ERROR_USAGE);
            STUTTO_ASSERT(err.str().find("not in finite range") != std::string::npos);
        }
    }
    std::cout << "  -> Non-finite double CLI rejection (C4-5) PASSED.\n";
}

static void test_gui_settings_json_config_interop() {
    std::cout << "[TEST] Testing GUI settings.json --config interop & CLI pacing precedence (C4-6)...\n";
    const auto tmp_dir = std::filesystem::temp_directory_path() / "stuttometer_test_c4_6_interop";
    std::error_code ec;
    std::filesystem::remove_all(tmp_dir, ec);
    std::filesystem::create_directories(tmp_dir, ec);

    auto write_json = [&](const std::string& name, const std::string& body) {
        const auto p = tmp_dir / name;
        std::ofstream ofs(p);
        ofs << body;
        return p.string();
    };

    // 1. Round-trip all 4 named presets from serialize_gui_settings_to_json
    const stuttometer::DetectionPreset presets[4] = {
        stuttometer::DetectionPreset::BALANCED,
        stuttometer::DetectionPreset::COMPETITIVE,
        stuttometer::DetectionPreset::CONSERVATIVE,
        stuttometer::DetectionPreset::FORENSIC
    };
    for (auto p : presets) {
        stuttometer::TriggerConfig trig_dummy{};
        stuttometer::GuiConfig gc{};
        stuttometer::apply_detection_preset(p, trig_dummy, gc);
        const auto j = stuttometer::serialize_gui_settings_to_json(gc, 0, 0, false, false);
        const std::string path_s = write_json(std::string(stuttometer::detection_preset_to_string(p)) + ".json", j.dump(2));

        const char* argv[] = {"stuttometer.exe", "-c", path_s.c_str()};
        stuttometer::CliConfig cfg{};
        std::ostringstream out, err;
        STUTTO_ASSERT(stuttometer::parse_cli_args(3, argv, cfg, out, err) == stuttometer::CliParseResult::OK);
        STUTTO_ASSERT(cfg.preset == p);
        STUTTO_ASSERT(cfg.pacing_profile == gc.pacing_profile);
        STUTTO_ASSERT(err.str().find("demoting to CUSTOM") == std::string::npos);
        STUTTO_ASSERT(err.str().find("operating in CUSTOM profile") == std::string::npos);
    }

    // 2. Divergent file spike/delta with named pacing_profile demotes to CUSTOM
    {
        const std::string path_s = write_json("divergent.json",
            R"({"detection_preset":"balanced","pacing_profile":"auto_adaptive","spike_multiplier":2.5,"min_spike_delta_ms":4.0})");
        const char* argv[] = {"stuttometer.exe", "-c", path_s.c_str()};
        stuttometer::CliConfig cfg{};
        std::ostringstream out, err;
        STUTTO_ASSERT(stuttometer::parse_cli_args(3, argv, cfg, out, err) == stuttometer::CliParseResult::OK);
        STUTTO_ASSERT(cfg.pacing_profile == stuttometer::PacingProfile::CUSTOM);
        STUTTO_ASSERT(cfg.preset == stuttometer::DetectionPreset::CUSTOM);
        STUTTO_ASSERT(err.str().find("operating in CUSTOM profile") != std::string::npos);
    }

    // 3. CLI --high-refresh and --pacing-profile auto beat CONSERVATIVE GUI settings.json spike/delta
    {
        stuttometer::TriggerConfig trig_dummy{};
        stuttometer::GuiConfig gc{};
        stuttometer::apply_detection_preset(stuttometer::DetectionPreset::CONSERVATIVE, trig_dummy, gc);
        const std::string path_s = write_json("conservative_gui.json",
            stuttometer::serialize_gui_settings_to_json(gc, 0, 0, false, false).dump(2));

        {
            const char* argv[] = {"stuttometer.exe", "-c", path_s.c_str(), "--high-refresh"};
            stuttometer::CliConfig cfg{};
            std::ostringstream out, err;
            STUTTO_ASSERT(stuttometer::parse_cli_args(4, argv, cfg, out, err) == stuttometer::CliParseResult::OK);
            STUTTO_ASSERT(cfg.pacing_profile == stuttometer::PacingProfile::HIGH_REFRESH);
            STUTTO_ASSERT(std::abs(cfg.spike_multiplier - stuttometer::HIGH_REFRESH_SPIKE_MULTIPLIER) < 1e-9);
            STUTTO_ASSERT(std::abs(cfg.min_spike_delta_ms - stuttometer::HIGH_REFRESH_MIN_DELTA_MS) < 1e-9);
        }
        {
            const char* argv[] = {"stuttometer.exe", "-c", path_s.c_str(), "--pacing-profile", "auto"};
            stuttometer::CliConfig cfg{};
            std::ostringstream out, err;
            STUTTO_ASSERT(stuttometer::parse_cli_args(5, argv, cfg, out, err) == stuttometer::CliParseResult::OK);
            STUTTO_ASSERT(cfg.pacing_profile == stuttometer::PacingProfile::AUTO_ADAPTIVE);
            STUTTO_ASSERT(std::abs(cfg.spike_multiplier - stuttometer::DEFAULT_SPIKE_MULTIPLIER) < 1e-9);
            STUTTO_ASSERT(std::abs(cfg.min_spike_delta_ms - stuttometer::DEFAULT_MIN_SPIKE_DELTA_MS) < 1e-9);
        }
        // 4. Explicit CLI --spike-multiplier still demotes to CUSTOM
        {
            const char* argv[] = {"stuttometer.exe", "-c", path_s.c_str(), "--high-refresh", "--spike-multiplier", "3.2"};
            stuttometer::CliConfig cfg{};
            std::ostringstream out, err;
            STUTTO_ASSERT(stuttometer::parse_cli_args(6, argv, cfg, out, err) == stuttometer::CliParseResult::OK);
            STUTTO_ASSERT(cfg.pacing_profile == stuttometer::PacingProfile::CUSTOM);
            STUTTO_ASSERT(std::abs(cfg.spike_multiplier - 3.2) < 1e-9);
        }
    }

    std::filesystem::remove_all(tmp_dir, ec);
    std::cout << "  -> GUI settings.json --config interop (C4-6) PASSED.\n";
}

static void test_utf8_config_path_and_dump_effective_config() {
    std::cout << "[TEST] Testing UTF-8 --config paths & --dump-effective-config replacement (C4-7)...\n";
    const auto tmp_dir = std::filesystem::temp_directory_path() / L"stuttometer_test_c4_7_caf\u00E9_\u65E5\u672C\u8A9E";
    std::error_code ec;
    std::filesystem::remove_all(tmp_dir, ec);
    std::filesystem::create_directories(tmp_dir, ec);

    const std::filesystem::path utf8_file_w = tmp_dir / L"cfg_\u00E9_\u65E5.json";
    const std::string utf8_file_str = stuttometer::utf16_to_utf8(utf8_file_w.wstring());
    const std::string utf8_dir_str = stuttometer::utf16_to_utf8(tmp_dir.wstring());

    {
        std::ofstream ofs(utf8_file_w, std::ios::binary);
        ofs << "{\"target_process_name\":\"\xE3\x82\xB2\xE3\x83\xBC\xE3\x83\xA0.exe\",\"window_pre_ms\":300.0}";
    }

    // 1. Valid non-ASCII UTF-8 --config path + --dump-effective-config
    {
        const char* argv[] = {"stuttometer.exe", "-c", utf8_file_str.c_str(), "--dump-effective-config"};
        stuttometer::CliConfig cfg{};
        std::ostringstream out, err;
        STUTTO_ASSERT(stuttometer::parse_cli_args(4, argv, cfg, out, err) == stuttometer::CliParseResult::EXIT_HANDLED);
        const auto j = nlohmann::json::parse(out.str());
        STUTTO_ASSERT(j["target_process_name"] == "\xE3\x82\xB2\xE3\x83\xBC\xE3\x83\xA0.exe");
        STUTTO_ASSERT(std::abs(j["window_pre_ms"].get<double>() - 300.0) < 1e-6);
    }

    // 2. Existing non-ASCII directory passed to -c is rejected
    {
        const char* argv[] = {"stuttometer.exe", "-c", utf8_dir_str.c_str()};
        stuttometer::CliConfig cfg{};
        std::ostringstream out, err;
        STUTTO_ASSERT(stuttometer::parse_cli_args(3, argv, cfg, out, err) == stuttometer::CliParseResult::ERROR_USAGE);
        STUTTO_ASSERT(err.str().find("File is actually a directory") != std::string::npos);
    }

    // 3. Malformed UTF-8 bytes in --target-process + --dump-effective-config do not throw
    {
        const std::string bad_proc = std::string("Bad\xFF\xFE.exe");
        const char* argv[] = {"stuttometer.exe", "--target-process", bad_proc.c_str(), "--dump-effective-config"};
        stuttometer::CliConfig cfg{};
        std::ostringstream out, err;
        STUTTO_ASSERT(stuttometer::parse_cli_args(4, argv, cfg, out, err) == stuttometer::CliParseResult::EXIT_HANDLED);
        const auto j = nlohmann::json::parse(out.str());
        STUTTO_ASSERT(j["target_process_name"].get<std::string>().find("\xEF\xBF\xBD") != std::string::npos);
    }

    std::filesystem::remove_all(tmp_dir, ec);
    std::cout << "  -> UTF-8 --config path & --dump-effective-config (C4-7) PASSED.\n";
}

static void test_config_u32_overflow_and_negative_rejection() {
    std::cout << "[TEST] Testing 10 uint32_t JSON config keys overflow & negative rejection (C4-8)...\n";
    const auto tmp_dir = std::filesystem::temp_directory_path() / "stuttometer_test_c4_8_u32";
    std::error_code ec;
    std::filesystem::remove_all(tmp_dir, ec);
    std::filesystem::create_directories(tmp_dir, ec);

    const char* keys[10] = {
        "buffer_slots",
        "dpc_threshold_us",
        "isr_threshold_us",
        "disk_threshold_ms",
        "cswitch_preempt_ms",
        "d3d12_pso_threshold_ms",
        "vram_demoted_threshold_mb",
        "mem_alloc_threshold_mb",
        "mem_trim_threshold_mb",
        "mem_physical_latency_us"
    };

    auto run_json = [&](const std::string& json_body, std::ostringstream& err) {
        const auto p = tmp_dir / "u32.json";
        {
            std::ofstream ofs(p);
            ofs << json_body;
        }
        const std::string path_s = p.string();
        const char* argv[] = {"stuttometer.exe", "-c", path_s.c_str()};
        stuttometer::CliConfig cfg{};
        std::ostringstream out;
        return stuttometer::parse_cli_args(3, argv, cfg, out, err);
    };

    for (const char* key : keys) {
        {
            std::ostringstream err;
            STUTTO_ASSERT(run_json(std::string("{\"") + key + "\":-1}", err) == stuttometer::CliParseResult::ERROR_USAGE);
            STUTTO_ASSERT(err.str().find(key) != std::string::npos);
            STUTTO_ASSERT(err.str().find("must be non-negative uint32_t") != std::string::npos);
        }
        for (const char* big_val : {"4294967296", "4294968296"}) {
            std::ostringstream err;
            STUTTO_ASSERT(run_json(std::string("{\"") + key + "\":" + big_val + "}", err) == stuttometer::CliParseResult::ERROR_USAGE);
            STUTTO_ASSERT(err.str().find(key) != std::string::npos);
            STUTTO_ASSERT(err.str().find("exceeds uint32_t max") != std::string::npos);
        }
    }

    // CLI override bypasses invalid file field
    {
        const auto p = tmp_dir / "override.json";
        {
            std::ofstream ofs(p);
            ofs << R"({"dpc_threshold_us":4294968296})";
        }
        const std::string path_s = p.string();
        const char* argv[] = {"stuttometer.exe", "-c", path_s.c_str(), "--dpc-threshold-us", "1500"};
        stuttometer::CliConfig cfg{};
        std::ostringstream out, err;
        STUTTO_ASSERT(stuttometer::parse_cli_args(5, argv, cfg, out, err) == stuttometer::CliParseResult::OK);
        STUTTO_ASSERT(cfg.dpc_threshold_us == 1500);
    }

    std::filesystem::remove_all(tmp_dir, ec);
    std::cout << "  -> uint32_t JSON config overflow & negative rejection (C4-8) PASSED.\n";
}

static void test_cli_non_admin_does_not_truncate_or_create_dirs() {
    std::cout << "[TEST] Testing non-admin CLI exits before creating dirs or truncating --dump-events (C4-10)...\n";

    wchar_t self_path[MAX_PATH]{};
    STUTTO_ASSERT(GetModuleFileNameW(nullptr, self_path, MAX_PATH) > 0);
    const std::filesystem::path cli_exe = std::filesystem::path(self_path).parent_path() / L"stuttometer.exe";
    STUTTO_ASSERT(std::filesystem::exists(cli_exe));

    const auto tmp_dir = std::filesystem::temp_directory_path() / "stuttometer_test_c4_10_nonadmin";
    std::error_code ec;
    std::filesystem::remove_all(tmp_dir, ec);
    std::filesystem::create_directories(tmp_dir, ec);

    const auto sentinel = tmp_dir / "keep_me.ndjson";
    {
        std::ofstream ofs(sentinel, std::ios::binary);
        ofs << "KEEP_ME";
    }
    const auto nonexistent_out = tmp_dir / "should_not_be_created";

    std::wstring cmd = L"\"" + cli_exe.wstring() + L"\" --output-dir \"" + nonexistent_out.wstring()
                     + L"\" --dump-events \"" + sentinel.wstring() + L"\"";
    const auto child_err_log = tmp_dir / "child_stderr.log";
    SECURITY_ATTRIBUTES sa{};
    sa.nLength = sizeof(sa);
    sa.bInheritHandle = TRUE;
    HANDLE nul_in = CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    HANDLE err_out = CreateFileW(child_err_log.c_str(), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);

    STARTUPINFOW si{};
    si.cb = sizeof(si);
    BOOL inherit_handles = FALSE;
    if (nul_in != INVALID_HANDLE_VALUE && err_out != INVALID_HANDLE_VALUE) {
        si.dwFlags = STARTF_USESTDHANDLES;
        si.hStdInput = nul_in;
        si.hStdOutput = err_out;
        si.hStdError = err_out;
        inherit_handles = TRUE;
    }
    PROCESS_INFORMATION pi{};
    BOOL restricted_is_admin = FALSE;
    bool used_restricted = false;

    if (stuttometer::is_running_as_admin()) {
        used_restricted = true;
        // Elevated runner (e.g. GitHub Actions): spawn with a restricted token disabling BUILTIN\Administrators
        HANDLE proc_token = nullptr;
        STUTTO_ASSERT(OpenProcessToken(GetCurrentProcess(), TOKEN_DUPLICATE | TOKEN_QUERY | TOKEN_ASSIGN_PRIMARY, &proc_token));
        PSID admin_sid = nullptr;
        SID_IDENTIFIER_AUTHORITY nt_auth = SECURITY_NT_AUTHORITY;
        STUTTO_ASSERT(AllocateAndInitializeSid(
            &nt_auth, 2, SECURITY_BUILTIN_DOMAIN_RID, DOMAIN_ALIAS_RID_ADMINS,
            0, 0, 0, 0, 0, 0, &admin_sid));
        SID_AND_ATTRIBUTES disable_sids[1]{};
        disable_sids[0].Sid = admin_sid;
        HANDLE restricted_token = nullptr;
        const BOOL tok_ok = CreateRestrictedToken(
            proc_token, DISABLE_MAX_PRIVILEGE, 1, disable_sids, 0, nullptr, 0, nullptr, &restricted_token);
        CloseHandle(proc_token);
        STUTTO_ASSERT(tok_ok && restricted_token != nullptr);

        HANDLE imp_token = nullptr;
        if (DuplicateToken(restricted_token, SecurityIdentification, &imp_token)) {
            CheckTokenMembership(imp_token, admin_sid, &restricted_is_admin);
            CloseHandle(imp_token);
        }
        FreeSid(admin_sid);

        // Use DETACHED_PROCESS so Windows does not attempt to spawn conhost.exe under the restricted token
        // in a headless CI session.
        const BOOL spawn_ok = CreateProcessAsUserW(
            restricted_token,
            nullptr,
            cmd.data(),
            nullptr,
            nullptr,
            inherit_handles,
            DETACHED_PROCESS,
            nullptr,
            nullptr,
            &si,
            &pi);
        CloseHandle(restricted_token);
        if (!spawn_ok) {
            if (nul_in != INVALID_HANDLE_VALUE) CloseHandle(nul_in);
            if (err_out != INVALID_HANDLE_VALUE) CloseHandle(err_out);
        }
        STUTTO_ASSERT(spawn_ok);
    } else {
        const BOOL spawn_ok = CreateProcessW(
            nullptr,
            cmd.data(),
            nullptr,
            nullptr,
            inherit_handles,
            DETACHED_PROCESS,
            nullptr,
            nullptr,
            &si,
            &pi
        );
        if (!spawn_ok) {
            if (nul_in != INVALID_HANDLE_VALUE) CloseHandle(nul_in);
            if (err_out != INVALID_HANDLE_VALUE) CloseHandle(err_out);
        }
        STUTTO_ASSERT(spawn_ok);
    }
    if (nul_in != INVALID_HANDLE_VALUE) CloseHandle(nul_in);
    if (err_out != INVALID_HANDLE_VALUE) CloseHandle(err_out);

    const DWORD wait_rc = WaitForSingleObject(pi.hProcess, 15000);
    if (wait_rc != WAIT_OBJECT_0) {
        TerminateProcess(pi.hProcess, 99);
        WaitForSingleObject(pi.hProcess, 2000);
        std::string cur_sentinel;
        {
            std::ifstream ifs(sentinel, std::ios::binary);
            cur_sentinel.assign((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
        }
        std::string child_log;
        {
            std::ifstream ifs(child_err_log, std::ios::binary);
            child_log.assign((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
        }
        std::cerr << "  [DEBUG] WaitForSingleObject returned " << wait_rc
                  << " (GLE=" << GetLastError() << ")"
                  << " used_restricted=" << used_restricted
                  << " restricted_is_admin=" << restricted_is_admin
                  << " out_dir_exists=" << std::filesystem::exists(nonexistent_out)
                  << " sentinel_len=" << cur_sentinel.size()
                  << " child_log_len=" << child_log.size()
                  << "\n";
        if (!child_log.empty()) {
            std::cerr << "  [CHILD_LOG] " << child_log << "\n";
        }
    }
    DWORD exit_code = 0;
    STUTTO_ASSERT(wait_rc == WAIT_OBJECT_0);
    STUTTO_ASSERT(GetExitCodeProcess(pi.hProcess, &exit_code));
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);

    STUTTO_ASSERT(exit_code == 1);
    STUTTO_ASSERT(!std::filesystem::exists(nonexistent_out));
    {
        std::ifstream ifs(sentinel, std::ios::binary);
        std::string content((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
        STUTTO_ASSERT(content == "KEEP_ME");
    }

    std::filesystem::remove_all(tmp_dir, ec);
    std::cout << "  -> Non-admin CLI early exit without dir/file side effects (C4-10) PASSED.\n";
}

static void test_config_vblank_floors_and_preset_intact() {
    std::cout << "[TEST] Testing --config vblank floors & preset_intact demotion (C4-13)...\n";
    const auto tmp_dir = std::filesystem::temp_directory_path() / "stuttometer_test_c4_13_vblank";
    std::error_code ec;
    std::filesystem::remove_all(tmp_dir, ec);
    std::filesystem::create_directories(tmp_dir, ec);

    auto write_json = [&](const std::string& name, const std::string& body) {
        const auto p = tmp_dir / name;
        std::ofstream ofs(p);
        ofs << body;
        return p.string();
    };

    // 1. Valid vblank floors
    {
        const std::string p = write_json("valid.json",
            R"({"dwm_min_missed_vblanks":4,"kernel_frame_stall_min_missed_vblanks":5})");
        const char* argv[] = {"stuttometer.exe", "-c", p.c_str()};
        stuttometer::CliConfig cfg{};
        std::ostringstream out, err;
        STUTTO_ASSERT(stuttometer::parse_cli_args(3, argv, cfg, out, err) == stuttometer::CliParseResult::OK);
        STUTTO_ASSERT(cfg.dwm_min_missed_vblanks == 4);
        STUTTO_ASSERT(cfg.kernel_frame_stall_min_missed_vblanks == 5);
    }

    // 2. Out-of-range values (0, -1, 51) rejected
    for (const char* key : {"dwm_min_missed_vblanks", "kernel_frame_stall_min_missed_vblanks"}) {
        for (const char* bad : {"0", "-1", "51"}) {
            const std::string p = write_json("bad.json", std::string("{\"") + key + "\":" + bad + "}");
            const char* argv[] = {"stuttometer.exe", "-c", p.c_str()};
            stuttometer::CliConfig cfg{};
            std::ostringstream out, err;
            STUTTO_ASSERT(stuttometer::parse_cli_args(3, argv, cfg, out, err) == stuttometer::CliParseResult::ERROR_USAGE);
            STUTTO_ASSERT(err.str().find(key) != std::string::npos);
        }
    }

    // 3. CLI --preset balanced suppresses file vblank floors
    {
        const std::string p = write_json("suppressed.json",
            R"({"dwm_min_missed_vblanks":5,"kernel_frame_stall_min_missed_vblanks":5})");
        const char* argv[] = {"stuttometer.exe", "-c", p.c_str(), "--preset", "balanced"};
        stuttometer::CliConfig cfg{};
        std::ostringstream out, err;
        STUTTO_ASSERT(stuttometer::parse_cli_args(5, argv, cfg, out, err) == stuttometer::CliParseResult::OK);
        STUTTO_ASSERT(cfg.dwm_min_missed_vblanks == 2);
        STUTTO_ASSERT(cfg.kernel_frame_stall_min_missed_vblanks == 2);
        STUTTO_ASSERT(err.str().find("overrides config-file pacing fields") != std::string::npos);
    }

    // 4. preset_intact demotion on min_report_severity & vblank floors
    const char* demote_cases[3] = {
        R"({"detection_preset":"balanced","min_report_severity":"danger"})",
        R"({"detection_preset":"balanced","dwm_min_missed_vblanks":4})",
        R"({"detection_preset":"balanced","kernel_frame_stall_min_missed_vblanks":4})"
    };
    for (const char* body : demote_cases) {
        const std::string p = write_json("demote.json", body);
        const char* argv[] = {"stuttometer.exe", "-c", p.c_str()};
        stuttometer::CliConfig cfg{};
        std::ostringstream out, err;
        STUTTO_ASSERT(stuttometer::parse_cli_args(3, argv, cfg, out, err) == stuttometer::CliParseResult::OK);
        STUTTO_ASSERT(cfg.preset == stuttometer::DetectionPreset::CUSTOM);
        STUTTO_ASSERT(err.str().find("demoting to CUSTOM") != std::string::npos);
    }

    // 5. Intact conservative preset preserved
    {
        const std::string p = write_json("conservative.json",
            R"({"detection_preset":"conservative","min_report_severity":"danger","dwm_min_missed_vblanks":3,"kernel_frame_stall_min_missed_vblanks":3})");
        const char* argv[] = {"stuttometer.exe", "-c", p.c_str()};
        stuttometer::CliConfig cfg{};
        std::ostringstream out, err;
        STUTTO_ASSERT(stuttometer::parse_cli_args(3, argv, cfg, out, err) == stuttometer::CliParseResult::OK);
        STUTTO_ASSERT(cfg.preset == stuttometer::DetectionPreset::CONSERVATIVE);
    }

    std::filesystem::remove_all(tmp_dir, ec);
    std::cout << "  -> --config vblank floors & preset_intact (C4-13) PASSED.\n";
}

static void test_process_watcher_etw_won_reconciliation_with_trigger_engine() {
    std::cout << "[TEST] Testing ProcessWatcher ETW-won attach/detach reconciliation with real TriggerEngine...\n";

    auto wait_for_polls = [](const stuttometer::ProcessWatcher& w, uint64_t target_polls) {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(4);
        while (w.get_poll_count_for_test() < target_polls && std::chrono::steady_clock::now() < deadline) {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        STUTTO_ASSERT(w.get_poll_count_for_test() >= target_polls);
    };

    stuttometer::TriggerConfig trig_cfg{};
    trig_cfg.target_process_name = "stutto_fake_game_999.exe";
    trig_cfg.target_pid = 0; // armed/waiting mode
    stuttometer::TriggerEngine engine(trig_cfg, stuttometer::get_qpc_frequency());
    STUTTO_ASSERT(engine.is_target_waiting());
    STUTTO_ASSERT(engine.active_target_pid() == 0);

    struct GuiMirrorState {
        stuttometer::TriggerEngine* engine{nullptr};
        std::atomic<int> gui_attach_posts{0};
        std::atomic<int> gui_detach_posts{0};
        std::atomic<int> on_attach_logs{0};
        std::atomic<int> on_detach_logs{0};
    } state;
    state.engine = &engine;

    stuttometer::WatcherCallbacks cb{};
    cb.user_data = &state;
    cb.is_waiting = [](void*) -> bool { return true; }; // fast 250ms cadence for deterministic test
    cb.get_active_pid = [](void* ud) -> uint32_t {
        return static_cast<GuiMirrorState*>(ud)->engine->active_target_pid();
    };
    cb.try_attach = [](uint32_t pid, void* ud) -> bool {
        auto* s = static_cast<GuiMirrorState*>(ud);
        if (!s->engine->try_attach_pid(pid)) return false;
        s->gui_attach_posts.fetch_add(1, std::memory_order_relaxed);
        return true;
    };
    cb.try_detach = [](uint32_t pid, void* ud) -> bool {
        auto* s = static_cast<GuiMirrorState*>(ud);
        if (!s->engine->try_detach_pid(pid)) return false;
        s->gui_detach_posts.fetch_add(1, std::memory_order_relaxed);
        return true;
    };
    cb.on_attach_success = [](uint32_t, std::string_view, void* ud) {
        static_cast<GuiMirrorState*>(ud)->on_attach_logs.fetch_add(1, std::memory_order_relaxed);
    };
    cb.on_detach_success = [](uint32_t, std::string_view, void* ud) {
        static_cast<GuiMirrorState*>(ud)->on_detach_logs.fetch_add(1, std::memory_order_relaxed);
    };

    // Case A: ETW wins launch race before watcher poll
    STUTTO_ASSERT(engine.on_process_launched(42424, "stutto_fake_game_999.exe"));
    STUTTO_ASSERT(engine.active_target_pid() == 42424);

    stuttometer::ProcessWatcher watcher;
    watcher.start("stutto_fake_game_999.exe", cb, /* exact_match_only= */ true);
    wait_for_polls(watcher, 2);

    // Watcher reconciles ETW-won attach via try_attach -> GUI attach notification fires once;
    // since the fake PID is not running in OS snapshot, Case 3a on the same poll detaches it,
    // so test ETW-won detach separately on a running-free engine transition after resetting.
    STUTTO_ASSERT(state.gui_attach_posts.load(std::memory_order_relaxed) == 1);
    STUTTO_ASSERT(state.on_attach_logs.load(std::memory_order_relaxed) == 1);
    watcher.stop();

    // Case B: ETW wins detach race (the auto-stop bug) while attached to self_pid
    wchar_t exe_path[MAX_PATH]{};
    STUTTO_ASSERT(GetModuleFileNameW(nullptr, exe_path, MAX_PATH) > 0);
    const std::string self_exe = stuttometer::utf16_to_utf8(std::filesystem::path(exe_path).filename().wstring());
    const uint32_t self_pid = GetCurrentProcessId();

    stuttometer::TriggerConfig trig_cfg2{};
    trig_cfg2.target_process_name = self_exe;
    trig_cfg2.target_pid = 0;
    stuttometer::TriggerEngine engine2(trig_cfg2, stuttometer::get_qpc_frequency());

    GuiMirrorState state2;
    state2.engine = &engine2;
    cb.user_data = &state2;

    stuttometer::ProcessWatcher watcher2;
    watcher2.start(self_exe, cb, /* exact_match_only= */ true);
    wait_for_polls(watcher2, 2);
    STUTTO_ASSERT(watcher2.attached_pid_for_test() == self_pid);
    STUTTO_ASSERT(state2.gui_attach_posts.load(std::memory_order_relaxed) == 1);
    STUTTO_ASSERT(state2.gui_detach_posts.load(std::memory_order_relaxed) == 0);

    // Simulate ETW ProcessStop winning the detach race before watcher polls
    engine2.on_process_terminated(self_pid);
    STUTTO_ASSERT(engine2.is_target_waiting());
    STUTTO_ASSERT(engine2.active_target_pid() == 0);

    const uint64_t p_before_detach = watcher2.get_poll_count_for_test();
    wait_for_polls(watcher2, p_before_detach + 2);
    // Reconciliation MUST invoke try_detach -> gui_detach_posts == 1 and on_detach_logs == 1
    STUTTO_ASSERT(state2.gui_detach_posts.load(std::memory_order_relaxed) == 1);
    STUTTO_ASSERT(state2.on_detach_logs.load(std::memory_order_relaxed) == 1);

    watcher2.stop();
    std::cout << "  -> ProcessWatcher ETW-won attach/detach reconciliation with real TriggerEngine PASSED.\n";
}

static void test_process_watcher_h4_ring_and_preferred_pid() {
    std::cout << "[TEST] Testing H-4 detach ring interleavings & H-3 preferred-PID stability...\n";

    auto wait_for_polls = [](const stuttometer::ProcessWatcher& w, uint64_t target_polls) {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (w.get_poll_count_for_test() < target_polls && std::chrono::steady_clock::now() < deadline) {
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
        STUTTO_ASSERT(w.get_poll_count_for_test() >= target_polls);
    };

    const uint64_t qpc_freq = stuttometer::get_qpc_frequency();

    // Subtest A: Interleaving 2 (Stop(A) -> Start(B)) fires on_detach_success(A) cleanly
    {
        stuttometer::TriggerConfig cfg{};
        cfg.target_process_name = "stutto_fake_h4.exe";
        cfg.target_pid = 0;
        stuttometer::TriggerEngine engine(cfg, qpc_freq);

        constexpr uint32_t kPidA = 41001;
        constexpr uint32_t kPidB = 41002;
        STUTTO_ASSERT(engine.try_attach_pid(kPidA));

        struct Ctx {
            stuttometer::TriggerEngine* engine{nullptr};
            std::atomic<bool> race_injected{false};
            std::atomic<bool> callback_error{false};
            std::atomic<uint32_t> first_detached_pid{0};
            std::atomic<int> detach_count{0};
            std::atomic<uint32_t> attached_pid{0};
            std::atomic<int> attach_count{0};
        } ctx{&engine};

        stuttometer::WatcherCallbacks cb{};
        cb.user_data = &ctx;
        cb.get_active_pid = [](void* ud) -> uint32_t {
            return static_cast<Ctx*>(ud)->engine->active_target_pid();
        };
        cb.is_waiting = [](void*) -> bool {
            return true;
        };
        cb.try_attach = [](uint32_t pid, void* ud) -> bool {
            return static_cast<Ctx*>(ud)->engine->try_attach_pid(pid);
        };
        cb.try_detach = [](uint32_t pid, void* ud) -> bool {
            auto* c = static_cast<Ctx*>(ud);
            if (!c->race_injected.exchange(true, std::memory_order_acq_rel) && pid == kPidA) {
                // Simulate ETW Stop(A) -> Start(B) racing ahead before try_detach(A) executes
                c->engine->on_process_terminated(kPidA);
                if (!c->engine->try_attach_pid(kPidB)) {
                    c->callback_error.store(true, std::memory_order_release);
                }
            }
            return c->engine->try_detach_pid(pid);
        };
        cb.on_attach_success = [](uint32_t pid, std::string_view, void* ud) {
            auto* c = static_cast<Ctx*>(ud);
            c->attached_pid.store(pid, std::memory_order_relaxed);
            c->attach_count.fetch_add(1, std::memory_order_relaxed);
        };
        cb.on_detach_success = [](uint32_t pid, std::string_view, void* ud) {
            auto* c = static_cast<Ctx*>(ud);
            uint32_t expected = 0;
            c->first_detached_pid.compare_exchange_strong(expected, pid, std::memory_order_relaxed);
            c->detach_count.fetch_add(1, std::memory_order_relaxed);
        };

        stuttometer::ProcessWatcher watcher;
        watcher.start("stutto_fake_h4.exe", cb, true);
        wait_for_polls(watcher, 2);
        watcher.stop();
        STUTTO_ASSERT(!ctx.callback_error.load(std::memory_order_acquire));
        STUTTO_ASSERT(ctx.race_injected.load(std::memory_order_relaxed));
        STUTTO_ASSERT(ctx.detach_count.load(std::memory_order_relaxed) >= 1);
        STUTTO_ASSERT(ctx.first_detached_pid.load(std::memory_order_relaxed) == kPidA);
        STUTTO_ASSERT(ctx.attached_pid.load(std::memory_order_relaxed) == kPidB);
    }

    // Subtest B: Stop(A) -> Start(B) -> Stop(B) fires on_detach_success(A) cleanly
    {
        stuttometer::TriggerConfig cfg{};
        cfg.target_process_name = "stutto_fake_h4b.exe";
        cfg.target_pid = 0;
        stuttometer::TriggerEngine engine(cfg, qpc_freq);

        constexpr uint32_t kPidA = 42001;
        constexpr uint32_t kPidB = 42002;
        STUTTO_ASSERT(engine.try_attach_pid(kPidA));

        struct Ctx {
            stuttometer::TriggerEngine* engine{nullptr};
            std::atomic<bool> race_injected{false};
            std::atomic<bool> callback_error{false};
            std::atomic<uint32_t> detached_pid{0};
            std::atomic<int> detach_count{0};
        } ctx{&engine};

        stuttometer::WatcherCallbacks cb{};
        cb.user_data = &ctx;
        cb.get_active_pid = [](void* ud) -> uint32_t {
            return static_cast<Ctx*>(ud)->engine->active_target_pid();
        };
        cb.is_waiting = [](void*) -> bool {
            return true;
        };
        cb.try_attach = [](uint32_t pid, void* ud) -> bool {
            return static_cast<Ctx*>(ud)->engine->try_attach_pid(pid);
        };
        cb.try_detach = [](uint32_t pid, void* ud) -> bool {
            auto* c = static_cast<Ctx*>(ud);
            if (!c->race_injected.exchange(true, std::memory_order_acq_rel) && pid == kPidA) {
                // Simulate ETW Stop(A) -> Start(B) -> Stop(B) racing ahead before try_detach(A) executes
                c->engine->on_process_terminated(kPidA);
                if (!c->engine->try_attach_pid(kPidB)) {
                    c->callback_error.store(true, std::memory_order_release);
                }
                c->engine->on_process_terminated(kPidB);
            }
            return c->engine->try_detach_pid(pid);
        };
        cb.on_detach_success = [](uint32_t pid, std::string_view, void* ud) {
            auto* c = static_cast<Ctx*>(ud);
            c->detached_pid.store(pid, std::memory_order_relaxed);
            c->detach_count.fetch_add(1, std::memory_order_relaxed);
        };

        stuttometer::ProcessWatcher watcher;
        watcher.start("stutto_fake_h4b.exe", cb, true);
        wait_for_polls(watcher, 2);
        watcher.stop();
        STUTTO_ASSERT(!ctx.callback_error.load(std::memory_order_acquire));
        STUTTO_ASSERT(ctx.race_injected.load(std::memory_order_relaxed));
        STUTTO_ASSERT(ctx.detach_count.load(std::memory_order_relaxed) == 1);
        STUTTO_ASSERT(ctx.detached_pid.load(std::memory_order_relaxed) == kPidA);
        STUTTO_ASSERT(watcher.attached_pid_for_test() == 0);
    }

    // Subtest C: Preferred-PID preservation across two matching cmd.exe child processes (H-3)
    {
        struct ChildProc {
            PROCESS_INFORMATION pi{};
            ~ChildProc() {
                if (pi.hProcess) {
                    TerminateProcess(pi.hProcess, 0);
                    WaitForSingleObject(pi.hProcess, 3000);
                    CloseHandle(pi.hProcess);
                }
                if (pi.hThread) {
                    CloseHandle(pi.hThread);
                }
            }
        };

        auto spawn_cmd = [](ChildProc& out) -> bool {
            STARTUPINFOW si{};
            si.cb = sizeof(si);
            wchar_t cmdline[] = L"cmd.exe /c \"ping -n 30 127.0.0.1 >nul\"";
            return CreateProcessW(nullptr, cmdline, nullptr, nullptr, FALSE,
                                  CREATE_NO_WINDOW, nullptr, nullptr, &si, &out.pi) != FALSE;
        };

        ChildProc child1, child2;
        if (spawn_cmd(child1) && spawn_cmd(child2)) {
            const uint32_t preferred = child2.pi.dwProcessId;
            struct Ctx {
                uint32_t active_pid{0};
                std::atomic<int> detach_count{0};
            } ctx{preferred};

            stuttometer::WatcherCallbacks cb{};
            cb.user_data = &ctx;
            cb.get_active_pid = [](void* ud) -> uint32_t {
                return static_cast<Ctx*>(ud)->active_pid;
            };
            cb.is_waiting = [](void*) -> bool {
                return true; // fast 250ms polls for test
            };
            cb.try_attach = [](uint32_t pid, void* ud) -> bool {
                static_cast<Ctx*>(ud)->active_pid = pid;
                return true;
            };
            cb.try_detach = [](uint32_t, void* ud) -> bool {
                static_cast<Ctx*>(ud)->detach_count.fetch_add(1, std::memory_order_relaxed);
                return true;
            };

            stuttometer::ProcessWatcher watcher;
            watcher.start("cmd.exe", cb, true);
            wait_for_polls(watcher, 3);
            STUTTO_ASSERT(watcher.attached_pid_for_test() == preferred);
            STUTTO_ASSERT(ctx.detach_count.load(std::memory_order_relaxed) == 0);
            watcher.stop();
        }
    }

    std::cout << "  -> H-4 detach ring interleavings & H-3 preferred-PID stability PASSED.\n";
}

static void test_phase6_cli_hardening() {
    std::cout << "[TEST] Testing Phase 6 CLI hardening (M-14, M-20, L-9)...\n";

    // M-20: --session-file - rejected
    {
        const char* argv[] = { "stuttometer.exe", "--session-file", "-" };
        stuttometer::CliConfig cfg;
        std::ostringstream out, err;
        auto res = stuttometer::parse_cli_args(3, argv, cfg, out, err);
        STUTTO_ASSERT(res == stuttometer::CliParseResult::ERROR_USAGE);
    }

    // M-14: --dump-events combined with --redact emits stderr warning
    {
        const char* argv[] = { "stuttometer.exe", "--dump-events", "events.ndjson", "--redact" };
        stuttometer::CliConfig cfg;
        std::ostringstream out, err;
        auto res = stuttometer::parse_cli_args(4, argv, cfg, out, err);
        STUTTO_ASSERT(res == stuttometer::CliParseResult::OK);
        STUTTO_ASSERT(err.str().find("--dump-events") != std::string::npos);
    }

    // L-9: --preset + --min-report-severity demotes preset to CUSTOM
    {
        const char* argv[] = { "stuttometer.exe", "--preset", "competitive", "--min-report-severity", "warning" };
        stuttometer::CliConfig cfg;
        std::ostringstream out, err;
        auto res = stuttometer::parse_cli_args(5, argv, cfg, out, err);
        STUTTO_ASSERT(res == stuttometer::CliParseResult::OK);
        STUTTO_ASSERT(cfg.preset == stuttometer::DetectionPreset::CUSTOM);
    }

    // L-9: --dump-effective-config includes vblank fields and scrubs path/PID/process when -r is set
    {
        const char* argv[] = {
            "stuttometer.exe",
            "--target-process", "SecretGame.exe",
            "--output", "C:\\Users\\Alice\\report.json",
            "--session-file", "C:\\Users\\Alice\\sess.jsonl",
            "--redact",
            "--dump-effective-config"
        };
        stuttometer::CliConfig cfg;
        std::ostringstream out, err;
        auto res = stuttometer::parse_cli_args(9, argv, cfg, out, err);
        STUTTO_ASSERT(res == stuttometer::CliParseResult::EXIT_HANDLED);
        const auto j = nlohmann::json::parse(out.str());
        STUTTO_ASSERT(j.contains("dwm_min_missed_vblanks"));
        STUTTO_ASSERT(j.contains("kernel_frame_stall_min_missed_vblanks"));
        STUTTO_ASSERT(j["target_process_name"] == "Process_REDACTED");
        STUTTO_ASSERT(j["output_file"] == "[PATH_REDACTED]");
        STUTTO_ASSERT(j["session_file"] == "[PATH_REDACTED]");
    }

    std::cout << "  -> Phase 6 CLI hardening (M-14, M-20, L-9) PASSED.\n";
}

static void test_phase2_process_watcher_hardening() {
    std::cout << "[TEST] Testing Phase 2 ProcessWatcher epoch, confirm_attach, zombie & overflow hardening...\n";

    auto wait_for_polls = [](stuttometer::ProcessWatcher& w, uint64_t delta, int timeout_ms = 5000) {
        const uint64_t start = w.get_poll_count_for_test();
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
        while (w.get_poll_count_for_test() < start + delta && std::chrono::steady_clock::now() < deadline) {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
    };

    // A-07: try_detach(A)==true + confirm_attach(B)==false must NOT double-detach A
    {
        static constexpr uint32_t kPidA = 60001;
        static constexpr uint32_t kPidB = 60002;
        struct Ctx {
            std::atomic<uint32_t> active_pid{kPidB};
            std::atomic<uint64_t> epoch{1};
            std::atomic<int> detach_count{0};
            std::atomic<int> confirm_count{0};
        } ctx;

        stuttometer::WatcherCallbacks cb{};
        cb.user_data = &ctx;
        cb.get_active_pid = [](void* ud) -> uint32_t {
            return static_cast<Ctx*>(ud)->active_pid.load(std::memory_order_acquire);
        };
        cb.get_transition_epoch = [](void* ud) -> uint64_t {
            return static_cast<Ctx*>(ud)->epoch.load(std::memory_order_acquire);
        };
        cb.is_waiting = [](void*) -> bool { return true; };
        cb.try_detach = [](uint32_t pid, void* ud) -> bool {
            if (pid == kPidA) {
                static_cast<Ctx*>(ud)->detach_count.fetch_add(1, std::memory_order_relaxed);
                return true;
            }
            return false;
        };
        cb.confirm_attach = [](uint32_t pid, void* ud) -> bool {
            if (pid == kPidB) {
                static_cast<Ctx*>(ud)->confirm_count.fetch_add(1, std::memory_order_relaxed);
            }
            return false; // Simulate B exiting before confirm
        };

        stuttometer::ProcessWatcher watcher;
        watcher.start("stutto_nonexistent_a07.exe", cb, true, kPidA);
        wait_for_polls(watcher, 3);
        watcher.stop();
        STUTTO_ASSERT(ctx.detach_count.load(std::memory_order_relaxed) == 1);
        STUTTO_ASSERT(ctx.confirm_count.load(std::memory_order_relaxed) >= 1);
    }

    // A-09: Confirm-only reconciliation never resurrects a PID terminated between get_active_pid() and confirm_attach()
    {
        constexpr uint32_t kPidB = 61002;
        stuttometer::TriggerConfig tcfg{};
        tcfg.target_pid = kPidB;
        stuttometer::TriggerEngine engine(tcfg, stuttometer::get_qpc_frequency());
        engine.update_target_pid_and_name(kPidB, "stutto_nonexistent_a09.exe", false);

        struct Ctx {
            stuttometer::TriggerEngine* engine;
            std::atomic<bool> injected{false};
            std::atomic<int> attach_notifies{0};
        } ctx{&engine};

        stuttometer::WatcherCallbacks cb{};
        cb.user_data = &ctx;
        cb.get_active_pid = [](void* ud) -> uint32_t {
            auto* c = static_cast<Ctx*>(ud);
            const uint32_t pid = c->engine->active_target_pid();
            if (!c->injected.exchange(true, std::memory_order_acq_rel) && pid == kPidB) {
                c->engine->on_process_terminated(kPidB);
            }
            return pid;
        };
        cb.get_transition_epoch = [](void* ud) -> uint64_t {
            return static_cast<Ctx*>(ud)->engine->target_transition_epoch();
        };
        cb.confirm_attach = [](uint32_t pid, void* ud) -> bool {
            return static_cast<Ctx*>(ud)->engine->confirm_attached_pid(pid);
        };
        cb.try_attach = [](uint32_t pid, void* ud) -> bool {
            return static_cast<Ctx*>(ud)->engine->try_attach_pid(pid);
        };
        cb.try_detach = [](uint32_t pid, void* ud) -> bool {
            return static_cast<Ctx*>(ud)->engine->try_detach_pid(pid);
        };
        cb.is_waiting = [](void* ud) -> bool {
            return static_cast<Ctx*>(ud)->engine->is_target_waiting();
        };
        cb.on_attach_success = [](uint32_t, std::string_view, void* ud) {
            static_cast<Ctx*>(ud)->attach_notifies.fetch_add(1, std::memory_order_relaxed);
        };

        stuttometer::ProcessWatcher watcher;
        watcher.start("stutto_nonexistent_a09.exe", cb, true, 0);
        wait_for_polls(watcher, 2);
        watcher.stop();

        STUTTO_ASSERT(ctx.injected.load(std::memory_order_acquire));
        STUTTO_ASSERT(ctx.attach_notifies.load(std::memory_order_relaxed) == 0);
        STUTTO_ASSERT(engine.is_target_waiting());
        STUTTO_ASSERT(engine.active_target_pid() == 0);
    }

    // A-35: Same-PID Stop(P)->Start(P) detected via transition epoch without detaching live new P
    {
        struct ChildProc {
            PROCESS_INFORMATION pi{};
            ~ChildProc() {
                if (pi.hProcess) {
                    TerminateProcess(pi.hProcess, 0);
                    WaitForSingleObject(pi.hProcess, 3000);
                    CloseHandle(pi.hProcess);
                }
                if (pi.hThread) {
                    CloseHandle(pi.hThread);
                }
            }
        };
        STARTUPINFOW si{};
        si.cb = sizeof(si);
        ChildProc child;
        wchar_t cmdline[] = L"cmd.exe /c \"ping -n 30 127.0.0.1 >nul\"";
        if (CreateProcessW(nullptr, cmdline, nullptr, nullptr, FALSE,
                           CREATE_NO_WINDOW, nullptr, nullptr, &si, &child.pi)) {
            const uint32_t kPidP = child.pi.dwProcessId;
            stuttometer::TriggerConfig tcfg{};
            tcfg.target_pid = kPidP;
            stuttometer::TriggerEngine engine(tcfg, stuttometer::get_qpc_frequency());
            engine.update_target_pid_and_name(kPidP, "cmd.exe", false);

            struct Ctx {
                stuttometer::TriggerEngine* engine;
                uint32_t pid;
                std::atomic<bool> injected{false};
                std::atomic<int> detach_notifies{0};
                std::atomic<int> attach_notifies{0};
            } ctx{&engine, kPidP};

            stuttometer::WatcherCallbacks cb{};
            cb.user_data = &ctx;
            cb.get_active_pid = [](void* ud) -> uint32_t {
                auto* c = static_cast<Ctx*>(ud);
                if (!c->injected.exchange(true, std::memory_order_acq_rel)) {
                    // Simulate ETW Stop(P) -> Start(P) deterministically before reconciliation reads epoch
                    (void)c->engine->try_detach_pid(c->pid);
                    (void)c->engine->try_attach_pid(c->pid);
                }
                return c->engine->active_target_pid();
            };
            cb.get_transition_epoch = [](void* ud) -> uint64_t {
                return static_cast<Ctx*>(ud)->engine->target_transition_epoch();
            };
            cb.confirm_attach = [](uint32_t pid, void* ud) -> bool {
                return static_cast<Ctx*>(ud)->engine->confirm_attached_pid(pid);
            };
            cb.try_attach = [](uint32_t pid, void* ud) -> bool {
                return static_cast<Ctx*>(ud)->engine->try_attach_pid(pid);
            };
            cb.try_detach = [](uint32_t pid, void* ud) -> bool {
                return static_cast<Ctx*>(ud)->engine->try_detach_pid(pid);
            };
            cb.is_waiting = [](void*) -> bool { return true; };
            cb.on_detach_success = [](uint32_t, std::string_view, void* ud) {
                static_cast<Ctx*>(ud)->detach_notifies.fetch_add(1, std::memory_order_relaxed);
            };
            cb.on_attach_success = [](uint32_t, std::string_view, void* ud) {
                static_cast<Ctx*>(ud)->attach_notifies.fetch_add(1, std::memory_order_relaxed);
            };

            stuttometer::ProcessWatcher watcher;
            watcher.start("cmd.exe", cb, true, kPidP);
            wait_for_polls(watcher, 2);
            watcher.stop();

            STUTTO_ASSERT(ctx.injected.load(std::memory_order_acquire));
            STUTTO_ASSERT(ctx.detach_notifies.load(std::memory_order_relaxed) == 1);
            STUTTO_ASSERT(ctx.attach_notifies.load(std::memory_order_relaxed) == 1);
            STUTTO_ASSERT(engine.active_target_pid() == kPidP);
            STUTTO_ASSERT(!engine.is_target_waiting());
        }
    }

    // A-35: Detach ring overflow (>= 8 PIDs) recovers cleanly via transition epoch
    {
        constexpr uint32_t kInitialPid = 63000;
        stuttometer::TriggerConfig tcfg{};
        tcfg.target_pid = kInitialPid;
        stuttometer::TriggerEngine engine(tcfg, stuttometer::get_qpc_frequency());
        engine.update_target_pid_and_name(kInitialPid, "stutto_nonexistent_ring.exe", false);

        struct Ctx {
            stuttometer::TriggerEngine* engine;
            std::atomic<bool> injected{false};
            std::atomic<int> detach_notifies{0};
        } ctx{&engine};

        stuttometer::WatcherCallbacks cb{};
        cb.user_data = &ctx;
        cb.get_active_pid = [](void* ud) -> uint32_t {
            auto* c = static_cast<Ctx*>(ud);
            if (!c->injected.exchange(true, std::memory_order_acq_rel)) {
                // Detach initial PID and churn > 8 additional PIDs to overflow recent_detached_pids_[8]
                (void)c->engine->try_detach_pid(kInitialPid);
                for (uint32_t i = 1; i <= 10; ++i) {
                    const uint32_t p = kInitialPid + i;
                    (void)c->engine->try_attach_pid(p);
                    (void)c->engine->try_detach_pid(p);
                }
            }
            return c->engine->active_target_pid();
        };
        cb.get_transition_epoch = [](void* ud) -> uint64_t {
            return static_cast<Ctx*>(ud)->engine->target_transition_epoch();
        };
        cb.confirm_attach = [](uint32_t pid, void* ud) -> bool {
            return static_cast<Ctx*>(ud)->engine->confirm_attached_pid(pid);
        };
        cb.try_detach = [](uint32_t pid, void* ud) -> bool {
            return static_cast<Ctx*>(ud)->engine->try_detach_pid(pid);
        };
        cb.is_waiting = [](void*) -> bool { return true; };
        cb.on_detach_success = [](uint32_t, std::string_view, void* ud) {
            static_cast<Ctx*>(ud)->detach_notifies.fetch_add(1, std::memory_order_relaxed);
        };

        stuttometer::ProcessWatcher watcher;
        watcher.start("stutto_nonexistent_ring.exe", cb, true, kInitialPid);
        wait_for_polls(watcher, 2);
        watcher.stop();
        STUTTO_ASSERT(ctx.injected.load(std::memory_order_acquire));
        STUTTO_ASSERT(ctx.detach_notifies.load(std::memory_order_relaxed) == 1);
    }

    // A-08: Terminated child with open hProcess handle (zombie) is excluded by cntThreads == 0
    {
        STARTUPINFOW si{};
        si.cb = sizeof(si);
        PROCESS_INFORMATION pi{};
        wchar_t cmdline[] = L"cmd.exe /c exit 0";
        if (CreateProcessW(nullptr, cmdline, nullptr, nullptr, FALSE,
                           CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi)) {
            WaitForSingleObject(pi.hProcess, 5000);
            // Keep pi.hProcess open so the zombie entry still exists in kernel object tables
            const uint32_t dead_pid = pi.dwProcessId;
            stuttometer::ProcessWatcher watcher;
            STUTTO_ASSERT(watcher.set_target_for_test("cmd.exe"));
            const uint32_t found = watcher.find_target_pid_snapshot();
            STUTTO_ASSERT(found != dead_pid);
            CloseHandle(pi.hProcess);
            CloseHandle(pi.hThread);
        }
    }

    // A-35: Pass 2 prefix match preserves preferred_pid on equal-length ties (two cmd.exe instances)
    {
        struct ChildProc {
            PROCESS_INFORMATION pi{};
            ~ChildProc() {
                if (pi.hProcess) {
                    TerminateProcess(pi.hProcess, 0);
                    WaitForSingleObject(pi.hProcess, 3000);
                    CloseHandle(pi.hProcess);
                }
                if (pi.hThread) {
                    CloseHandle(pi.hThread);
                }
            }
        };
        auto spawn_cmd = [](ChildProc& out) -> bool {
            STARTUPINFOW si{};
            si.cb = sizeof(si);
            wchar_t cmdline[] = L"cmd.exe /c \"ping -n 30 127.0.0.1 >nul\"";
            return CreateProcessW(nullptr, cmdline, nullptr, nullptr, FALSE,
                                  CREATE_NO_WINDOW, nullptr, nullptr, &si, &out.pi) != FALSE;
        };

        ChildProc c1, c2;
        if (spawn_cmd(c1) && spawn_cmd(c2)) {
            const uint32_t preferred = (c1.pi.dwProcessId > c2.pi.dwProcessId)
                ? c1.pi.dwProcessId : c2.pi.dwProcessId;
            struct Ctx { uint32_t active_pid{0}; } ctx{preferred};
            stuttometer::WatcherCallbacks cb{};
            cb.user_data = &ctx;
            cb.get_active_pid = [](void* ud) -> uint32_t { return static_cast<Ctx*>(ud)->active_pid; };
            cb.is_waiting = [](void*) -> bool { return true; };
            cb.try_attach = [](uint32_t pid, void* ud) -> bool {
                static_cast<Ctx*>(ud)->active_pid = pid;
                return true;
            };
            cb.try_detach = [](uint32_t, void*) -> bool { return true; };

            stuttometer::ProcessWatcher watcher;
            watcher.start("cmd", cb, false, preferred);
            wait_for_polls(watcher, 2);
            STUTTO_ASSERT(watcher.attached_pid_for_test() == preferred);
            watcher.stop();
        }
    }

    // Audit Finding 2: Atomic get_target_snapshot + confirm_attach defense-in-depth
    {
        // Case A: confirm_attach returns false (target exited right after snapshot)
        // -> must route through try_detach, emit on_detach_success, reset attached_pid_ to 0.
        struct ExitCtx {
            std::atomic<uint32_t> snap_pid{4242};
            std::atomic<uint64_t> snap_epoch{1};
            std::atomic<int> confirm_calls{0};
            std::atomic<int> detach_calls{0};
            std::atomic<int> on_detach_calls{0};
            std::atomic<int> on_attach_calls{0};
        } exit_ctx;

        stuttometer::WatcherCallbacks cb{};
        cb.user_data = &exit_ctx;
        cb.is_waiting = [](void*) -> bool { return true; };
        cb.get_target_snapshot = [](uint32_t& out_pid, uint64_t& out_epoch, void* ud) {
            auto* c = static_cast<ExitCtx*>(ud);
            out_pid = c->snap_pid.load(std::memory_order_acquire);
            out_epoch = c->snap_epoch.load(std::memory_order_acquire);
        };
        cb.confirm_attach = [](uint32_t, void* ud) -> bool {
            static_cast<ExitCtx*>(ud)->confirm_calls.fetch_add(1, std::memory_order_relaxed);
            return false; // Simulated exit right after snapshot
        };
        cb.try_detach = [](uint32_t pid, void* ud) -> bool {
            auto* c = static_cast<ExitCtx*>(ud);
            STUTTO_ASSERT(pid == 4242);
            c->detach_calls.fetch_add(1, std::memory_order_relaxed);
            c->snap_pid.store(0, std::memory_order_release);
            c->snap_epoch.fetch_add(1, std::memory_order_release);
            return true;
        };
        cb.on_detach_success = [](uint32_t, std::string_view, void* ud) {
            static_cast<ExitCtx*>(ud)->on_detach_calls.fetch_add(1, std::memory_order_relaxed);
        };
        cb.on_attach_success = [](uint32_t, std::string_view, void* ud) {
            static_cast<ExitCtx*>(ud)->on_attach_calls.fetch_add(1, std::memory_order_relaxed);
        };

        stuttometer::ProcessWatcher watcher;
        watcher.start("nonexistent_stutto_test_proc_xyz.exe", cb, true, 4242);
        // Trigger epoch change while snapshot still reports 4242
        exit_ctx.snap_epoch.store(2, std::memory_order_release);
        wait_for_polls(watcher, 2);
        watcher.stop();
        STUTTO_ASSERT(exit_ctx.confirm_calls.load() == 1);
        STUTTO_ASSERT(exit_ctx.detach_calls.load() == 1);
        STUTTO_ASSERT(exit_ctx.on_detach_calls.load() == 1);
        STUTTO_ASSERT(exit_ctx.on_attach_calls.load() == 0);
        STUTTO_ASSERT(watcher.attached_pid_for_test() == 0);
    }

    {
        // Case B: Same-PID Stop(P)->Start(P) with get_target_snapshot + confirm_attach returning true
        // -> confirm_attach runs ONCE (no double invocation), on_detach_success + on_attach_success fire,
        //    attached_pid_ remains P, and try_detach is NOT called on the live new instance.
        const uint32_t self_pid = static_cast<uint32_t>(GetCurrentProcessId());
        struct RestartCtx {
            std::atomic<uint32_t> snap_pid{0};
            std::atomic<uint64_t> snap_epoch{1};
            std::atomic<uint32_t> expected_pid{0};
            std::atomic<int> confirm_calls{0};
            std::atomic<int> detach_calls{0};
            std::atomic<int> on_detach_calls{0};
            std::atomic<int> on_attach_calls{0};
        } restart_ctx;
        restart_ctx.snap_pid.store(self_pid, std::memory_order_release);
        restart_ctx.expected_pid.store(self_pid, std::memory_order_release);

        stuttometer::WatcherCallbacks cb{};
        cb.user_data = &restart_ctx;
        cb.is_waiting = [](void*) -> bool { return true; };
        cb.get_target_snapshot = [](uint32_t& out_pid, uint64_t& out_epoch, void* ud) {
            auto* c = static_cast<RestartCtx*>(ud);
            out_pid = c->snap_pid.load(std::memory_order_acquire);
            out_epoch = c->snap_epoch.load(std::memory_order_acquire);
        };
        cb.confirm_attach = [](uint32_t pid, void* ud) -> bool {
            auto* c = static_cast<RestartCtx*>(ud);
            STUTTO_ASSERT(pid == c->expected_pid.load(std::memory_order_relaxed));
            c->confirm_calls.fetch_add(1, std::memory_order_relaxed);
            return true;
        };
        cb.try_detach = [](uint32_t, void* ud) -> bool {
            static_cast<RestartCtx*>(ud)->detach_calls.fetch_add(1, std::memory_order_relaxed);
            return true;
        };
        cb.on_detach_success = [](uint32_t, std::string_view, void* ud) {
            static_cast<RestartCtx*>(ud)->on_detach_calls.fetch_add(1, std::memory_order_relaxed);
        };
        cb.on_attach_success = [](uint32_t, std::string_view, void* ud) {
            static_cast<RestartCtx*>(ud)->on_attach_calls.fetch_add(1, std::memory_order_relaxed);
        };

        stuttometer::ProcessWatcher watcher;
        watcher.start("test_cli_args.exe", cb, true, self_pid);
        restart_ctx.snap_epoch.store(2, std::memory_order_release);
        wait_for_polls(watcher, 2);
        STUTTO_ASSERT(watcher.attached_pid_for_test() == self_pid);
        watcher.stop();
        STUTTO_ASSERT(restart_ctx.confirm_calls.load() == 1);
        STUTTO_ASSERT(restart_ctx.detach_calls.load() == 0);
        STUTTO_ASSERT(restart_ctx.on_detach_calls.load() == 1);
        STUTTO_ASSERT(restart_ctx.on_attach_calls.load() == 1);
    }

    std::cout << "  -> Phase 2 ProcessWatcher hardening PASSED.\n";
}

static void test_phase3_cli_config_hardening() {
    std::cout << "[TEST] Testing Phase 3 CLI --config crash, hang, type & range hardening...\n";
    const auto tmp_dir = std::filesystem::temp_directory_path() / "stutto_phase3_cli_tests";
    std::error_code ec;
    std::filesystem::remove_all(tmp_dir, ec);
    std::filesystem::create_directories(tmp_dir, ec);

    auto run_cfg = [&](const std::string& filename, const std::string& body) {
        const auto f = tmp_dir / filename;
        {
            std::ofstream ofs(f, std::ios::binary);
            ofs << body;
        }
        const std::string path_s = f.string();
        const char* argv[] = { "stuttometer.exe", "-c", path_s.c_str() };
        CliConfig cfg{};
        std::ostringstream out, err;
        return parse_cli_args(3, argv, cfg, out, err);
    };

    // Issue #14: 1e999 triggers nlohmann::json::out_of_range -> clean ERROR_USAGE
    STUTTO_ASSERT(run_cfg("overflow_exp.json", R"({"window_pre_ms": 1e999})") == CliParseResult::ERROR_USAGE);

    // Windows device path CON rejected without hanging
    {
        const char* argv[] = { "stuttometer.exe", "-c", "CON" };
        CliConfig cfg{};
        std::ostringstream out, err;
        STUTTO_ASSERT(parse_cli_args(3, argv, cfg, out, err) == CliParseResult::ERROR_USAGE);
    }

    // Oversized (> 1 MiB) config file rejected
    {
        const auto f = tmp_dir / "oversized.json";
        {
            std::ofstream ofs(f, std::ios::binary);
            ofs << "{\"" << std::string(1024 * 1024 + 64, 'a') << "\": 1}";
        }
        const std::string path_s = f.string();
        const char* argv[] = { "stuttometer.exe", "-c", path_s.c_str() };
        CliConfig cfg{};
        std::ostringstream out, err;
        STUTTO_ASSERT(parse_cli_args(3, argv, cfg, out, err) == CliParseResult::ERROR_USAGE);
    }

    // Wrong JSON type for boolean & > UINT64_MAX integer rejected
    STUTTO_ASSERT(run_cfg("wrong_bool.json", R"({"enable_pii_redaction": "true"})") == CliParseResult::ERROR_USAGE);
    STUTTO_ASSERT(run_cfg("huge_u32.json", R"({"dpc_threshold_us": 184467440737095516160})") == CliParseResult::ERROR_USAGE);
    STUTTO_ASSERT(run_cfg("float_u32.json", R"({"dpc_threshold_us": 1000.5})") == CliParseResult::ERROR_USAGE);

    // min_fps_threshold out of [10.0, 500.0] FPS rejected before conversion
    STUTTO_ASSERT(run_cfg("tiny_fps.json", R"({"present_threshold_manual": true, "min_fps_threshold": 0.001})") == CliParseResult::ERROR_USAGE);
    STUTTO_ASSERT(run_cfg("huge_fps.json", R"({"present_threshold_manual": true, "min_fps_threshold": 900.0})") == CliParseResult::ERROR_USAGE);

    // Legacy absent present_threshold_manual aligns with GUI (remains auto unless explicitly true)
    {
        const auto f = tmp_dir / "absent_manual.json";
        std::ofstream(f) << R"({"min_fps_threshold": 60.0})";
        const std::string path_s = f.string();
        const char* argv[] = { "stuttometer.exe", "-c", path_s.c_str() };
        CliConfig cfg{};
        std::ostringstream out, err;
        STUTTO_ASSERT(parse_cli_args(3, argv, cfg, out, err) == CliParseResult::OK);
        STUTTO_ASSERT(cfg.present_threshold_manual == false);
    }

    // Explicit null min_fps_threshold stays valid (GUI auto-mode export)
    STUTTO_ASSERT(run_cfg("null_fps.json", R"({"present_threshold_manual": false, "min_fps_threshold": null})") == CliParseResult::OK);

    std::filesystem::remove_all(tmp_dir, ec);
    std::cout << "  -> Phase 3 CLI --config hardening PASSED.\n";
}

int main() {
    try {
        test_pacing_profile_parsing();
        test_rejection_of_invalid_profiles();
        test_high_refresh_alias();
        test_pacing_profile_precedence_over_alias();
        test_precedence_explicit_override();
        test_version_and_self_check();
        test_range_validations();
        test_cli_ranges_table();
        test_help_flags();
        test_manual_threshold_flags();
        test_min_report_severity_flag();
        test_presets_and_cli_flags();
        test_config_file_support();
        test_cli_config_precedence_and_manual_regressions();
        test_process_watcher_lifecycle();
        test_process_watcher_parity();
        test_process_watcher_cadence();
        test_process_watcher_zero_allocation();
        test_cli_balanced_defaults_and_custom_preset_seeding();
        test_process_watcher_etw_won_reconciliation_with_trigger_engine();
        test_process_watcher_reconciliation_and_fast_switch();
        test_process_watcher_h4_ring_and_preferred_pid();
        test_non_finite_double_cli_rejection();
        test_gui_settings_json_config_interop();
        test_utf8_config_path_and_dump_effective_config();
        test_config_u32_overflow_and_negative_rejection();
        test_cli_non_admin_does_not_truncate_or_create_dirs();
        test_config_vblank_floors_and_preset_intact();
        test_phase6_cli_hardening();
        test_phase2_process_watcher_hardening();
        test_phase3_cli_config_hardening();

        std::cout << "\n[ALL CLI ARGS TESTS PASSED]\n";
        return 0;
    } catch (const std::exception& ex) {
        std::cerr << "\n[CLI ARGS TEST FAILED] " << ex.what() << "\n";
        return 1;
    }
}
