#include "test_common.hpp"
#include "stuttometer/json_reporter.hpp"
#include "stuttometer/internal/redaction_utils.hpp"
#include "stuttometer/privilege_utils.hpp"
#include <iostream>
#include <sstream>

static void test_json_serialization_and_deep_redaction() {
    std::cout << "[TEST] Validating JSON Schema v1.0, Audio Counts & Deep PII Redaction...\n";

    stuttometer::DiagnosticReport report;
    // Intentionally testing backward compatibility with schema 1.0; JsonReporter honors explicitly set schema_version
    report.schema_version = "1.0";
    report.tool_version = "0.1.0";
    report.timestamp_utc = "2026-08-11T02:50:00.000Z";
    report.window_pre_ms = 250.0;
    report.window_post_ms = 30.0;
    report.present_threshold_ms = 25.0;
    report.total_events = 1500;
    report.event_counts.audio = 3;
    report.etw_events_lost = 0;
    report.etw_buffers_lost = 0;
    report.provider_context.kernel_dpc_active = true;
    report.provider_context.user_dxgkrnl_active = true;
    report.thresholds.dpc_threshold_us = 1000;

    report.trigger.source = stuttometer::TriggerSource::DXGI_PRESENT_STUTTER;
    report.trigger.trigger_timestamp_qpc = 1000000000;
    report.trigger.duration_ms = 48.5;
    report.trigger.target_pid = 7788;
    report.trigger.target_tid = 9911;
    report.target_process = "ConfidentialGame.exe";

    stuttometer::Diagnosis diag;
    diag.rank = 1;
    diag.hypothesis = "dpc_isr_spike";
    diag.confidence = 0.88;
    diag.summary = "Critical thread 9911 stalled. A driver executed a single DPC routine for 3.42ms on Core 4.";
    diag.factors = { 0.85, 1.0, 0.95 };

    stuttometer::EvidenceItem ev;
    ev.event_type = "DPC";
    ev.driver_module = "nvlddmkm.sys";
    ev.routine_address = "0xFFFFF8012A34B100";
    ev.duration_us = 3420;
    ev.cpu_core = 4;
    ev.offset_from_trigger_ms = -4.2;
    ev.extra_info = "Resumed TID 9911 after 3.4ms";
    diag.evidence.push_back(ev);

    report.diagnoses.push_back(diag);

    stuttometer::JsonReporter reporter;

    // Test standard plain output
    auto j_plain = reporter.to_json(report, false);
    STUTTO_ASSERT(j_plain["schema_version"] == "1.0");
    STUTTO_ASSERT(j_plain["trigger"]["target_process"] == "ConfidentialGame.exe");
    STUTTO_ASSERT(j_plain["trigger"]["target_pid"] == 7788);
    STUTTO_ASSERT(j_plain["trigger"]["duration_ms"] == 48.5);
    STUTTO_ASSERT(j_plain["configuration"].contains("hardware_vblank_ms"));
    STUTTO_ASSERT(j_plain["configuration"]["thresholds"]["dpc_threshold_us"] == 1000);
    STUTTO_ASSERT(j_plain["configuration"]["thresholds"]["smi_severity_threshold_ms"] == 33.3);
    STUTTO_ASSERT(j_plain["configuration"]["thresholds"]["d3d12_pso_threshold_ms"] == 5);
    STUTTO_ASSERT(j_plain["configuration"]["thresholds"]["vram_demoted_threshold_mb"] == 8);
    STUTTO_ASSERT(j_plain["configuration"]["thresholds"]["mem_alloc_threshold_mb"] == 16);
    STUTTO_ASSERT(j_plain["configuration"]["thresholds"]["mem_trim_threshold_mb"] == 4);
    STUTTO_ASSERT(j_plain["configuration"]["thresholds"]["mem_physical_latency_us"] == 1000);
    STUTTO_ASSERT(j_plain["configuration"]["active_providers"]["kernel_dpc"] == true);
    STUTTO_ASSERT(j_plain["configuration"]["active_providers"]["user_dxgkrnl"] == true);
    STUTTO_ASSERT(j_plain["configuration"]["active_providers"].contains("kernel_pagefault"));
    STUTTO_ASSERT(j_plain["configuration"]["active_providers"].contains("user_processor_power"));
    STUTTO_ASSERT(j_plain["configuration"]["active_providers"].contains("user_antimalware"));
    STUTTO_ASSERT(j_plain["configuration"]["active_providers"].contains("user_d3d12"));
    STUTTO_ASSERT(j_plain["configuration"]["active_providers"].contains("user_vram_paging"));
    STUTTO_ASSERT(j_plain["configuration"]["active_providers"].contains("kernel_memory"));
    STUTTO_ASSERT(j_plain["statistics"]["events_by_category"]["AUDIO"] == 3);
    STUTTO_ASSERT(j_plain["statistics"]["events_by_category"].contains("PAGE_FAULT"));
    STUTTO_ASSERT(j_plain["statistics"]["events_by_category"].contains("THERMAL_THROTTLE"));
    STUTTO_ASSERT(j_plain["statistics"]["events_by_category"].contains("ANTIMALWARE_SCAN"));
    STUTTO_ASSERT(j_plain["statistics"]["events_by_category"].contains("D3D12_PSO_CREATE"));
    STUTTO_ASSERT(j_plain["statistics"]["events_by_category"].contains("DXGKRNL_VRAM_PAGING"));
    STUTTO_ASSERT(j_plain["statistics"]["events_by_category"].contains("MEM_VIRTUAL_ALLOC"));
    STUTTO_ASSERT(j_plain["statistics"]["events_by_category"].contains("MEM_WORKING_SET_TRIM"));
    STUTTO_ASSERT(j_plain["statistics"]["events_by_category"].contains("MEM_PHYSICAL_ALLOC"));
    STUTTO_ASSERT(j_plain["statistics"].contains("in_flight_insertion_failures"));
    STUTTO_ASSERT(j_plain["statistics"].contains("ring_buffer_extraction_drops"));
    STUTTO_ASSERT(j_plain["statistics"].contains("ring_buffer_producer_drops"));
    STUTTO_ASSERT(j_plain["diagnoses"][0]["evidence"][0]["routine_address"] == "0xFFFFF8012A34B100");
    STUTTO_ASSERT(j_plain["diagnoses"][0]["evidence"][0]["extra_info"] == "Resumed TID 9911 after 3.4ms");
    std::cout << "  -> Plain JSON Schema v1.0 and Audio category counting PASSED.\n";

    // Test redacted JSON output (remapped numeric IDs, preserved module/game names & routine addresses)
    auto j_redacted = reporter.to_json(report, true);
    STUTTO_ASSERT(j_redacted["configuration"]["redacted"] == true);
    STUTTO_ASSERT(j_redacted["trigger"]["target_process"] == "ConfidentialGame.exe");
    STUTTO_ASSERT(j_redacted["trigger"]["target_pid"] == 1);
    STUTTO_ASSERT(j_redacted["trigger"]["target_tid"] == 2);
    STUTTO_ASSERT(j_redacted["diagnoses"][0]["evidence"][0]["driver_module"] == "nvlddmkm.sys");
    STUTTO_ASSERT(j_redacted["diagnoses"][0]["evidence"][0]["routine_address"] == "0xFFFFF8012A34B100");
    // Summary and Evidence extra_info must have TID 9911 remapped to 2 (not 9911)
    const std::string red_summary = j_redacted["diagnoses"][0]["summary"];
    STUTTO_ASSERT(red_summary.find("9911") == std::string::npos);
    STUTTO_ASSERT(red_summary.find("2") != std::string::npos);
    const std::string red_extra = j_redacted["diagnoses"][0]["evidence"][0]["extra_info"];
    STUTTO_ASSERT(red_extra.find("9911") == std::string::npos);
    STUTTO_ASSERT(red_extra.find("2") != std::string::npos);
    std::cout << "  -> Deep Redacted JSON sanitization validation PASSED.\n";

    // Test console summary deep redaction
    std::stringstream ss_redacted;
    reporter.print_console_summary(report, ss_redacted, true);
    const std::string console_str = ss_redacted.str();
    STUTTO_ASSERT(console_str.find("Process_REDACTED") != std::string::npos);
    STUTTO_ASSERT(console_str.find("ConfidentialGame.exe") == std::string::npos);
    STUTTO_ASSERT(console_str.find("7788") == std::string::npos);
    STUTTO_ASSERT(console_str.find("9911") == std::string::npos);
    STUTTO_ASSERT(console_str.find("driver_REDACTED.sys") != std::string::npos);
    STUTTO_ASSERT(console_str.find("nvlddmkm.sys") == std::string::npos);
    STUTTO_ASSERT(console_str.find("0xREDACTED") != std::string::npos);
    STUTTO_ASSERT(console_str.find("0xFFFFF8012A34B100") == std::string::npos);
    std::cout << "  -> Deep Redacted Console Summary sanitization validation PASSED.\n";
}

static void test_digit_boundary_tid_redaction() {
    std::cout << "[TEST] Validating Digit-Boundary TID Redaction (non-corruption of numbers containing TID digits)...\n";

    stuttometer::DiagnosticReport report;
    report.trigger.source = stuttometer::TriggerSource::DXGI_PRESENT_STUTTER;
    report.trigger.target_pid = 4444;
    report.trigger.target_tid = 12; // Short 2-digit TID
    report.target_process = "Game.exe";

    stuttometer::Diagnosis diag;
    diag.rank = 1;
    diag.hypothesis = "context_switch_interference";
    diag.summary = "Thread 12 (Thread-12) blocked for 12.5ms while reading 12000 bytes with latency 3.12ms from address 9124 after 51234 ticks (offset: -12ms, driver 0xFFFFF801000012FF, routine 0x12ABCD00).";
    report.diagnoses.push_back(diag);

    stuttometer::JsonReporter reporter;
    auto j_redacted = reporter.to_json(report, true);

    const std::string red_summary = j_redacted["diagnoses"][0]["summary"];
    // "Thread 12 " -> "Thread 2 "
    STUTTO_ASSERT(red_summary.find("Thread 2") != std::string::npos);
    // "Thread-12" -> "Thread-2"
    STUTTO_ASSERT(red_summary.find("Thread-2") != std::string::npos);
    // "offset: -12ms" -> must NOT become "offset: -REDACTEDms"
    STUTTO_ASSERT(red_summary.find("-12ms") != std::string::npos);
    // "12.5ms" -> must NOT become "REDACTED.5ms"
    STUTTO_ASSERT(red_summary.find("12.5ms") != std::string::npos);
    // "3.12ms" -> must NOT become "3.REDACTEDms"
    STUTTO_ASSERT(red_summary.find("3.12ms") != std::string::npos);
    // "12000 bytes" -> must NOT become "REDACTED000 bytes"
    STUTTO_ASSERT(red_summary.find("12000 bytes") != std::string::npos);
    // "9124" -> must NOT become "9REDACTED4"
    STUTTO_ASSERT(red_summary.find("9124") != std::string::npos);
    // "51234" -> must NOT become "5REDACTED34"
    STUTTO_ASSERT(red_summary.find("51234") != std::string::npos);
    // "0xFFFFF801000012FF" -> must NOT become "0xFFFFF8010000REDACTEDFF"
    STUTTO_ASSERT(red_summary.find("0xFFFFF801000012FF") != std::string::npos);
    // "0x12ABCD00" -> must NOT become "0xREDACTEDABCD00"
    STUTTO_ASSERT(red_summary.find("0x12ABCD00") != std::string::npos);

    std::cout << "  -> Digit-boundary, negative number, and hex-address TID redaction PASSED.\n";
}

static void test_audio_glitch_json_serialization() {
    std::cout << "[TEST] Validating Audio Glitch Trigger JSON Serialization...\n";

    stuttometer::DiagnosticReport report;
    report.trigger.source = stuttometer::TriggerSource::AUDIO_GLITCH;
    report.trigger.glitch_count = 5;
    report.trigger.target_pid = 1234;
    report.target_process = "audiodg.exe";

    stuttometer::JsonReporter reporter;
    auto j = reporter.to_json(report, false);

    STUTTO_ASSERT(j["trigger"]["source"] == "AUDIO_GLITCH");
    STUTTO_ASSERT(j["trigger"]["glitch_count"] == 5);
    STUTTO_ASSERT(j["trigger"]["duration_ms"] == 0.0);

    std::cout << "  -> Audio Glitch trigger fields serialized correctly.\n";
}

static void test_save_to_file_non_ascii_path() {
    std::cout << "[TEST] Validating save_to_file with non-ASCII / Unicode paths...\n";

    stuttometer::DiagnosticReport report;
    report.schema_version = "1.0";
    report.tool_version = "0.1.0";
    report.target_process = "UnicodeTest.exe";

    stuttometer::JsonReporter reporter;

    // Test with std::filesystem::path containing non-ASCII / accented characters
    const std::filesystem::path utf8_dir = std::filesystem::temp_directory_path() / "stutto_árvíztűrő_test";
    const std::filesystem::path file_path = utf8_dir / "report_tést.json";

    struct DirCleanupGuard {
        std::filesystem::path dir;
        ~DirCleanupGuard() {
            std::error_code ec;
            std::filesystem::remove_all(dir, ec);
        }
    } dir_guard{ utf8_dir };

    std::error_code ec;
    std::filesystem::create_directories(utf8_dir, ec);

    STUTTO_ASSERT(reporter.save_to_file(report, file_path, false));
    STUTTO_ASSERT(std::filesystem::exists(file_path));
    STUTTO_ASSERT(std::filesystem::file_size(file_path) > 10);

    std::cout << "  -> Non-ASCII / Unicode file path save PASSED.\n";
}

static void test_path_and_username_pii_redaction() {
    std::cout << "[TEST] Validating Windows file path and username PII redaction...\n";

    stuttometer::DiagnosticReport report;
    report.trigger.source = stuttometer::TriggerSource::DXGI_PRESENT_STUTTER;
    report.trigger.target_pid = 5555;
    report.trigger.target_tid = 8888;
    report.target_process = "Game.exe";

    stuttometer::Diagnosis diag;
    diag.rank = 1;
    diag.hypothesis = "disk_io_stall";
    diag.summary = "I/O stall reading C:\\Users\\Administrator\\Saved Games\\save.dat on TID 8888 (path D:\\Games\\Steam\\steam.exe and \\\\NAS\\Share\\data.bin).";
    
    stuttometer::EvidenceItem ev;
    ev.event_type = "DISK";
    ev.extra_info = "Accessing file \"C:\\Program Files\\Game\\level1.pak\" took 35ms";
    diag.evidence.push_back(ev);
    report.diagnoses.push_back(diag);

    stuttometer::JsonReporter reporter;
    auto j_redacted = reporter.to_json(report, true);

    const std::string red_summary = j_redacted["diagnoses"][0]["summary"];
    // Drive letter paths and UNC paths must be replaced with [PATH_REDACTED]
    STUTTO_ASSERT(red_summary.find("C:\\Users\\Administrator\\Saved Games\\save.dat") == std::string::npos);
    STUTTO_ASSERT(red_summary.find("D:\\Games\\Steam\\steam.exe") == std::string::npos);
    STUTTO_ASSERT(red_summary.find("\\\\NAS\\Share\\data.bin") == std::string::npos);
    STUTTO_ASSERT(red_summary.find("[PATH_REDACTED]") != std::string::npos);

    const std::string red_extra = j_redacted["diagnoses"][0]["evidence"][0]["extra_info"];
    STUTTO_ASSERT(red_extra.find("C:\\Program Files\\Game\\level1.pak") == std::string::npos);
    STUTTO_ASSERT(red_extra.find("[PATH_REDACTED]") != std::string::npos);

    std::cout << "  -> Windows file path and username PII redaction PASSED.\n";
}

static void test_secondary_tid_and_pid_redaction() {
    std::cout << "[TEST] Validating secondary context-switch TID and PID PII redaction...\n";

    stuttometer::DiagnosticReport report;
    report.trigger.source = stuttometer::TriggerSource::DXGI_PRESENT_STUTTER;
    report.trigger.target_pid = 4000;
    report.trigger.target_tid = 8000;
    report.target_process = "Game.exe";

    stuttometer::Diagnosis diag;
    diag.rank = 1;
    diag.hypothesis = "context_switch_interference";
    diag.summary = "Critical thread 8000 was involuntarily preempted on Core 2 (switched to TID 9999, PID 1234).";

    stuttometer::EvidenceItem ev;
    ev.event_type = "CSWITCH";
    ev.driver_module = "ntoskrnl.exe";
    ev.routine_address = "0x0000000000000000";
    ev.duration_us = 25000;
    ev.cpu_core = 2;
    ev.secondary_tid = 9999;
    ev.secondary_pid = 1234;
    ev.extra_info = "Preempted TID 8000 for TID 9999 (prev PID 1234)";
    diag.evidence.push_back(ev);
    report.diagnoses.push_back(diag);

    stuttometer::JsonReporter reporter;
    auto j_redacted = reporter.to_json(report, true);

    const std::string red_summary = j_redacted["diagnoses"][0]["summary"];
    // Target 8000 must be redacted
    STUTTO_ASSERT(red_summary.find("8000") == std::string::npos);
    // Secondary TID 9999 and PID 1234 must be remapped (8000->2, 1234->3, 9999->5)
    STUTTO_ASSERT(red_summary.find("9999") == std::string::npos);
    STUTTO_ASSERT(red_summary.find("1234") == std::string::npos);
    STUTTO_ASSERT(red_summary.find("thread 2") != std::string::npos);
    STUTTO_ASSERT(red_summary.find("TID 5, PID 3") != std::string::npos);

    const std::string red_extra = j_redacted["diagnoses"][0]["evidence"][0]["extra_info"];
    STUTTO_ASSERT(red_extra.find("8000") == std::string::npos);
    STUTTO_ASSERT(red_extra.find("9999") == std::string::npos);
    STUTTO_ASSERT(red_extra.find("1234") == std::string::npos);
    STUTTO_ASSERT(red_extra.find("TID 2 for TID 5 (prev PID 3)") != std::string::npos);

    std::cout << "  -> Secondary TID/PID deep redaction PASSED.\n";
}

static void test_case_insensitive_tid_and_pid_redaction() {
    std::cout << "[TEST] Validating case-insensitive TID, PID, and Thread marker redaction...\n";

    stuttometer::DiagnosticReport report;
    report.trigger.source = stuttometer::TriggerSource::DXGI_PRESENT_STUTTER;
    report.trigger.target_pid = 4000;
    report.trigger.target_tid = 8000;
    report.target_process = "Game.exe";

    stuttometer::Diagnosis diag;
    diag.rank = 1;
    diag.hypothesis = "context_switch_interference";
    diag.summary = "Interference from Thread 5555 and pid 7777 during frame.";

    stuttometer::EvidenceItem ev;
    ev.event_type = "CSWITCH";
    ev.extra_info = "tid 5555 preempted tid 8000 on core 1";
    diag.evidence.push_back(ev);
    report.diagnoses.push_back(diag);

    stuttometer::JsonReporter reporter;
    auto j_redacted = reporter.to_json(report, true);

    const std::string red_summary = j_redacted["diagnoses"][0]["summary"];
    STUTTO_ASSERT(red_summary.find("5555") == std::string::npos);
    STUTTO_ASSERT(red_summary.find("7777") == std::string::npos);

    const std::string red_extra = j_redacted["diagnoses"][0]["evidence"][0]["extra_info"];
    STUTTO_ASSERT(red_extra.find("5555") == std::string::npos);
    STUTTO_ASSERT(red_extra.find("8000") == std::string::npos);

    std::cout << "  -> Case-insensitive TID/PID redaction PASSED.\n";
}

static void test_comprehensive_pii_path_redaction() {
    std::cout << "[TEST] Validating comprehensive PII path redaction suite...\n";

    stuttometer::JsonReporter reporter;

    auto test_redaction = [&](std::string_view input, std::string_view expected) {
        stuttometer::DiagnosticReport report;
        report.trigger.source = stuttometer::TriggerSource::DXGI_PRESENT_STUTTER;
        report.target_process = "Game.exe";
        stuttometer::Diagnosis diag;
        diag.summary = std::string(input);
        report.diagnoses.push_back(diag);

        auto j_redacted = reporter.to_json(report, true);
        const std::string red_summary = j_redacted["diagnoses"][0]["summary"];
        if (red_summary != expected) {
            std::cerr << "Redaction mismatch!\nInput:    " << input 
                      << "\nExpected: " << expected 
                      << "\nActual:   " << red_summary << "\n";
        }
        STUTTO_ASSERT(red_summary == expected);
    };

    // 1. Path at end of string without space or punctuation
    test_redaction("Stall in C:\\Game\\game.exe", "Stall in [PATH_REDACTED]");

    // 2. Directory-only path with space
    test_redaction("Stall in C:\\Program Files", "Stall in [PATH_REDACTED]");
    test_redaction("Stall in C:\\Users\\Admin User", "Stall in [PATH_REDACTED]");

    // 3. Path with consecutive spaces
    test_redaction("File: C:\\Program  Files\\game.exe", "File: [PATH_REDACTED]");

    // 4. Path with spaces in directory and filename
    test_redaction("Loading C:\\Program Files\\My Game\\bin\\game app.exe", "Loading [PATH_REDACTED]");

    // 5. Long path exceeding 128 characters / MAX_PATH (asserts zero tail leakage on long paths)
    test_redaction(
        "Asset C:\\Users\\Administrator\\Documents\\My Game Project\\Assets\\Textures\\Environments\\Level3\\Final\\Optimized\\level3_env_final_v2_diffuse.png",
        "Asset [PATH_REDACTED]"
    );

    // 6. Path followed by semicolon and text
    test_redaction("Loaded C:\\Users\\Admin User\\save.dat; status OK", "Loaded [PATH_REDACTED]; status OK");
    test_redaction("Loaded C:\\Users\\Admin User\\save.dat; TID 8888", "Loaded [PATH_REDACTED]; TID 1");

    // 7. Path followed by unquoted prose without delimiter (conservative over-redaction)
    test_redaction("Interference from C:\\Users\\Admin\\file.dat on TID 8888", "Interference from [PATH_REDACTED]");

    // 8. Path containing keywords in directory/filename
    test_redaction("Data at C:\\Program Files\\My Game\\data for windows.bin", "Data at [PATH_REDACTED]");
    test_redaction("Saved at C:\\Users\\Admin\\Saved Games\\Save and Load\\slot1.dat", "Saved at [PATH_REDACTED]");

    // 9. Path containing balanced parentheses
    test_redaction("Binary at C:\\Program Files (x86)\\Game\\file.exe", "Binary at [PATH_REDACTED]");

    // 10. Path inside parenthetical
    test_redaction("Stall (path D:\\Games\\Steam\\steam.exe)", "Stall (path [PATH_REDACTED])");

    // 11. Quoted path
    test_redaction("Accessing \"C:\\Program Files\\Game\\level1.pak\"", "Accessing \"[PATH_REDACTED]\"");

    // 12. Backtick path
    test_redaction("Accessing `C:\\Game\\data.pak`", "Accessing `[PATH_REDACTED]`");

    // 13. Single-quoted path
    test_redaction("Accessing 'C:\\Game\\data.pak'", "Accessing '[PATH_REDACTED]'");

    // 14. Unterminated quoted path (fallback to unquoted rules without leakage)
    test_redaction("Error opening \"C:\\Users\\Admin\\file.dat", "Error opening [PATH_REDACTED]");

    // 15. UNC path with spaces
    test_redaction("Network read \\\\NAS\\My Share\\data.bin", "Network read [PATH_REDACTED]");

    // 16. Path followed by comma
    test_redaction("Reading C:\\dir\\file.dat, more text", "Reading [PATH_REDACTED], more text");

    // 17. Negative prose test cases (must NOT be redacted)
    test_redaction("Ratio 16:9 or Note: test", "Ratio 16:9 or Note: test");
    test_redaction("Volume C: not found", "Volume C: not found");
    test_redaction("Update on Tuesday", "Update on Tuesday");
    test_redaction("Files and folders", "Files and folders");
    test_redaction("See https://aka.ms/stuttometer for help", "See https://aka.ms/stuttometer for help");
    test_redaction("Visit http://example.com/page.html for details", "Visit http://example.com/page.html for details");

    // 18. Extended length path
    test_redaction("Extended path \\\\?\\C:\\Users\\Administrator\\game.exe", "Extended path [PATH_REDACTED]");

    // 19. Multi-line quoted string does not cross line boundaries
    test_redaction("Error 'C:\\Users\\Admin\\file.dat\nNext 'line'", "Error [PATH_REDACTED]\nNext 'line'");

    std::cout << "  -> Comprehensive PII path redaction suite PASSED.\n";
}

static void test_schema_1_5_report_and_event_context() {
    std::cout << "[TEST] Validating Default Schema 1.6, Fallback Literal & EventContext Shape...\n";
    stuttometer::JsonReporter reporter;

    // 1. Default-constructed report
    stuttometer::DiagnosticReport default_report;
    STUTTO_ASSERT(default_report.schema_version == "1.6");
    auto j_default = reporter.to_json(default_report, false);
    STUTTO_ASSERT(j_default["schema_version"] == "1.6");
    STUTTO_ASSERT(j_default["statistics"].contains("etw_events_lost_since_last_trigger"));
    STUTTO_ASSERT(j_default["statistics"].contains("etw_buffers_lost_since_last_trigger"));
    STUTTO_ASSERT(j_default.contains("event_context"));
    STUTTO_ASSERT(j_default["event_context"]["classification"] == "UNCLASSIFIED");
    STUTTO_ASSERT(j_default["event_context"]["confidence"] == 0.0);
    STUTTO_ASSERT(j_default["event_context"]["policy_applied"] == false);
    STUTTO_ASSERT(j_default["event_context"]["signals"]["post_frame_samples"] == 0);
    STUTTO_ASSERT(j_default["event_context"]["signals"].contains("disk_post_count"));
    STUTTO_ASSERT(j_default["event_context"]["signals"].contains("voluntary_available"));

    // 2. Empty schema_version fallback literal
    stuttometer::DiagnosticReport empty_schema_report;
    empty_schema_report.schema_version = "";
    auto j_empty = reporter.to_json(empty_schema_report, false);
    STUTTO_ASSERT(j_empty["schema_version"] == "1.6");

    // 2b. Schema 1.6 additive fields & --redact-addresses
    {
        stuttometer::DiagnosticReport audio_rep;
        audio_rep.trigger.source = stuttometer::TriggerSource::AUDIO_GLITCH;
        audio_rep.trigger.glitch_count = 3;
        audio_rep.trigger.audio_origin_pid = 7777;
        audio_rep.provider_context.etw_events_lost_delta = 4;
        audio_rep.provider_context.etw_buffers_lost_delta = 1;
        auto j_audio = reporter.to_json(audio_rep, false);
        STUTTO_ASSERT(j_audio["trigger"]["audio_origin_pid"] == 7777);
        STUTTO_ASSERT(j_audio["statistics"]["etw_events_lost_since_last_trigger"] == 4);
        STUTTO_ASSERT(j_audio["statistics"]["etw_buffers_lost_since_last_trigger"] == 1);

        stuttometer::DiagnosticReport dwm_rep;
        dwm_rep.trigger.source = stuttometer::TriggerSource::DWM_GLITCH;
        dwm_rep.trigger.duration_ms = 20.0;
        dwm_rep.trigger.glitch_count = 4;
        auto j_dwm = reporter.to_json(dwm_rep, false);
        STUTTO_ASSERT(j_dwm["trigger"]["glitch_count"] == 4);

        stuttometer::DiagnosticReport addr_rep;
        stuttometer::Diagnosis diag;
        stuttometer::EvidenceItem ev;
        ev.event_type = "DPC";
        ev.driver_module = "nvlddmkm.sys";
        ev.routine_address = "0xFFFFF80112345678";
        diag.evidence.push_back(ev);
        addr_rep.diagnoses.push_back(diag);
        stuttometer::JsonReporter addr_redactor(true);
        auto j_redacted_addr = addr_redactor.to_json(addr_rep, true);
        STUTTO_ASSERT(j_redacted_addr["diagnoses"][0]["evidence"][0]["routine_address"] == "0x0000000000000000");
    }

    // 3. Populated event_context with GAMEPLAY, STATE_TRANSITION, and LOADING_SCREEN enum values
    stuttometer::DiagnosticReport pop_report;
    pop_report.event_context.classification = stuttometer::EventContextClass::GAMEPLAY;
    pop_report.event_context.confidence = 0.95;
    pop_report.event_context.impulse_confirmed = true;
    auto j_gameplay = reporter.to_json(pop_report, false);
    STUTTO_ASSERT(j_gameplay["event_context"]["classification"] == "GAMEPLAY");
    STUTTO_ASSERT(j_gameplay["event_context"]["confidence"] == 0.95);
    STUTTO_ASSERT(j_gameplay["event_context"]["signals"]["impulse_confirmed"] == true);

    pop_report.event_context.classification = stuttometer::EventContextClass::STATE_TRANSITION;
    auto j_transition = reporter.to_json(pop_report, false);
    STUTTO_ASSERT(j_transition["event_context"]["classification"] == "STATE_TRANSITION");

    pop_report.event_context.classification = stuttometer::EventContextClass::LOADING_SCREEN;
    auto j_loading = reporter.to_json(pop_report, false);
    STUTTO_ASSERT(j_loading["event_context"]["classification"] == "LOADING_SCREEN");

    std::cout << "  -> Schema 1.6 & EventContext Shape in test_json_schema PASSED.\n";
}

static void test_short_username_prose_guard() {
    std::cout << "[TEST] Verifying short (<= 3 char) Windows username prose redaction guard...\n";
    // 2-char username ("ms"): prose "45.0 ms" must NOT be corrupted, while C:\Users\ms\... path is still redacted.
    STUTTO_ASSERT(
        stuttometer::redact_paths_and_usernames_in_text_with_user("Stall 45.0 ms in C:\\Users\\ms\\game.exe", "ms")
        == "Stall 45.0 ms in [PATH_REDACTED]"
    );
    // 3-char username ("gpu"): standalone "GPU" in prose must NOT be corrupted.
    STUTTO_ASSERT(
        stuttometer::redact_paths_and_usernames_in_text_with_user("GPU stall 30.0 ms", "gpu")
        == "GPU stall 30.0 ms"
    );
    // 4-char username ("Alex"): standalone prose match IS still redacted.
    STUTTO_ASSERT(
        stuttometer::redact_paths_and_usernames_in_text_with_user("User Alex hit stall", "Alex")
        == "User REDACTED hit stall"
    );
    std::cout << "  -> Short username prose redaction guard PASSED.\n";
}

static void test_console_summary_masks_driver_tokens_in_summary() {
    std::cout << "[TEST] Verifying print_console_summary masks .sys & driver_module tokens in diag.summary (C3-2)...\n";

    stuttometer::DiagnosticReport report{};
    report.target_process = "Game.exe";
    report.trigger.duration_ms = 42.0;

    stuttometer::Diagnosis diag{};
    diag.hypothesis = "dpc_isr_spike";
    diag.confidence = 0.85;
    diag.summary = "DPC in nvlddmkm.sys and ndis.SYS via d3d12.dll.";

    stuttometer::EvidenceItem ev1{};
    ev1.event_type = "DPC";
    ev1.driver_module = "nvlddmkm.sys";
    ev1.routine_address = "0xFFFFF80112345678";
    diag.evidence.push_back(ev1);

    stuttometer::EvidenceItem ev2{};
    ev2.event_type = "DPC";
    ev2.driver_module = "d3d12.dll";
    diag.evidence.push_back(ev2);
    report.diagnoses.push_back(diag);

    stuttometer::JsonReporter reporter;

    // Redacted console summary masks all driver/module tokens while preserving sentence punctuation
    std::ostringstream ss_redacted;
    reporter.print_console_summary(report, ss_redacted, /*redact=*/true);
    const std::string out_r = ss_redacted.str();
    STUTTO_ASSERT(out_r.find("nvlddmkm.sys") == std::string::npos);
    STUTTO_ASSERT(out_r.find("ndis.SYS") == std::string::npos);
    STUTTO_ASSERT(out_r.find("d3d12.dll") == std::string::npos);
    STUTTO_ASSERT(out_r.find("driver_REDACTED.sys") != std::string::npos);
    STUTTO_ASSERT(out_r.find("module_REDACTED.") != std::string::npos);

    // Unredacted console summary preserves driver tokens
    std::ostringstream ss_plain;
    reporter.print_console_summary(report, ss_plain, /*redact=*/false);
    const std::string out_p = ss_plain.str();
    STUTTO_ASSERT(out_p.find("nvlddmkm.sys") != std::string::npos);
    STUTTO_ASSERT(out_p.find("ndis.SYS") != std::string::npos);
    STUTTO_ASSERT(out_p.find("d3d12.dll") != std::string::npos);

    // to_json(..., redact=true) preserves driver module names for offline replayability (AGENTS.md §4)
    const auto j = reporter.to_json(report, /*redact=*/true);
    const std::string j_sum = j["diagnoses"][0]["summary"].get<std::string>();
    STUTTO_ASSERT(j_sum.find("nvlddmkm.sys") != std::string::npos);
    STUTTO_ASSERT(j_sum.find("ndis.SYS") != std::string::npos);
    STUTTO_ASSERT(j["diagnoses"][0]["evidence"][0]["driver_module"] == "nvlddmkm.sys");

    std::cout << "  -> Console summary driver token masking (C3-2) PASSED.\n";
}

static void test_apostrophe_in_path_redaction() {
    std::cout << "[TEST] Verifying embedded apostrophes in paths during redaction (C3-4)...\n";

    STUTTO_ASSERT(
        stuttometer::redact_paths_and_usernames_in_text_with_user(
            "Stall in C:\\Users\\O'Brien\\Documents\\save.dat", "O'Brien")
        == "Stall in [PATH_REDACTED]"
    );
    STUTTO_ASSERT(
        stuttometer::redact_paths_and_usernames_in_text_with_user(
            "Loaded C:\\Games\\Baldur's Gate 3\\bin\\bg3.exe; status OK", "TestUser")
        == "Loaded [PATH_REDACTED]; status OK"
    );
    STUTTO_ASSERT(
        stuttometer::redact_paths_and_usernames_in_text_with_user(
            "Read C:\\Users\\James'\\save.dat, done", "James")
        == "Read [PATH_REDACTED], done"
    );
    STUTTO_ASSERT(
        stuttometer::redact_paths_and_usernames_in_text_with_user(
            "Accessing 'C:\\Users\\O'Brien\\Baldur's Gate 3\\save.dat' failed", "O'Brien")
        == "Accessing '[PATH_REDACTED]' failed"
    );
    STUTTO_ASSERT(
        stuttometer::redact_paths_and_usernames_in_text_with_user(
            "Accessing 'C:\\Users\\James'\\save.dat' ok", "James")
        == "Accessing '[PATH_REDACTED]' ok"
    );

    std::cout << "  -> Embedded apostrophe path redaction (C3-4) PASSED.\n";
}

static void test_invalid_utf8_does_not_throw() {
    std::cout << "[TEST] Verifying JsonReporter::to_json_string handles invalid UTF-8 via replacement (C3-6)...\n";

    stuttometer::DiagnosticReport report{};
    report.target_process = "Bad\xFF\xFEName.exe";
    stuttometer::Diagnosis diag{};
    diag.hypothesis = "dpc_isr_spike";
    diag.summary = "Corrupt \xFF\xFE summary";
    report.diagnoses.push_back(diag);

    stuttometer::JsonReporter reporter;
    const std::string dumped = reporter.to_json_string(report, false, 2);
    const auto parsed = nlohmann::json::parse(dumped);
    STUTTO_ASSERT(parsed["trigger"]["target_process"].get<std::string>().find("Name.exe") != std::string::npos);
    STUTTO_ASSERT(parsed["diagnoses"][0]["summary"].get<std::string>().find("summary") != std::string::npos);

    std::cout << "  -> JsonReporter invalid UTF-8 replacement (C3-6) PASSED.\n";
}

static void test_redact_addresses_scrubs_base_hex_in_extra_info() {
    std::cout << "[TEST] Verifying redact_addresses scrubs (Base 0x...) in ev.extra_info (C3-12)...\n";

    stuttometer::DiagnosticReport report{};
    stuttometer::Diagnosis diag{};
    diag.hypothesis = "virtual_alloc_stall";
    stuttometer::EvidenceItem ev{};
    ev.event_type = "MEM_VIRTUAL_ALLOC";
    ev.extra_info = "VirtualAlloc 32MB (Base 0x00007FF6A1230000) and (Base 0XDEADBEEF) tag 0x1234";
    diag.evidence.push_back(ev);
    report.diagnoses.push_back(diag);

    const std::string expected_scrubbed =
        "VirtualAlloc 32MB (Base 0x0000000000000000) and (Base 0x0000000000000000) tag 0x1234";

    stuttometer::JsonReporter redactor(true);
    STUTTO_ASSERT(redactor.to_json(report, true)["diagnoses"][0]["evidence"][0]["extra_info"] == expected_scrubbed);
    STUTTO_ASSERT(redactor.to_json(report, false)["diagnoses"][0]["evidence"][0]["extra_info"] == expected_scrubbed);

    stuttometer::JsonReporter standard(false);
    const std::string kept = standard.to_json(report, true)["diagnoses"][0]["evidence"][0]["extra_info"].get<std::string>();
    STUTTO_ASSERT(kept.find("(Base 0x00007FF6A1230000)") != std::string::npos);

    std::cout << "  -> Base hex address scrubbing in extra_info (C3-12) PASSED.\n";
}

static void test_redact_diagnosis_summary_contract() {
    std::cout << "[TEST] Verifying redact_diagnosis_summary masks modules/process without mangling prose...\n";

    stuttometer::DiagnosticReport report{};
    report.target_process = "Game (Beta).exe";
    report.attribution_process = "hal.dll (System)";
    report.trigger.target_pid = 4242;

    stuttometer::Diagnosis diag{};
    diag.hypothesis = "dpc_isr_spike";
    diag.summary = "System (unresolved driver) hit hal.dll, dwm.exe, dwmcore.dll, nvlddmkm.sys, mm, and Game (Beta).exe on PID 4242";

    stuttometer::EvidenceItem ev1{};
    ev1.driver_module = "dwm.exe / dwmcore.dll";
    stuttometer::EvidenceItem ev2{};
    ev2.driver_module = "ntoskrnl.exe / mm";
    stuttometer::EvidenceItem ev3{};
    ev3.driver_module = "nvlddmkm.sys (System)";
    diag.evidence.push_back(ev1);
    diag.evidence.push_back(ev2);
    diag.evidence.push_back(ev3);
    report.diagnoses.push_back(diag);

    const auto ids = stuttometer::collect_report_ids(report);
    const std::string redacted = stuttometer::redact_diagnosis_summary(report, diag, ids);

    STUTTO_ASSERT(redacted.find("hal.dll") == std::string::npos);
    STUTTO_ASSERT(redacted.find("dwm.exe") == std::string::npos);
    STUTTO_ASSERT(redacted.find("dwmcore.dll") == std::string::npos);
    STUTTO_ASSERT(redacted.find("nvlddmkm.sys") == std::string::npos);
    STUTTO_ASSERT(redacted.find("Game (Beta).exe") == std::string::npos);
    STUTTO_ASSERT(redacted.find("4242") == std::string::npos);
    STUTTO_ASSERT(redacted.find("module_REDACTED") != std::string::npos);
    STUTTO_ASSERT(redacted.find("driver_REDACTED.sys") != std::string::npos);
    STUTTO_ASSERT(redacted.find("Process_REDACTED") != std::string::npos);
    STUTTO_ASSERT(redacted.find("System (unresolved driver)") != std::string::npos);
    STUTTO_ASSERT(redacted.find(", mm,") != std::string::npos);

    // AGENTS.md §4: JsonReporter::to_json(..., redact=true) must still preserve driver and game names
    stuttometer::JsonReporter reporter;
    const auto j = reporter.to_json(report, true);
    STUTTO_ASSERT(j["trigger"]["target_process"] == "Game (Beta).exe");
    STUTTO_ASSERT(j["attribution"]["process"] == "hal.dll (System)");

    std::cout << "  -> redact_diagnosis_summary contract PASSED.\n";
}

static void test_phase5_extended_paths_and_driver_module_sanitization() {
    std::cout << "[TEST] Verifying Phase 5 extended path redaction & ev.driver_module sanitization (H-10)...\n";

    auto redact = [](std::string_view s) {
        return stuttometer::redact_paths_and_usernames_in_text_with_user(s, "Alice");
    };

    // Volume GUID (braces), bracketed directory, plural possessive
    STUTTO_ASSERT(redact(R"(Opened \\?\Volume{12345678-1234-1234-1234-1234567890AB}\Users\Alice\save.dat; ok)") ==
                  "Opened [PATH_REDACTED]; ok");
    STUTTO_ASSERT(redact(R"(Loaded C:\Games\Mod [v2.0]\pak.bin; ok)") ==
                  "Loaded [PATH_REDACTED]; ok");
    STUTTO_ASSERT(redact(R"(Loaded C:\Users\Games' saves\slot1.dat; ok)") ==
                  "Loaded [PATH_REDACTED]; ok");

    // Forward-slash UNC vs non-UNC URLs
    STUTTO_ASSERT(redact("Share //nas/share/data.bin; ok") == "Share [PATH_REDACTED]; ok");
    STUTTO_ASSERT(redact("URL https://example.com/path") == "URL https://example.com/path");
    STUTTO_ASSERT(redact("Triple ///notunc/path") == "Triple ///notunc/path");

    // NT prefixes (\DosDevices\ and \Global??\)
    STUTTO_ASSERT(redact(R"(Path \DosDevices\C:\Users\Alice\file.dat; ok)") == "Path [PATH_REDACTED]; ok");
    STUTTO_ASSERT(redact(R"(Path \Global??\C:\Users\Alice\file.dat; ok)") == "Path [PATH_REDACTED]; ok");

    // ev.driver_module sanitization in JsonReporter::to_json
    stuttometer::DiagnosticReport report{};
    report.trigger.target_pid = 4242;
    stuttometer::Diagnosis diag{};
    stuttometer::EvidenceItem ev{};
    ev.driver_module = R"(C:\Users\Alice\custom.sys PID_18420)";
    diag.evidence.push_back(ev);
    report.diagnoses.push_back(diag);

    stuttometer::JsonReporter reporter;
    const auto j = reporter.to_json(report, true);
    const std::string dm = j["diagnoses"][0]["evidence"][0]["driver_module"].get<std::string>();
    STUTTO_ASSERT(dm.find("C:\\Users\\Alice") == std::string::npos);
    STUTTO_ASSERT(dm.find("[PATH_REDACTED]") != std::string::npos);
    STUTTO_ASSERT(dm.find("18420") == std::string::npos);

    std::cout << "  -> Phase 5 extended paths & ev.driver_module sanitization PASSED.\n";
}

static void test_console_summary_degraded_kernel_warning() {
    std::cout << "[TEST] Validating console summary DEGRADED kernel ETW warning (Issue #5)...\n";

    auto make_report = [](const std::string& tier, bool dpc, bool disk, bool cs, bool pf) {
        stuttometer::DiagnosticReport rep{};
        rep.provider_tier = tier;
        rep.provider_context.kernel_dpc_active = dpc;
        rep.provider_context.kernel_disk_active = disk;
        rep.provider_context.kernel_cswitch_active = cs;
        rep.provider_context.kernel_pagefault_active = pf;
        rep.target_process = "SecretGame.exe";
        rep.trigger.target_pid = 4242;
        rep.trigger.target_tid = 9999;
        rep.trigger.duration_ms = 42.0;
        rep.attribution_process = "nvlddmkm.sys";
        rep.attribution_pid = 4242;
        stuttometer::Diagnosis diag{};
        diag.hypothesis = "insufficient_evidence";
        diag.confidence = 0.15;
        diag.summary = "Stall in nvlddmkm.sys for C:\\Users\\Alice\\save.dat on PID 4242";
        rep.diagnoses.push_back(diag);
        return rep;
    };

    auto render = [](const stuttometer::DiagnosticReport& rep, bool redact) {
        stuttometer::JsonReporter reporter;
        std::ostringstream oss;
        reporter.print_console_summary(rep, oss, redact);
        return oss.str();
    };

    // 1. Degraded standard (no CSwitch mention)
    const std::string std_deg = render(make_report("standard", false, false, false, false), false);
    STUTTO_ASSERT(std_deg.find("DEGRADED") != std::string::npos);
    STUTTO_ASSERT(std_deg.find("CSwitch") == std::string::npos);
    STUTTO_ASSERT(std_deg.find("\xE2\x80\x94") == std::string::npos);

    // 2. Degraded full (includes CSwitch)
    const std::string full_deg = render(make_report("full", false, false, false, false), false);
    STUTTO_ASSERT(full_deg.find("DEGRADED") != std::string::npos);
    STUTTO_ASSERT(full_deg.find("CSwitch") != std::string::npos);
    STUTTO_ASSERT(full_deg.find("\xE2\x80\x94") == std::string::npos);

    // 3. Minimal / MINIMAL (no warning)
    STUTTO_ASSERT(render(make_report("minimal", false, false, false, false), false).find("DEGRADED") == std::string::npos);
    STUTTO_ASSERT(render(make_report("MINIMAL", false, false, false, false), false).find("DEGRADED") == std::string::npos);

    // 4. Healthy standard (T, T, F, T) (no warning)
    STUTTO_ASSERT(render(make_report("standard", true, true, false, true), false).find("DEGRADED") == std::string::npos);

    // 5. Degraded full with redaction (still warns, zero PII)
    const std::string red_deg = render(make_report("full", false, false, false, false), true);
    STUTTO_ASSERT(red_deg.find("DEGRADED") != std::string::npos);
    STUTTO_ASSERT(red_deg.find("SecretGame.exe") == std::string::npos);
    STUTTO_ASSERT(red_deg.find("4242") == std::string::npos);
    STUTTO_ASSERT(red_deg.find("9999") == std::string::npos);
    STUTTO_ASSERT(red_deg.find("nvlddmkm.sys") == std::string::npos);
    STUTTO_ASSERT(red_deg.find("Alice") == std::string::npos);
    STUTTO_ASSERT(red_deg.find("save.dat") == std::string::npos);
    STUTTO_ASSERT(red_deg.find("\xE2\x80\x94") == std::string::npos);

    std::cout << "  -> Console summary DEGRADED kernel ETW warning PASSED.\n";
}

static void test_phase7_redaction_and_console_drops() {
    std::cout << "[TEST] Phase 7 JSON/Redaction: NTFS delims, registry/URI, Cyrillic user, producer drops (A-16..A-18, A-45, A-50)...\n";

    // A-16: Unquoted paths containing , ; ) ] } followed by separator
    {
        const std::string p = stuttometer::redact_paths_and_usernames_in_text_with_user(
            "Loaded C:\\Games\\Foo,Bar;Baz)\\Qux]\\Save}\\game.dat ok", "Alice");
        STUTTO_ASSERT(p.find("Foo") == std::string::npos);
        STUTTO_ASSERT(p.find("game.dat") == std::string::npos);
        STUTTO_ASSERT(p.find("[PATH_REDACTED]") != std::string::npos);
    }

    // A-17: \Registry\, HKCU\, /Users/, file://, smb:// (http:// and https:// exempt)
    {
        const std::string reg = stuttometer::redact_paths_and_usernames_in_text_with_user(
            "Key \\Registry\\Machine\\Software\\Secret and HKCU\\Software\\App and /Users/Bob/file.ini", "Bob");
        STUTTO_ASSERT(reg.find("Secret") == std::string::npos);
        STUTTO_ASSERT(reg.find("Software\\App") == std::string::npos);
        STUTTO_ASSERT(reg.find("file.ini") == std::string::npos);

        const std::string uris = stuttometer::redact_paths_and_usernames_in_text_with_user(
            "Open file:///C:/Users/Bob/a.txt or smb://nas/share/b.bin visit https://example.com/docs", "Bob");
        STUTTO_ASSERT(uris.find("a.txt") == std::string::npos);
        STUTTO_ASSERT(uris.find("b.bin") == std::string::npos);
        STUTTO_ASSERT(uris.find("https://example.com/docs") != std::string::npos);
    }

    // A-18: Unicode Cyrillic username case-folding
    {
        const std::string cyr = stuttometer::redact_paths_and_usernames_in_text_with_user(
            "User \xD0\x90\xD0\xBB\xD0\xB5\xD0\xBA\xD1\x81 reported a stall", // "Алекс"
            "\xD0\xB0\xD0\xBB\xD0\xB5\xD0\xBA\xD1\x81"); // "алекс"
        STUTTO_ASSERT(cyr.find("\xD0\x90\xD0\xBB\xD0\xB5\xD0\xBA\xD1\x81") == std::string::npos);
        STUTTO_ASSERT(cyr.find("REDACTED") != std::string::npos);
    }

    // A-45: Single-quoted plural possessive & redact_diagnosis_summary DLL/extensionless masking
    {
        const std::string sq = stuttometer::redact_paths_and_usernames_in_text_with_user(
            "Path 'C:\\Users\\Alice\\Games' Docs\\a.txt' done", "Alice");
        STUTTO_ASSERT(sq.find("a.txt") == std::string::npos);

        stuttometer::DiagnosticReport rep{};
        rep.target_process = "MySecretGame";
        stuttometer::Diagnosis diag{};
        diag.summary = "Stall in MySecretGame inside custom_drv.sys";
        stuttometer::EvidenceItem ev{};
        ev.driver_module = "C:\\Windows\\System32\\drivers\\custom_drv.sys";
        diag.evidence.push_back(ev);
        const std::string masked = stuttometer::redact_diagnosis_summary(rep, diag, {});
        STUTTO_ASSERT(masked.find("MySecretGame") == std::string::npos);
        STUTTO_ASSERT(masked.find("custom_drv.sys") == std::string::npos);
    }

    // A-50: Console summary includes dropped_events + producer_dropped_events and resists hex/showpos
    {
        stuttometer::DiagnosticReport rep{};
        rep.total_events = 100;
        rep.dropped_events = 3;
        rep.producer_dropped_events = 4;
        std::ostringstream oss;
        oss << std::hex << std::showbase << std::showpos;
        stuttometer::JsonReporter reporter;
        reporter.print_console_summary(rep, oss, false);
        const std::string out = oss.str();
        STUTTO_ASSERT(out.find("Drops: 7,") != std::string::npos);
    }

    std::cout << "  -> Phase 7 redaction & console drops PASSED.\n";
}

static void test_capture_mode_in_report_configuration() {
    std::cout << "[TEST] Validating configuration.capture_mode in JsonReporter (redacted & unredacted)...\n";
    stuttometer::JsonReporter reporter;

    stuttometer::DiagnosticReport rep_mon;
    rep_mon.capture_mode = stuttometer::CaptureMode::MONITOR_ALL;
    rep_mon.trigger.source = stuttometer::TriggerSource::DXGI_PRESENT_STUTTER;
    rep_mon.trigger.target_pid = 1234;
    rep_mon.target_process = "Game.exe";
    STUTTO_ASSERT(reporter.to_json(rep_mon, false)["configuration"]["capture_mode"] == "monitor_all");
    STUTTO_ASSERT(reporter.to_json(rep_mon, true)["configuration"]["capture_mode"] == "monitor_all");

    stuttometer::DiagnosticReport rep_tgt;
    rep_tgt.capture_mode = stuttometer::CaptureMode::TARGETED;
    rep_tgt.trigger.source = stuttometer::TriggerSource::DXGI_PRESENT_STUTTER;
    rep_tgt.trigger.target_pid = 5678;
    rep_tgt.target_process = "Game.exe";
    STUTTO_ASSERT(reporter.to_json(rep_tgt, false)["configuration"]["capture_mode"] == "targeted");
    STUTTO_ASSERT(reporter.to_json(rep_tgt, true)["configuration"]["capture_mode"] == "targeted");

    std::cout << "  -> configuration.capture_mode JSON serialization PASSED.\n";
}

int main() {
    std::cout << "=== Stuttometer JSON Schema & Redaction Tests ===\n";
    try {
        test_json_serialization_and_deep_redaction();
        test_digit_boundary_tid_redaction();
        test_secondary_tid_and_pid_redaction();
        test_case_insensitive_tid_and_pid_redaction();
        test_path_and_username_pii_redaction();
        test_comprehensive_pii_path_redaction();
        test_audio_glitch_json_serialization();
        test_save_to_file_non_ascii_path();
        test_schema_1_5_report_and_event_context();
        test_short_username_prose_guard();
        test_console_summary_masks_driver_tokens_in_summary();
        test_apostrophe_in_path_redaction();
        test_invalid_utf8_does_not_throw();
        test_redact_addresses_scrubs_base_hex_in_extra_info();
        test_redact_diagnosis_summary_contract();
        test_phase5_extended_paths_and_driver_module_sanitization();
        test_console_summary_degraded_kernel_warning();
        test_phase7_redaction_and_console_drops();
        test_capture_mode_in_report_configuration();
        std::cout << ">>> All JSON Schema tests PASSED! <<<\n\n";
        return 0;
    } catch (const std::exception& e) {
        std::cerr << "\n[TEST FAILED] Exception: " << e.what() << "\n";
        return 1;
    }
}

