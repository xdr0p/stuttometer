#include "test_common.hpp"
#include "stuttometer/internal/id_remapper.hpp"
#include "stuttometer/internal/redaction_utils.hpp"
#include "stuttometer/json_reporter.hpp"
#include <algorithm>
#include <iostream>

static void test_basic_mapping_and_constants() {
    std::cout << "[TEST] IdRemapper constants (0, 4) and deterministic sequence...\n";
    stuttometer::IdRemapper remapper;

    STUTTO_ASSERT(remapper.map_id(0) == 0);
    STUTTO_ASSERT(remapper.map_id(4) == 4);

    STUTTO_ASSERT(remapper.map_id(1234) == 1);
    STUTTO_ASSERT(remapper.map_id(5678) == 2);
    STUTTO_ASSERT(remapper.map_id(9012) == 3);
    // Must skip 4 (Windows System PID)
    STUTTO_ASSERT(remapper.map_id(3456) == 5);

    // Idempotent on repeat
    STUTTO_ASSERT(remapper.map_id(1234) == 1);
    STUTTO_ASSERT(remapper.map_id(3456) == 5);
}

static void test_report_seeding_and_text_remap() {
    std::cout << "[TEST] IdRemapper report seeding and boundary-safe text rewriting...\n";
    stuttometer::DiagnosticReport report;
    report.trigger.target_pid = 7788;
    report.trigger.target_tid = 9911;
    report.attribution_pid = 4; // System

    stuttometer::Diagnosis diag;
    diag.rank = 1;
    diag.hypothesis = "context_switch_interference";
    diag.summary = "PID 7788 (Thread 9911) preempted by PID 4; offset -7788ms, 7788.5ms, 0x7788ABCD, Thread-9911.";
    stuttometer::EvidenceItem ev;
    ev.pid = 7788;
    ev.secondary_pid = 4455;
    ev.secondary_tid = 6677;
    ev.extra_info = "Preempted by PID 4455 TID 6677";
    diag.evidence.push_back(ev);
    report.diagnoses.push_back(diag);

    stuttometer::IdRemapper remapper;
    remapper.seed_from_report(report);

    STUTTO_ASSERT(remapper.map_id(7788) == 1);
    STUTTO_ASSERT(remapper.map_id(9911) == 2);
    STUTTO_ASSERT(remapper.map_id(4) == 4);
    STUTTO_ASSERT(remapper.map_id(4455) == 3);
    STUTTO_ASSERT(remapper.map_id(6677) == 5);

    const std::string remapped_summary = remapper.remap_text(diag.summary);
    STUTTO_ASSERT(remapped_summary.find("PID 1 (Thread 2)") != std::string::npos);
    STUTTO_ASSERT(remapped_summary.find("PID 4;") != std::string::npos);
    STUTTO_ASSERT(remapped_summary.find("Thread-2.") != std::string::npos);
    // Non-IDs must remain untouched
    STUTTO_ASSERT(remapped_summary.find("-7788ms") != std::string::npos);
    STUTTO_ASSERT(remapped_summary.find("7788.5ms") != std::string::npos);
    STUTTO_ASSERT(remapped_summary.find("0x7788ABCD") != std::string::npos);

    const std::string remapped_extra = remapper.remap_text(ev.extra_info);
    STUTTO_ASSERT(remapped_extra == "Preempted by PID 3 TID 5");
}

static void test_cross_digit_collision_safety() {
    std::cout << "[TEST] IdRemapper no double-substitution on colliding numeric outputs...\n";
    stuttometer::IdRemapper remapper;
    // Map 2 -> 1, 1 -> 2
    STUTTO_ASSERT(remapper.map_id(2) == 1);
    STUTTO_ASSERT(remapper.map_id(1) == 2);

    const std::string out = remapper.remap_text("PID 2 vs PID 1");
    STUTTO_ASSERT(out == "PID 1 vs PID 2");
}

static void test_hex_adjacent_id_boundary_matching() {
    std::cout << "[TEST] IdRemapper hex-adjacent boundary matching (PID1234 vs 0xab1234cd)...\n";
    stuttometer::IdRemapper remapper;
    STUTTO_ASSERT(remapper.map_id(1234) == 1);
    STUTTO_ASSERT(remapper.map_id(5678) == 2);
    STUTTO_ASSERT(remapper.map_id(4321) == 3);

    const std::string input = "PID 1234 TID:5678 Thread-4321 ptr=0x1234 addr=0xab1234cd dur=1234ms";
    const std::string out = remapper.remap_text(input);
    STUTTO_ASSERT(out == "PID 1 TID:2 Thread-3 ptr=0x1234 addr=0xab1234cd dur=1234ms");
    STUTTO_ASSERT(stuttometer::is_id_boundary_match("PID1234", 3, 4));
    STUTTO_ASSERT(stuttometer::is_id_boundary_match("TID5678", 3, 4));
    STUTTO_ASSERT(stuttometer::is_id_boundary_match("id4321", 2, 4));
    STUTTO_ASSERT(!stuttometer::is_id_boundary_match("0x1234", 2, 4));
    STUTTO_ASSERT(!stuttometer::is_id_boundary_match("0xab1234cd", 4, 4));
}

static void test_audio_origin_pid_remapping() {
    std::cout << "[TEST] IdRemapper and collect_report_ids handle audio_origin_pid with empty diagnoses...\n";
    stuttometer::DiagnosticReport report;
    report.trigger.source = stuttometer::TriggerSource::AUDIO_GLITCH;
    report.trigger.target_pid = 0;
    report.trigger.target_tid = 0;
    report.trigger.audio_origin_pid = 14716;

    stuttometer::IdRemapper remapper;
    remapper.seed_from_report(report);
    STUTTO_ASSERT(remapper.map_id(14716) == 1);

    const auto ids = stuttometer::collect_report_ids(report);
    STUTTO_ASSERT(std::find(ids.begin(), ids.end(), 14716U) != ids.end());
}

static void test_underscore_pid_seeding_and_extract_boundaries() {
    std::cout << "[TEST] IdRemapper PID_underscore seeding/remapping (H-10) & extract boundary check (L-12)...\n";
    stuttometer::DiagnosticReport report{};
    report.target_process = "Worker PID_18420";
    report.attribution_process = "Helper PID_22334";
    stuttometer::Diagnosis diag{};
    stuttometer::EvidenceItem ev{};
    ev.driver_module = "mod PID_33445";
    diag.evidence.push_back(ev);
    report.diagnoses.push_back(diag);

    stuttometer::IdRemapper remapper;
    remapper.seed_from_report(report);
    STUTTO_ASSERT(remapper.map_id(18420) == 1);
    STUTTO_ASSERT(remapper.map_id(22334) == 2);
    STUTTO_ASSERT(remapper.map_id(33445) == 3);

    const std::string remapped = remapper.remap_text("PID_18420 vs my_pid_123 and PID_22334");
    STUTTO_ASSERT(remapped == "PID_1 vs my_pid_123 and PID_2");

    std::vector<uint32_t> extracted;
    stuttometer::extract_ids_from_text_impl("PID 12.5 PID -99 PID 0x1234 PID_456 my_pid_789", extracted);
    STUTTO_ASSERT(extracted.size() == 1);
    STUTTO_ASSERT(extracted[0] == 456U);
}

static void test_phase7_marker_separators_and_adjacent_digits() {
    std::cout << "[TEST] Phase 7 IdRemapper: PID1234, PID(7788), TID[9911], PID\\t4455 (A-45)...\n";
    stuttometer::IdRemapper remapper;
    remapper.map_id(1234);
    remapper.map_id(7788);
    remapper.map_id(9911);
    remapper.map_id(4455);
    const std::string out = remapper.remap_text("PID1234 PID(7788) TID[9911] PID\t4455");
    STUTTO_ASSERT(out.find("1234") == std::string::npos);
    STUTTO_ASSERT(out.find("7788") == std::string::npos);
    STUTTO_ASSERT(out.find("9911") == std::string::npos);
    STUTTO_ASSERT(out.find("4455") == std::string::npos);
    STUTTO_ASSERT(out == "PID1 PID(2) TID[3] PID\t5");
}

int main() {
    test_basic_mapping_and_constants();
    test_report_seeding_and_text_remap();
    test_cross_digit_collision_safety();
    test_hex_adjacent_id_boundary_matching();
    test_audio_origin_pid_remapping();
    test_underscore_pid_seeding_and_extract_boundaries();
    test_phase7_marker_separators_and_adjacent_digits();
    std::cout << "All IdRemapper tests PASSED.\n";
    return 0;
}
