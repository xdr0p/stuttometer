#include "test_common.hpp"
#include "stuttometer/session_bundle.hpp"
#include "stuttometer/version.hpp"

#include <nlohmann/json.hpp>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <vector>

namespace {

stuttometer::DiagnosticReport make_sample_report(uint32_t pid, const std::string& proc_name, double dur_ms) {
    stuttometer::DiagnosticReport rep;
    rep.timestamp_utc = "2026-11-25T01:00:00Z";
    rep.qpc_frequency = 10000000ULL;
    rep.trigger.source = stuttometer::TriggerSource::DXGI_PRESENT_STUTTER;
    rep.trigger.reason = stuttometer::TriggerReason::RELATIVE_SPIKE;
    rep.trigger.target_pid = pid;
    rep.trigger.target_tid = pid + 1;
    rep.trigger.duration_ms = dur_ms;
    rep.trigger.baseline_avg_ms = 5.0;
    rep.trigger.baseline_fps = 200.0;
    rep.trigger.spike_ratio = dur_ms / 5.0;
    rep.target_process = proc_name;
    return rep;
}

std::vector<std::string> read_lines(const std::filesystem::path& path) {
    std::ifstream in(path);
    STUTTO_ASSERT(in.is_open());
    std::vector<std::string> lines;
    std::string line;
    while (std::getline(in, line)) {
        if (!line.empty()) {
            lines.push_back(line);
        }
    }
    return lines;
}

} // namespace

static void test_writer_header_flush_and_reopen() {
    std::cout << "[TEST] Validating SessionBundleWriter header, per-line flush, reopen, and summary...\n";

    const std::filesystem::path test_dir = std::filesystem::temp_directory_path() / "stutto_test_session_bundle_writer";
    std::error_code ec;
    std::filesystem::remove_all(test_dir, ec);
    std::filesystem::create_directories(test_dir, ec);

    const std::filesystem::path bundle_path = test_dir / "session_test.jsonl";

    nlohmann::json cfg = {
        {"provider_tier", "standard"},
        {"output_dir", "C:\\Users\\Alice\\Documents\\Stuttometer"},
        {"session_file", "C:\\Users\\Alice\\session.jsonl"}
    };

    {
        stuttometer::SessionBundleWriter writer;
        STUTTO_ASSERT(writer.open(bundle_path, cfg, /*redact=*/false));
        STUTTO_ASSERT(writer.is_open());
        STUTTO_ASSERT(writer.path() == bundle_path);

        const auto rep1 = make_sample_report(1234, "SkyrimSE.exe", 42.5);
        STUTTO_ASSERT(writer.write_report(rep1, /*redact=*/false));

        // Per-line flush survival: readable on disk before close()
        const auto lines_mid = read_lines(bundle_path);
        STUTTO_ASSERT(lines_mid.size() == 2);

        const auto h = nlohmann::json::parse(lines_mid[0]);
        STUTTO_ASSERT(h["type"] == "header");
        STUTTO_ASSERT(h["bundle_schema"] == "1.0");
        STUTTO_ASSERT(h["tool_version"] == std::string(stuttometer::TOOL_VERSION));
        STUTTO_ASSERT(h.contains("started_utc") && h["started_utc"].is_string());
        STUTTO_ASSERT(h["config_snapshot"]["provider_tier"] == "standard");
        STUTTO_ASSERT(h["config_snapshot"]["output_dir"] == "C:\\Users\\Alice\\Documents\\Stuttometer");

        const auto r1 = nlohmann::json::parse(lines_mid[1]);
        STUTTO_ASSERT(r1["type"] == "report");
        STUTTO_ASSERT(r1["report"]["trigger"]["target_pid"] == 1234);
        STUTTO_ASSERT(r1["report"]["trigger"]["target_process"] == "SkyrimSE.exe");
    }

    // Append-after-reopen: must NOT duplicate header line
    {
        stuttometer::SessionBundleWriter writer2;
        STUTTO_ASSERT(writer2.open(bundle_path, cfg, /*redact=*/false));

        const auto rep2 = make_sample_report(5678, "game.exe", 110.0);
        STUTTO_ASSERT(writer2.write_report(rep2, /*redact=*/false));

        stuttometer::BenchmarkSummary summary{};
        summary.target_process = "SkyrimSE.exe";
        summary.target_pid = 1234;
        summary.total_frames = 1000;
        summary.stutters_detected = 2;
        summary.minor_stutters = 5;
        summary.total_triggers = 7;
        STUTTO_ASSERT(writer2.write_summary(summary));
        writer2.close();
        STUTTO_ASSERT(!writer2.is_open());
    }

    const auto lines_end = read_lines(bundle_path);
    STUTTO_ASSERT(lines_end.size() == 4);
    STUTTO_ASSERT(nlohmann::json::parse(lines_end[0])["type"] == "header");
    STUTTO_ASSERT(nlohmann::json::parse(lines_end[1])["type"] == "report");
    STUTTO_ASSERT(nlohmann::json::parse(lines_end[2])["type"] == "report");
    const auto s = nlohmann::json::parse(lines_end[3]);
    STUTTO_ASSERT(s["type"] == "summary");
    STUTTO_ASSERT(s["summary"]["stutters_detected"] == 2);
    STUTTO_ASSERT(s["summary"]["minor_stutters"] == 5);

    std::filesystem::remove_all(test_dir, ec);
}

static void test_writer_redaction_and_cli_summary() {
    std::cout << "[TEST] Validating SessionBundleWriter redaction and CLI summary...\n";

    const std::filesystem::path test_dir = std::filesystem::temp_directory_path() / "stutto_test_session_bundle_redact";
    std::error_code ec;
    std::filesystem::remove_all(test_dir, ec);
    std::filesystem::create_directories(test_dir, ec);

    const std::filesystem::path bundle_path = test_dir / "session_redacted.jsonl";
    nlohmann::json cfg = {
        {"provider_tier", "full"},
        {"output_dir", "C:\\Secret\\User\\Dir"},
        {"config_path", "C:\\Secret\\cfg.json"},
        {"nested", {
            {"trace_file", "D:\\traces\\t.etl"},
            {"keep_flag", true}
        }}
    };

    stuttometer::SessionBundleWriter writer;
    STUTTO_ASSERT(writer.open(bundle_path, cfg, /*redact=*/true));
    STUTTO_ASSERT(writer.write_report(make_sample_report(4242, "SecretGame.exe", 55.0), /*redact=*/true));
    STUTTO_ASSERT(writer.write_cli_summary(1, 1234.5));
    writer.close();

    const auto lines = read_lines(bundle_path);
    STUTTO_ASSERT(lines.size() == 3);

    const auto h = nlohmann::json::parse(lines[0]);
    STUTTO_ASSERT(h["redacted"] == true);
    STUTTO_ASSERT(h["config_snapshot"]["provider_tier"] == "full");
    STUTTO_ASSERT(!h["config_snapshot"].contains("output_dir"));
    STUTTO_ASSERT(!h["config_snapshot"].contains("config_path"));
    STUTTO_ASSERT(!h["config_snapshot"]["nested"].contains("trace_file"));
    STUTTO_ASSERT(h["config_snapshot"]["nested"]["keep_flag"] == true);

    const auto r = nlohmann::json::parse(lines[1]);
    STUTTO_ASSERT(r["report"]["trigger"]["target_pid"] == 1);
    STUTTO_ASSERT(r["report"]["trigger"]["target_process"] == "SecretGame.exe");

    const auto s = nlohmann::json::parse(lines[2]);
    STUTTO_ASSERT(s["type"] == "summary");
    STUTTO_ASSERT(s["reports_total"] == 1);
    STUTTO_ASSERT(s["duration_ms"] == 1234.5);

    std::filesystem::remove_all(test_dir, ec);
}

static void test_exporter_single_file() {
    std::cout << "[TEST] Validating SessionBundleExporter streaming export...\n";

    const std::filesystem::path test_dir = std::filesystem::temp_directory_path() / "stutto_test_session_bundle_export";
    std::error_code ec;
    std::filesystem::remove_all(test_dir, ec);
    std::filesystem::create_directories(test_dir, ec);

    const std::filesystem::path export_path = test_dir / "exported_session.json";
    std::vector<stuttometer::DiagnosticReport> reports = {
        make_sample_report(101, "gameA.exe", 25.0),
        make_sample_report(101, "gameA.exe", 75.0)
    };

    stuttometer::BenchmarkSummary summary{};
    summary.target_process = "gameA.exe";
    summary.target_pid = 101;
    summary.total_frames = 500;
    summary.stutters_detected = 2;

    STUTTO_ASSERT(stuttometer::SessionBundleExporter::export_session(export_path, reports, summary, /*redact=*/false));

    std::ifstream in(export_path);
    STUTTO_ASSERT(in.is_open());
    const auto j = nlohmann::json::parse(in);
    STUTTO_ASSERT(j["session_schema"] == "1.0");
    STUTTO_ASSERT(j["tool_version"] == std::string(stuttometer::TOOL_VERSION));
    STUTTO_ASSERT(j["redacted"] == false);
    STUTTO_ASSERT(j["benchmark_summary"]["total_frames"] == 500);
    STUTTO_ASSERT(j["reports"].is_array() && j["reports"].size() == 2);
    STUTTO_ASSERT(j["reports"][0]["trigger"]["duration_ms"] == 25.0);
    STUTTO_ASSERT(j["reports"][1]["trigger"]["duration_ms"] == 75.0);

    std::filesystem::remove_all(test_dir, ec);
}

static void test_exporter_v1_1_annotation_and_raw_window() {
    std::cout << "[TEST] Validating SessionBundleExporter schema 1.1 annotation, config_snapshot, and raw_window...\n";

    std::vector<stuttometer::DiagnosticReport> reports = {
        make_sample_report(4242, "GameX.exe", 35.0),
        make_sample_report(4242, "GameX.exe", 45.0)
    };
    reports[0].trigger.target_tid = 5151;
    reports[1].trigger.target_tid = 5151;

    stuttometer::BenchmarkSummary summary{};
    summary.target_process = "GameX.exe";
    summary.target_pid = 4242;
    summary.total_frames = 300;

    stuttometer::BundleAnnotation ann;
    ann.context = "menu";
    ann.verdict = "false_positive";
    ann.note = "Opened map at C:\\Users\\SecretUser\\GameX\\save.dat\nwith\tcontrols";

    const nlohmann::json cfg = {
        {"target_process", "GameX.exe"},
        {"output_dir", "C:\\SecretPath\\out"},
        {"present_threshold_ms", 25.0}
    };

    // Report 0 has no raw window; Report 1 has a CSWITCH raw window referencing PID 4242 & prev_pid 7777
    stuttometer::EtwEventRecord cs{};
    cs.category = static_cast<uint16_t>(stuttometer::EventCategory::CSWITCH);
    cs.event_id = 36;
    cs.pid = 4242;
    cs.tid = 5151;
    cs.payload.cswitch.prev_pid = 7777;
    cs.payload.cswitch.prev_tid = 8888;
    std::vector<std::vector<stuttometer::EtwEventRecord>> raw_windows = {
        {},
        { cs }
    };

    std::string json_a;
    std::string json_b;
    STUTTO_ASSERT(stuttometer::SessionBundleExporter::export_session_string(
        json_a, reports, summary, /*redact=*/true, &ann, &cfg, &raw_windows
    ));
    STUTTO_ASSERT(stuttometer::SessionBundleExporter::export_session_string(
        json_b, reports, summary, /*redact=*/true, &ann, &cfg, &raw_windows
    ));

    const auto j = nlohmann::json::parse(json_a);
    const auto j2 = nlohmann::json::parse(json_b);
    STUTTO_ASSERT(j["session_schema"] == "1.1");
    STUTTO_ASSERT(j.contains("os_build"));
    STUTTO_ASSERT(j["annotation"]["context"] == "menu");
    STUTTO_ASSERT(j["annotation"]["verdict"] == "false_positive");
    const std::string clean_note = j["annotation"]["note"];
    STUTTO_ASSERT(clean_note.find("SecretUser") == std::string::npos);
    STUTTO_ASSERT(clean_note.find("[PATH_REDACTED]") != std::string::npos);
    STUTTO_ASSERT(clean_note.find('\n') == std::string::npos);

    STUTTO_ASSERT(j["config_snapshot"]["target_process"] == "GameX.exe");
    STUTTO_ASSERT(!j["config_snapshot"].contains("output_dir"));

    // Cross-report ID consistency
    STUTTO_ASSERT(j["reports"][0]["trigger"]["target_pid"] == 1);
    STUTTO_ASSERT(j["reports"][1]["trigger"]["target_pid"] == 1);
    STUTTO_ASSERT(j["reports"][0]["trigger"]["target_tid"] == 2);
    STUTTO_ASSERT(j["reports"][1]["trigger"]["target_tid"] == 2);
    STUTTO_ASSERT(j["reports"][0]["raw_coverage"] == "none");
    STUTTO_ASSERT(j["reports"][1]["raw_coverage"] == "full");
    STUTTO_ASSERT(j["reports"][1]["raw_window"].size() == 1);
    const auto& raw_ev = j["reports"][1]["raw_window"][0];
    STUTTO_ASSERT(raw_ev["pid"] == 1);
    STUTTO_ASSERT(raw_ev["tid"] == 2);
    uint64_t p = raw_ev["p"].get<uint64_t>();
    stuttometer::EtwEventRecord dec{};
    std::memcpy(&dec.payload, &p, sizeof(p));
    STUTTO_ASSERT(dec.payload.cswitch.prev_pid != 7777);
    STUTTO_ASSERT(dec.payload.cswitch.prev_tid != 8888);
    STUTTO_ASSERT(dec.payload.cswitch.prev_pid == 3);
    STUTTO_ASSERT(dec.payload.cswitch.prev_tid == 5); // skips System PID 4

    // Deterministic across exports
    STUTTO_ASSERT(j["reports"] == j2["reports"]);
    STUTTO_ASSERT(j["annotation"] == j2["annotation"]);
}

static void test_summary_pid_correlation_and_string_scrubbing() {
    std::cout << "[TEST] Validating summary PID correlation and string scrubbing...\n";

    std::vector<stuttometer::DiagnosticReport> reports;
    reports.push_back(make_sample_report(4242, "SecretGame.exe", 45.0));

    stuttometer::BenchmarkSummary summary;
    summary.target_pid = 4242;
    summary.target_process = "C:\\Users\\Alice\\Games\\SecretGame.exe (PID 4242)";
    summary.total_frames = 120;
    summary.stutters_detected = 1;
    summary.redacted = false;

    stuttometer::HypothesisAttributionStat culprit;
    culprit.hypothesis = "dpc_latency";
    culprit.top_driver_module = "C:\\Users\\Alice\\Drivers\\nvlddmkm.sys";
    culprit.top_driver = culprit.top_driver_module;
    culprit.count = 1;
    summary.culprits.push_back(culprit);

    std::string out_json;
    STUTTO_ASSERT(stuttometer::SessionBundleExporter::export_session_string(
        out_json, reports, summary, /*redact=*/true
    ));

    const auto j = nlohmann::json::parse(out_json);
    STUTTO_ASSERT(j["benchmark_summary"]["redacted"] == true);
    STUTTO_ASSERT(j["benchmark_summary"]["target_pid"] == 1);
    STUTTO_ASSERT(j["reports"][0]["trigger"]["target_pid"] == 1);

    const std::string proc_str = j["benchmark_summary"]["target_process"];
    STUTTO_ASSERT(proc_str.find("Alice") == std::string::npos);
    STUTTO_ASSERT(proc_str.find("4242") == std::string::npos);
    STUTTO_ASSERT(proc_str.find("[PATH_REDACTED]") != std::string::npos);

    const std::string drv_str = j["benchmark_summary"]["culprits"][0]["top_driver"];
    STUTTO_ASSERT(drv_str.find("Alice") == std::string::npos);
    STUTTO_ASSERT(drv_str.find("[PATH_REDACTED]") != std::string::npos);

    // Verify SessionBundleWriter persists redact_ across open -> write_report -> write_summary
    const std::filesystem::path test_dir = std::filesystem::temp_directory_path() / "stutto_test_bundle_summary_redact";
    std::error_code ec;
    std::filesystem::remove_all(test_dir, ec);
    std::filesystem::create_directories(test_dir, ec);
    const std::filesystem::path bundle_path = test_dir / "summary_redact.jsonl";

    stuttometer::SessionBundleWriter writer;
    STUTTO_ASSERT(writer.open(bundle_path, nlohmann::json::object(), /*redact=*/true));
    STUTTO_ASSERT(writer.write_report(reports[0], /*redact=*/false));
    STUTTO_ASSERT(writer.write_summary(summary));
    writer.close();

    const auto lines = read_lines(bundle_path);
    STUTTO_ASSERT(lines.size() == 3);
    const auto r_line = nlohmann::json::parse(lines[1]);
    const auto s_line = nlohmann::json::parse(lines[2]);
    STUTTO_ASSERT(r_line["report"]["trigger"]["target_pid"] == 1);
    STUTTO_ASSERT(s_line["summary"]["redacted"] == true);
    STUTTO_ASSERT(s_line["summary"]["target_pid"] == 1);
    const std::string w_proc = s_line["summary"]["target_process"];
    STUTTO_ASSERT(w_proc.find("Alice") == std::string::npos);
    STUTTO_ASSERT(w_proc.find("4242") == std::string::npos);

    std::filesystem::remove_all(test_dir, ec);
}

static void test_config_snapshot_nested_arrays_and_strings() {
    std::cout << "[TEST] Validating config_snapshot nested array and string scrubbing...\n";

    std::vector<stuttometer::DiagnosticReport> reports;
    reports.push_back(make_sample_report(1010, "Game.exe", 33.0));
    stuttometer::BenchmarkSummary summary;

    const nlohmann::json cfg = {
        {"output_dir", "C:\\Users\\Alice\\Out"},
        {"last_target_process", "C:\\Users\\Alice\\Games\\Game.exe"},
        {"excluded_paths", nlohmann::json::array({
            "C:\\Users\\Alice\\Private\\one.txt",
            "D:\\Shared\\two.txt"
        })},
        {"profiles", nlohmann::json::array({
            nlohmann::json::object({
                {"name", "C:\\Users\\Alice\\profile1"},
                {"config_path", "C:\\Users\\Alice\\cfg.json"},
                {"enabled", true}
            })
        })}
    };

    std::string out_json;
    STUTTO_ASSERT(stuttometer::SessionBundleExporter::export_session_string(
        out_json, reports, summary, /*redact=*/true, nullptr, &cfg, nullptr
    ));

    const auto j = nlohmann::json::parse(out_json);
    const auto& snap = j["config_snapshot"];
    STUTTO_ASSERT(!snap.contains("output_dir"));

    const std::string last_proc = snap["last_target_process"];
    STUTTO_ASSERT(last_proc.find("Alice") == std::string::npos);
    STUTTO_ASSERT(last_proc.find("[PATH_REDACTED]") != std::string::npos);

    STUTTO_ASSERT(snap["excluded_paths"].is_array() && snap["excluded_paths"].size() == 2);
    const std::string p0 = snap["excluded_paths"][0];
    const std::string p1 = snap["excluded_paths"][1];
    STUTTO_ASSERT(p0.find("Alice") == std::string::npos);
    STUTTO_ASSERT(p0.find("[PATH_REDACTED]") != std::string::npos);
    STUTTO_ASSERT(p1.find("[PATH_REDACTED]") != std::string::npos);

    STUTTO_ASSERT(snap["profiles"].is_array() && snap["profiles"].size() == 1);
    STUTTO_ASSERT(!snap["profiles"][0].contains("config_path"));
    STUTTO_ASSERT(snap["profiles"][0]["enabled"] == true);
    const std::string prof_name = snap["profiles"][0]["name"];
    STUTTO_ASSERT(prof_name.find("Alice") == std::string::npos);
    STUTTO_ASSERT(prof_name.find("[PATH_REDACTED]") != std::string::npos);
}

static void test_annotation_utf8_truncation_and_redact_addresses() {
    std::cout << "[TEST] Verifying UTF-8 annotation truncation & redact_addresses plumbing...\n";

    // 1. Multi-byte UTF-8 note truncated at 200 bytes + malformed UTF-8 bytes must not throw
    stuttometer::DiagnosticReport rep{};
    rep.trigger.target_pid = 4321;
    rep.target_process = "Game.exe";
    stuttometer::Diagnosis diag{};
    diag.hypothesis = "dpc_isr_spike";
    diag.confidence = 0.85;
    stuttometer::EvidenceItem ev{};
    ev.event_type = "DPC";
    ev.driver_module = "nvlddmkm.sys";
    ev.routine_address = "0xFFFFF801DEADBEEF";
    diag.evidence.push_back(ev);
    rep.diagnoses.push_back(diag);

    std::vector<stuttometer::DiagnosticReport> reports{rep};
    stuttometer::BenchmarkSummary summary{};
    summary.target_pid = 4321;
    summary.target_process = "Game.exe";

    stuttometer::EtwEventRecord dpc_raw{};
    dpc_raw.category = static_cast<uint16_t>(stuttometer::EventCategory::DPC);
    dpc_raw.pid = 4;
    dpc_raw.payload.routine_addr = 0xFFFFF801DEADBEEFULL;
    std::vector<std::vector<stuttometer::EtwEventRecord>> raw_windows{ { dpc_raw } };

    stuttometer::BundleAnnotation ann{};
    ann.context = "gameplay";
    ann.verdict = "correct";
    // 199 ASCII bytes + 3-byte UTF-8 Euro sign (\xE2\x82\xAC) split at byte 200
    ann.note = std::string(199, 'a') + "\xE2\x82\xAC" + "tail";

    // Export with redact=true, redact_addresses=true -> zeroes routine_address & DPC raw_window p
    std::string out_addr_redacted;
    STUTTO_ASSERT(stuttometer::SessionBundleExporter::export_session_string(
        out_addr_redacted, reports, summary, /*redact=*/true, &ann, nullptr, &raw_windows, /*redact_addresses=*/true
    ));
    const auto j_ra = nlohmann::json::parse(out_addr_redacted);
    STUTTO_ASSERT(j_ra["annotation"]["note"].get<std::string>().size() <= 199);
    STUTTO_ASSERT(j_ra["reports"][0]["diagnoses"][0]["evidence"][0]["routine_address"] == "0x0000000000000000");
    STUTTO_ASSERT(j_ra["reports"][0]["raw_window"][0]["p"].get<uint64_t>() == 0ULL);
    // Summary target_pid remaps to match report trigger.target_pid
    STUTTO_ASSERT(j_ra["benchmark_summary"]["target_pid"] == j_ra["reports"][0]["trigger"]["target_pid"]);

    // Export with redact=true, redact_addresses=false -> keeps raw_window DPC p lossless
    std::string out_std_redacted;
    STUTTO_ASSERT(stuttometer::SessionBundleExporter::export_session_string(
        out_std_redacted, reports, summary, /*redact=*/true, &ann, nullptr, &raw_windows, /*redact_addresses=*/false
    ));
    const auto j_std = nlohmann::json::parse(out_std_redacted);
    STUTTO_ASSERT(j_std["reports"][0]["raw_window"][0]["p"].get<uint64_t>() == 0xFFFFF801DEADBEEFULL);

    // Malformed UTF-8 bytes earlier in note must also not throw
    stuttometer::BundleAnnotation bad_ann{};
    bad_ann.context = "gameplay";
    bad_ann.verdict = "unsure";
    bad_ann.note = "bad\xFF\xFEutf8";
    std::string out_bad;
    STUTTO_ASSERT(stuttometer::SessionBundleExporter::export_session_string(
        out_bad, reports, summary, /*redact=*/false, &bad_ann, nullptr, nullptr, false
    ));
    STUTTO_ASSERT(!nlohmann::json::parse(out_bad)["annotation"]["note"].get<std::string>().empty());

    // SessionBundleWriter::open with redact_addresses=true zeroes routine_address, and resets on close()
    const auto tmp_dir = std::filesystem::temp_directory_path() / "stuttometer_test_bundle_ra";
    std::error_code ec;
    std::filesystem::remove_all(tmp_dir, ec);
    const auto f1 = tmp_dir / "ra_on.jsonl";
    const auto f2 = tmp_dir / "ra_off.jsonl";
    stuttometer::SessionBundleWriter writer;
    STUTTO_ASSERT(writer.open(f1, nlohmann::json::object(), /*redact=*/true, 20, false, /*redact_addresses=*/true));
    STUTTO_ASSERT(writer.write_report(rep, true));
    writer.close();
    // Reusing writer with redact_addresses=false must not leak previous true state
    STUTTO_ASSERT(writer.open(f2, nlohmann::json::object(), /*redact=*/true, 20, false, /*redact_addresses=*/false));
    STUTTO_ASSERT(writer.write_report(rep, true));
    writer.close();

    auto read_second_line = [](const std::filesystem::path& p) {
        std::ifstream in(p);
        std::string l1, l2;
        std::getline(in, l1);
        std::getline(in, l2);
        return nlohmann::json::parse(l2);
    };
    STUTTO_ASSERT(read_second_line(f1)["report"]["diagnoses"][0]["evidence"][0]["routine_address"] == "0x0000000000000000");
    STUTTO_ASSERT(read_second_line(f2)["report"]["diagnoses"][0]["evidence"][0]["routine_address"] == "0xFFFFF801DEADBEEF");

    // Also verify SessionBundleWriter::open_in_dir propagates redact_addresses=true
    const auto dir_ra = tmp_dir / "in_dir_ra";
    STUTTO_ASSERT(writer.open_in_dir(dir_ra, nlohmann::json::object(), /*redact=*/true, 20, /*redact_addresses=*/true));
    const auto created_bundle = writer.path();
    STUTTO_ASSERT(writer.write_report(rep, true));
    writer.close();
    STUTTO_ASSERT(read_second_line(created_bundle)["report"]["diagnoses"][0]["evidence"][0]["routine_address"] == "0x0000000000000000");
    std::filesystem::remove_all(tmp_dir, ec);

    std::cout << "  -> UTF-8 annotation truncation & redact_addresses plumbing PASSED.\n";
}

static void test_raw_window_redact_addresses_all_categories() {
    std::cout << "[TEST] Verifying raw_window --redact-addresses across all 7 categories (C3-1)...\n";

    stuttometer::DiagnosticReport rep{};
    rep.trigger.target_pid = 4321;
    rep.trigger.duration_ms = 40.0;
    rep.target_process = "Game.exe";
    std::vector<stuttometer::DiagnosticReport> reports{rep};
    stuttometer::BenchmarkSummary summary{};
    summary.target_pid = 4321;
    summary.target_process = "Game.exe";

    auto make_rec = [](stuttometer::EventCategory cat, uint64_t p, uint64_t aux) {
        stuttometer::EtwEventRecord r{};
        r.category = static_cast<uint16_t>(cat);
        r.pid = 4321;
        r.payload.payload_u64 = p;
        r.auxiliary_data = aux;
        return r;
    };

    const std::vector<stuttometer::EtwEventRecord> recs{
        make_rec(stuttometer::EventCategory::DPC,               0xFFFFF80100001111ULL, 0xFFFFF80100002222ULL),
        make_rec(stuttometer::EventCategory::ISR,               0xFFFFF80100003333ULL, 0xFFFFF80100004444ULL),
        make_rec(stuttometer::EventCategory::PROFILE,           0xFFFFF80100005555ULL, 0xFFFFF80100006666ULL),
        make_rec(stuttometer::EventCategory::MEM_VIRTUAL_ALLOC, 0x00007FF600007777ULL, 1048576ULL),
        make_rec(stuttometer::EventCategory::DISK,              0xFFFF918E00008888ULL, 65536ULL),
        make_rec(stuttometer::EventCategory::PAGE_FAULT,        0x00007FF600009999ULL, 4096ULL),
        make_rec(stuttometer::EventCategory::DXGI,              0x0000000100000200ULL, 0x0000000012345678ULL),
        make_rec(stuttometer::EventCategory::DXGKRNL_MMIOFLIP,  0x0000000100000300ULL, 0xFFFFF8020000AAAAULL),
        make_rec(stuttometer::EventCategory::D3D12_PSO_CREATE,  0x0000000100000400ULL, 0x00007FF70000BBBBULL)
    };
    std::vector<std::vector<stuttometer::EtwEventRecord>> raw_windows{recs};

    // redact_addresses = true
    std::string out_ra;
    STUTTO_ASSERT(stuttometer::SessionBundleExporter::export_session_string(
        out_ra, reports, summary, /*redact=*/true, nullptr, nullptr, &raw_windows, /*redact_addresses=*/true
    ));
    const auto j_ra = nlohmann::json::parse(out_ra);
    const auto& rw_ra = j_ra["reports"][0]["raw_window"];
    STUTTO_ASSERT(rw_ra.size() == 9);

    // DPC, ISR, PROFILE: both p and aux zeroed
    for (size_t i = 0; i < 3; ++i) {
        STUTTO_ASSERT(rw_ra[i]["p"].get<uint64_t>() == 0ULL);
        STUTTO_ASSERT(rw_ra[i]["aux"].get<uint64_t>() == 0ULL);
    }
    // MEM_VIRTUAL_ALLOC, DISK, PAGE_FAULT: p zeroed, aux (size) preserved
    for (size_t i = 3; i < 6; ++i) {
        STUTTO_ASSERT(rw_ra[i]["p"].get<uint64_t>() == 0ULL);
        STUTTO_ASSERT(rw_ra[i]["aux"].get<uint64_t>() == recs[i].auxiliary_data);
    }
    // DXGI, DXGKRNL_MMIOFLIP, D3D12_PSO_CREATE (H-10): p preserved, aux zeroed
    for (size_t i = 6; i < 9; ++i) {
        STUTTO_ASSERT(rw_ra[i]["p"].get<uint64_t>() == recs[i].payload.payload_u64);
        STUTTO_ASSERT(rw_ra[i]["aux"].get<uint64_t>() == 0ULL);
    }

    // redact_addresses = false: all 9 preserve original p and aux
    std::string out_no_ra;
    STUTTO_ASSERT(stuttometer::SessionBundleExporter::export_session_string(
        out_no_ra, reports, summary, /*redact=*/true, nullptr, nullptr, &raw_windows, /*redact_addresses=*/false
    ));
    const auto j_no = nlohmann::json::parse(out_no_ra);
    const auto& rw_no = j_no["reports"][0]["raw_window"];
    STUTTO_ASSERT(rw_no.size() == 9);
    for (size_t i = 0; i < 9; ++i) {
        STUTTO_ASSERT(rw_no[i]["p"].get<uint64_t>() == recs[i].payload.payload_u64);
        STUTTO_ASSERT(rw_no[i]["aux"].get<uint64_t>() == recs[i].auxiliary_data);
    }

    std::cout << "  -> raw_window --redact-addresses all 9 categories (C3-1, H-10) PASSED.\n";
}

static void test_bundle_invalid_utf8_and_atomic_export() {
    std::cout << "[TEST] Verifying SessionBundle invalid UTF-8 replacement & atomic temp+rename export (C3-6)...\n";

    const auto tmp_dir = std::filesystem::temp_directory_path() / "stuttometer_test_c3_6_bundle";
    std::error_code ec;
    std::filesystem::remove_all(tmp_dir, ec);
    std::filesystem::create_directories(tmp_dir, ec);

    stuttometer::DiagnosticReport rep{};
    rep.target_process = "Bad\xFF\xFEGame.exe";
    rep.trigger.target_pid = 1234;
    rep.trigger.duration_ms = 50.0;
    stuttometer::Diagnosis diag{};
    diag.hypothesis = "dpc_isr_spike";
    diag.summary = "Summary with \xFF\xFE bytes";
    rep.diagnoses.push_back(diag);

    stuttometer::BenchmarkSummary summary{};
    summary.target_pid = 1234;
    summary.target_process = "Bad\xFF\xFEGame.exe";

    // 1. SessionBundleWriter handles invalid UTF-8 without throwing
    const auto jsonl_path = tmp_dir / "bad_utf8.jsonl";
    {
        stuttometer::SessionBundleWriter writer;
        STUTTO_ASSERT(writer.open(jsonl_path, nlohmann::json::object(), false, 20, false, false));
        STUTTO_ASSERT(writer.write_report(rep, true));
        STUTTO_ASSERT(writer.write_summary(summary));
        writer.close();
    }
    {
        std::ifstream ifs(jsonl_path);
        std::string line;
        int parsed = 0;
        while (std::getline(ifs, line)) {
            if (line.empty()) continue;
            auto j = nlohmann::json::parse(line);
            STUTTO_ASSERT(j.is_object());
            ++parsed;
        }
        STUTTO_ASSERT(parsed == 3);
    }

    // 2. SessionBundleExporter::export_session atomic overwrite leaves zero *.tmp.* files
    const auto dst_file = tmp_dir / "session.json";
    {
        std::ofstream seed(dst_file);
        seed << "old_content";
    }
    std::vector<stuttometer::DiagnosticReport> reports{rep};
    STUTTO_ASSERT(stuttometer::SessionBundleExporter::export_session(dst_file, reports, summary, false));
    {
        std::ifstream ifs(dst_file);
        const auto j = nlohmann::json::parse(ifs);
        STUTTO_ASSERT(j["reports"].size() == 1);
    }
    auto count_tmp_files = [&]() {
        int count = 0;
        for (const auto& entry : std::filesystem::directory_iterator(tmp_dir)) {
            if (entry.path().filename().string().find(".tmp.") != std::string::npos) {
                ++count;
            }
        }
        return count;
    };
    STUTTO_ASSERT(count_tmp_files() == 0);

    // 3. Exporting to an existing directory path fails cleanly and leaves zero *.tmp.* files
    const auto existing_dir = tmp_dir / "existing_dir";
    std::filesystem::create_directories(existing_dir, ec);
    STUTTO_ASSERT(!stuttometer::SessionBundleExporter::export_session(existing_dir, reports, summary, false));
    STUTTO_ASSERT(count_tmp_files() == 0);

    std::filesystem::remove_all(tmp_dir, ec);
    std::cout << "  -> SessionBundle invalid UTF-8 & atomic export (C3-6) PASSED.\n";
}

static void test_phase5_filename_uniqueness_append_newline_and_annotation_redaction() {
    std::cout << "[TEST] Verifying Phase 5 filename uniqueness (M-21), partial-line append recovery (M-21), and annotation sanitization (L-13)...\n";

    const auto tmp_dir = std::filesystem::temp_directory_path() / "stuttometer_test_phase5_bundle";
    std::error_code ec;
    std::filesystem::remove_all(tmp_dir, ec);
    std::filesystem::create_directories(tmp_dir, ec);

    // 1. Rapid same-second filename uniqueness
    const auto f1 = stuttometer::SessionBundleWriter::make_session_filename(tmp_dir);
    const auto f2 = stuttometer::SessionBundleWriter::make_session_filename(tmp_dir);
    STUTTO_ASSERT(f1 != f2);

    // 2. Partial-line append recovery (existing non-empty file without trailing '\n')
    const auto append_path = tmp_dir / "partial.jsonl";
    {
        std::ofstream seed(append_path, std::ios::binary | std::ios::trunc);
        seed << R"({"type":"header","bundle_schema":"1.0"})"; // intentionally no trailing '\n'
    }
    {
        stuttometer::SessionBundleWriter writer;
        STUTTO_ASSERT(writer.open(append_path, nlohmann::json::object(), false, 20, false, false));
        STUTTO_ASSERT(writer.write_cli_summary(1, 25.0));
        writer.close();
    }
    {
        std::ifstream ifs(append_path);
        std::vector<std::string> lines;
        std::string line;
        while (std::getline(ifs, line)) {
            if (!line.empty()) lines.push_back(line);
        }
        STUTTO_ASSERT(lines.size() == 2);
        STUTTO_ASSERT(nlohmann::json::parse(lines[0])["type"] == "header");
        STUTTO_ASSERT(nlohmann::json::parse(lines[1])["type"] == "summary");
    }

    // 3. Annotation redaction: strips 0x7F, scrubs paths, remaps PIDs when redact=true, truncates last
    stuttometer::DiagnosticReport rep{};
    rep.trigger.target_pid = 9876;
    rep.target_process = "Game.exe";
    std::vector<stuttometer::DiagnosticReport> reports{rep};
    stuttometer::BenchmarkSummary summary{};
    summary.target_pid = 9876;
    summary.target_process = "Game.exe";

    stuttometer::BundleAnnotation ann{};
    ann.context = "gameplay";
    ann.verdict = "correct";
    ann.note = std::string("Del\x7F") + " PID 9876 path C:\\Users\\Alice\\save.dat";

    std::string out_json;
    STUTTO_ASSERT(stuttometer::SessionBundleExporter::export_session_string(
        out_json, reports, summary, /*redact=*/true, &ann, nullptr, nullptr, false
    ));
    const auto j = nlohmann::json::parse(out_json);
    const std::string note = j["annotation"]["note"].get<std::string>();
    STUTTO_ASSERT(note.find('\x7F') == std::string::npos);
    STUTTO_ASSERT(note.find("9876") == std::string::npos);
    STUTTO_ASSERT(note.find("PID 1") != std::string::npos);
    STUTTO_ASSERT(note.find("C:\\Users\\Alice") == std::string::npos);
    STUTTO_ASSERT(note.find("[PATH_REDACTED]") != std::string::npos);

    std::filesystem::remove_all(tmp_dir, ec);
    std::cout << "  -> Phase 5 filename uniqueness, append newline, and annotation sanitization PASSED.\n";
}

static void test_phase7_config_id_remap_and_summary_latch() {
    std::cout << "[TEST] Phase 7 SessionBundle: config_snapshot *_pid/*_tid remap & write_summary latch (A-19, A-46)...\n";
    const auto tmp_dir = std::filesystem::temp_directory_path() / "stutto_phase7_bundle_test";
    std::error_code ec;
    std::filesystem::remove_all(tmp_dir, ec);
    std::filesystem::create_directories(tmp_dir, ec);

    // 1. config_snapshot *_pid/*_tid remapping + case-insensitive path key removal (A-19)
    {
        const auto fp = tmp_dir / "config_remap.jsonl";
        nlohmann::json cfg = {
            {"target_pid", 4242},
            {"render_tid", 7777},
            {"OUTPUT_DIR", "C:\\Users\\Alice\\out"},
            {"note", "See PID 4242"}
        };
        stuttometer::SessionBundleWriter writer;
        STUTTO_ASSERT(writer.open(fp, cfg, /*redact=*/true));
        writer.close();

        std::ifstream ifs(fp);
        std::string line;
        std::getline(ifs, line);
        const auto hdr = nlohmann::json::parse(line);
        const auto& snap = hdr["config_snapshot"];
        STUTTO_ASSERT(!snap.contains("OUTPUT_DIR"));
        STUTTO_ASSERT(snap["target_pid"].get<uint32_t>() != 4242);
        STUTTO_ASSERT(snap["render_tid"].get<uint32_t>() != 7777);
        STUTTO_ASSERT(snap["note"].get<std::string>().find("4242") == std::string::npos);
    }

    // 2. Per-report redact=true latches redaction for write_summary() (A-46)
    {
        const auto fp = tmp_dir / "summary_latch.jsonl";
        stuttometer::SessionBundleWriter writer;
        STUTTO_ASSERT(writer.open(fp, nlohmann::json::object(), /*redact=*/false));
        stuttometer::DiagnosticReport rep{};
        rep.trigger.target_pid = 8888;
        rep.target_process = "SecretGame.exe";
        STUTTO_ASSERT(writer.write_report(rep, /*redact=*/true));

        stuttometer::BenchmarkSummary sum{};
        sum.target_pid = 8888;
        sum.target_process = "SecretGame.exe";
        STUTTO_ASSERT(writer.write_summary(sum));
        writer.close();

        std::ifstream ifs(fp);
        std::string line;
        std::vector<std::string> lines;
        while (std::getline(ifs, line)) {
            if (!line.empty()) lines.push_back(line);
        }
        STUTTO_ASSERT(lines.size() == 3);
        const auto sum_j = nlohmann::json::parse(lines[2])["summary"];
        STUTTO_ASSERT(sum_j["redacted"].get<bool>() == true);
        STUTTO_ASSERT(sum_j["target_pid"].get<uint32_t>() != 8888);
    }

    // 3. Zero-padded filename sequence & >10-file rotation excluding active file (A-46)
    {
        const auto rot_dir = tmp_dir / "rot12";
        std::filesystem::create_directories(rot_dir, ec);
        std::vector<std::filesystem::path> created;
        for (int i = 0; i < 12; ++i) {
            const auto fp = stuttometer::SessionBundleWriter::make_session_filename(rot_dir);
            stuttometer::SessionBundleWriter w;
            STUTTO_ASSERT(w.open(fp, nlohmann::json::object(), false, /*max_retained_files=*/5, /*rotate_dir=*/true));
            STUTTO_ASSERT(std::filesystem::exists(fp)); // active file must never be evicted
            w.close();
            created.push_back(fp);
        }
        size_t remaining = 0;
        for (const auto& entry : std::filesystem::directory_iterator(rot_dir, ec)) {
            if (entry.is_regular_file(ec)) ++remaining;
        }
        STUTTO_ASSERT(remaining == 5);
    }

    std::filesystem::remove_all(tmp_dir, ec);
    std::cout << "  -> Phase 7 SessionBundle tests PASSED.\n";
}

static void test_capture_mode_in_bundle_and_cli_summary() {
    std::cout << "[TEST] CaptureMode in SessionBundleWriter, redaction exemption, and mixed-mode SessionBundleExporter...\n";
    const auto tmp_dir = std::filesystem::temp_directory_path() / "stutto_test_capture_mode_bundle";
    std::error_code ec;
    std::filesystem::remove_all(tmp_dir, ec);
    std::filesystem::create_directories(tmp_dir, ec);

    // 1. SessionBundleWriter header config_snapshot & write_cli_summary
    {
        const auto fp = tmp_dir / "cli_waiting_to_targeted.jsonl";
        stuttometer::SessionBundleWriter w;
        const nlohmann::json cfg = {
            {"provider_tier", "standard"},
            {"capture_mode", "waiting_for_process"}
        };
        STUTTO_ASSERT(w.open(fp, cfg, /*redact=*/true));
        STUTTO_ASSERT(w.write_cli_summary(2, 1234.5, stuttometer::CaptureMode::TARGETED));
        w.close();

        std::ifstream ifs(fp);
        std::string hdr_line, sum_line;
        STUTTO_ASSERT(std::getline(ifs, hdr_line));
        STUTTO_ASSERT(std::getline(ifs, sum_line));
        const auto hdr = nlohmann::json::parse(hdr_line);
        const auto sum = nlohmann::json::parse(sum_line);
        STUTTO_ASSERT(hdr["config_snapshot"]["capture_mode"] == "waiting_for_process");
        STUTTO_ASSERT(hdr["config_snapshot"]["provider_tier"] == "standard");
        STUTTO_ASSERT(sum["capture_mode"] == "targeted");
    }

    // 2. write_cli_summary omits capture_mode when defaulted (UNSPECIFIED)
    {
        const auto fp = tmp_dir / "cli_default_summary.jsonl";
        stuttometer::SessionBundleWriter w;
        STUTTO_ASSERT(w.open(fp, nlohmann::json::object(), false));
        STUTTO_ASSERT(w.write_cli_summary(0, 50.0));
        w.close();

        std::ifstream ifs(fp);
        std::string hdr_line, sum_line;
        STUTTO_ASSERT(std::getline(ifs, hdr_line));
        STUTTO_ASSERT(std::getline(ifs, sum_line));
        const auto sum = nlohmann::json::parse(sum_line);
        STUTTO_ASSERT(!sum.contains("capture_mode"));
    }

    // 3. SessionBundleExporter preserves mixed-mode per-report capture_mode alongside summary & config_snapshot
    {
        stuttometer::DiagnosticReport r_mon{};
        r_mon.capture_mode = stuttometer::CaptureMode::MONITOR_ALL;
        r_mon.trigger.source = stuttometer::TriggerSource::DXGI_PRESENT_STUTTER;
        r_mon.trigger.target_pid = 1001;

        stuttometer::DiagnosticReport r_tgt{};
        r_tgt.capture_mode = stuttometer::CaptureMode::TARGETED;
        r_tgt.trigger.source = stuttometer::TriggerSource::DXGI_PRESENT_STUTTER;
        r_tgt.trigger.target_pid = 2002;

        std::vector<stuttometer::DiagnosticReport> reports = { r_mon, r_tgt };
        stuttometer::BenchmarkSummary summary{};
        summary.capture_mode = stuttometer::CaptureMode::TARGETED;
        summary.target_pid = 2002;
        const nlohmann::json cfg_snap = {
            {"capture_mode", "targeted"},
            {"provider_tier", "standard"}
        };

        std::string out_json;
        STUTTO_ASSERT(stuttometer::SessionBundleExporter::export_session_string(
            out_json, reports, summary, /*redact=*/true, nullptr, &cfg_snap
        ));
        const auto j = nlohmann::json::parse(out_json);
        STUTTO_ASSERT(j["config_snapshot"]["capture_mode"] == "targeted");
        STUTTO_ASSERT(j["benchmark_summary"]["capture_mode"] == "targeted");
        STUTTO_ASSERT(j["reports"].size() == 2);
        STUTTO_ASSERT(j["reports"][0]["configuration"]["capture_mode"] == "monitor_all");
        STUTTO_ASSERT(j["reports"][1]["configuration"]["capture_mode"] == "targeted");
    }

    std::filesystem::remove_all(tmp_dir, ec);
    std::cout << "  -> CaptureMode SessionBundle tests PASSED.\n";
}

int main() {
    test_writer_header_flush_and_reopen();
    test_writer_redaction_and_cli_summary();
    test_exporter_single_file();
    test_exporter_v1_1_annotation_and_raw_window();
    test_summary_pid_correlation_and_string_scrubbing();
    test_config_snapshot_nested_arrays_and_strings();
    test_annotation_utf8_truncation_and_redact_addresses();
    test_raw_window_redact_addresses_all_categories();
    test_bundle_invalid_utf8_and_atomic_export();
    test_phase5_filename_uniqueness_append_newline_and_annotation_redaction();
    test_phase7_config_id_remap_and_summary_latch();
    test_capture_mode_in_bundle_and_cli_summary();
    std::cout << "[PASS] All SessionBundle tests passed!\n";
    return 0;
}
