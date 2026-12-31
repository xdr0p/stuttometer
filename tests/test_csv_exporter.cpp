#include "test_common.hpp"
#include "stuttometer/csv_exporter.hpp"
#include "stuttometer/privilege_utils.hpp"
#include <iostream>
#include <fstream>
#include <iomanip>
#include <locale>
#include <sstream>
#include <vector>
#include <string>
#include <chrono>
#include <thread>
#include <filesystem>

static void test_csv_export_and_crlf() {
    std::cout << "[TEST] Validating CSV Export and RFC 4180 CRLF format...\n";

    const std::filesystem::path test_dir = std::filesystem::temp_directory_path() / "stutto_test_csv_crlf";
    std::filesystem::create_directories(test_dir);
    const std::filesystem::path csv_path = test_dir / "sample_pacing.csv";

    stuttometer::DiagnosticReport report;
    stuttometer::FrameTimelinePoint p1;
    p1.frame_index = 0;
    p1.relative_index = -1;
    p1.qpc_timestamp = 1000000;
    p1.duration_ms = 16.6667;
    p1.offset_from_trigger_ms = -16.6667;
    p1.is_trigger_frame = false;
    p1.is_pacing_stall = false;

    stuttometer::FrameTimelinePoint p2;
    p2.frame_index = 1;
    p2.relative_index = 0;
    p2.qpc_timestamp = 1100000;
    p2.duration_ms = 45.1234;
    p2.offset_from_trigger_ms = 0.0;
    p2.is_trigger_frame = true;
    p2.is_pacing_stall = true;

    report.frame_timeline.push_back(p1);
    report.frame_timeline.push_back(p2);

    bool ok = stuttometer::csv::export_to_file(report, csv_path);
    STUTTO_ASSERT(ok);

    // Read back in strict binary mode
    std::ifstream in(csv_path, std::ios::binary);
    STUTTO_ASSERT(in.is_open());
    std::string content((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    in.close();

    // Verify CRLF: each line must end with \r\n, no \r\r\n
    size_t cr_count = 0;
    size_t lf_count = 0;
    for (size_t i = 0; i < content.size(); ++i) {
        if (content[i] == '\r') {
            cr_count++;
            STUTTO_ASSERT(i + 1 < content.size() && content[i + 1] == '\n');
        } else if (content[i] == '\n') {
            lf_count++;
            STUTTO_ASSERT(i > 0 && content[i - 1] == '\r');
        }
    }
    STUTTO_ASSERT(cr_count == 3); // header + 2 rows
    STUTTO_ASSERT(lf_count == 3);
    STUTTO_ASSERT(content.find("\r\r\n") == std::string::npos);

    // Check header
    const std::string expected_header = "frame_index,relative_index,qpc_timestamp,duration_ms,offset_from_trigger_ms,is_trigger_frame,is_pacing_stall,is_relative_spike\r\n";
    STUTTO_ASSERT(content.rfind(expected_header, 0) == 0);

    // Check data row contents
    STUTTO_ASSERT(content.find("0,-1,1000000,16.6667,-16.6667,false,false,false\r\n") != std::string::npos);
    STUTTO_ASSERT(content.find("1,0,1100000,45.1234,0.0000,true,true,false\r\n") != std::string::npos);

    std::filesystem::remove_all(test_dir);
    std::cout << "  -> CSV CRLF and value formatting PASSED.\n";
}

static void test_directory_rotation() {
    std::cout << "[TEST] Validating Neutral Directory Rotation Retention Cap...\n";

    const std::filesystem::path test_dir = std::filesystem::temp_directory_path() / "stutto_test_csv_rot";
    std::filesystem::remove_all(test_dir);
    std::filesystem::create_directories(test_dir);

    // Create 105 files with prefix stutto_pacing_ and .csv extension
    // Assign varying last_write_time to ensure deterministic age ordering
    auto now = std::filesystem::file_time_type::clock::now();
    for (int i = 0; i < 105; ++i) {
        std::filesystem::path fpath = test_dir / ("stutto_pacing_" + std::to_string(i) + ".csv");
        std::ofstream out(fpath, std::ios::binary);
        out << "test";
        out.close();
        auto ftime = now - std::chrono::minutes(105 - i); // oldest has largest negative offset
        std::filesystem::last_write_time(fpath, ftime);
    }

    // Also create 2 unrelated files that should NOT be rotated
    {
        std::ofstream out(test_dir / "unrelated.csv", std::ios::binary);
        out << "keep";
    }
    {
        std::ofstream out(test_dir / "stutto_report_1.json", std::ios::binary);
        out << "keep";
    }

    // Retain 100
    stuttometer::rotate_directory_by_prefix(test_dir, "stutto_pacing_", ".csv", 100);

    // Verify 100 matching files remain
    size_t matching_count = 0;
    for (const auto& entry : std::filesystem::directory_iterator(test_dir)) {
        if (entry.is_regular_file() && entry.path().extension() == ".csv") {
            const std::string fname = entry.path().filename().string();
            if (fname.rfind("stutto_pacing_", 0) == 0) {
                matching_count++;
            }
        }
    }
    STUTTO_ASSERT(matching_count == 100);

    // Oldest 5 (i = 0, 1, 2, 3, 4) should have been deleted
    for (int i = 0; i < 5; ++i) {
        std::filesystem::path old_path = test_dir / ("stutto_pacing_" + std::to_string(i) + ".csv");
        STUTTO_ASSERT(!std::filesystem::exists(old_path));
    }
    // Newer files (i = 5 .. 104) must still exist
    for (int i = 5; i < 105; ++i) {
        std::filesystem::path keep_path = test_dir / ("stutto_pacing_" + std::to_string(i) + ".csv");
        STUTTO_ASSERT(std::filesystem::exists(keep_path));
    }

    // Unrelated files must still exist
    STUTTO_ASSERT(std::filesystem::exists(test_dir / "unrelated.csv"));
    STUTTO_ASSERT(std::filesystem::exists(test_dir / "stutto_report_1.json"));

    std::filesystem::remove_all(test_dir);
    std::cout << "  -> Directory rotation retention cap PASSED.\n";
}

static void test_csv_field_escaping() {
    std::cout << "[TEST] Validating RFC 4180 CSV Field Escaping & Baseline Byte-Identity...\n";

    using stuttometer::csv::escape_csv_field;

    // 1. Standard fields without special characters returned unquoted and unchanged
    STUTTO_ASSERT(escape_csv_field("frame_index") == "frame_index");
    STUTTO_ASSERT(escape_csv_field("12345") == "12345");
    STUTTO_ASSERT(escape_csv_field("") == "");
    STUTTO_ASSERT(escape_csv_field("hello_world_test") == "hello_world_test");

    // 2. Commas require quoting
    STUTTO_ASSERT(escape_csv_field("hello,world") == "\"hello,world\"");

    // 3. Quotes require wrapping and doubling
    STUTTO_ASSERT(escape_csv_field("quote \"test\" here") == "\"quote \"\"test\"\" here\"");

    // 4. Newlines and carriage returns require quoting
    STUTTO_ASSERT(escape_csv_field("line1\r\nline2") == "\"line1\r\nline2\"");
    STUTTO_ASSERT(escape_csv_field("line1\nline2") == "\"line1\nline2\"");

    // 5. Complex combination of quote, comma, and newline
    STUTTO_ASSERT(escape_csv_field("a,\"b\"\r\nc") == "\"a,\"\"b\"\"\r\nc\"");

    // 6. Verify export_to_stream output is 100% byte-identical to baseline format
    stuttometer::DiagnosticReport report;
    stuttometer::FrameTimelinePoint p1;
    p1.frame_index = 0;
    p1.relative_index = -1;
    p1.qpc_timestamp = 1000000;
    p1.duration_ms = 16.6667;
    p1.offset_from_trigger_ms = -16.6667;
    p1.is_trigger_frame = false;
    p1.is_pacing_stall = false;

    stuttometer::FrameTimelinePoint p2;
    p2.frame_index = 1;
    p2.relative_index = 0;
    p2.qpc_timestamp = 1100000;
    p2.duration_ms = 45.1234;
    p2.offset_from_trigger_ms = 0.0;
    p2.is_trigger_frame = true;
    p2.is_pacing_stall = true;

    report.frame_timeline.push_back(p1);
    report.frame_timeline.push_back(p2);

    std::ostringstream ss;
    stuttometer::csv::export_to_stream(report, ss);
    const std::string csv_out = ss.str();

    const std::string baseline = 
        "frame_index,relative_index,qpc_timestamp,duration_ms,offset_from_trigger_ms,is_trigger_frame,is_pacing_stall,is_relative_spike\r\n"
        "0,-1,1000000,16.6667,-16.6667,false,false,false\r\n"
        "1,0,1100000,45.1234,0.0000,true,true,false\r\n";

    STUTTO_ASSERT(csv_out == baseline);

    std::cout << "  -> RFC 4180 CSV escaping and baseline byte-identity PASSED.\n";
}

static void test_csv_stream_state_preservation() {
    std::cout << "[TEST] Validating CSV stream formatting state preservation...\n";

    stuttometer::DiagnosticReport report;
    stuttometer::FrameTimelinePoint pt;
    pt.frame_index = 1;
    pt.relative_index = 0;
    pt.qpc_timestamp = 1100000;
    pt.duration_ms = 45.1234;
    pt.offset_from_trigger_ms = 0.0;
    report.frame_timeline.push_back(pt);

    std::ostringstream ss;
    ss << std::scientific << std::setprecision(2);
    const std::ios::fmtflags orig_flags = ss.flags();
    const std::streamsize orig_prec = ss.precision();

    stuttometer::csv::export_to_stream(report, ss);

    STUTTO_ASSERT(ss.flags() == orig_flags);
    STUTTO_ASSERT(ss.precision() == orig_prec);

    std::ostringstream after;
    after.flags(ss.flags());
    after.precision(ss.precision());
    after << 12.3456;
    STUTTO_ASSERT(after.str().find('e') != std::string::npos);

    std::cout << "  -> CSV stream formatting state preservation PASSED.\n";
}

static void test_csv_export_to_file_flush_and_error() {
    std::cout << "[TEST] Validating csv::export_to_file flush and error handling...\n";
    stuttometer::DiagnosticReport report;
    stuttometer::FrameTimelinePoint pt;
    pt.frame_index = 1;
    pt.relative_index = 0;
    pt.qpc_timestamp = 1100000;
    pt.duration_ms = 25.0;
    report.frame_timeline.push_back(pt);

    const std::filesystem::path dir = std::filesystem::temp_directory_path() / "stuttometer_csv_flush_test";
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
    std::filesystem::create_directories(dir, ec);

    // Writing to an existing directory path must fail and return false
    STUTTO_ASSERT(!stuttometer::csv::export_to_file(report, dir));

    const std::filesystem::path file_path = dir / "out.csv";
    STUTTO_ASSERT(stuttometer::csv::export_to_file(report, file_path));
    STUTTO_ASSERT(std::filesystem::exists(file_path));
    STUTTO_ASSERT(std::filesystem::file_size(file_path) > 0);

    std::filesystem::remove_all(dir, ec);
    std::cout << "  -> CSV export_to_file flush and error handling PASSED.\n";
}

static void test_csv_locale_independence_and_restoration() {
    std::cout << "[TEST] Validating CSV locale independence & StreamStateRestorer locale restore (C3-11)...\n";

    struct CommaDecimalNumpunct : std::numpunct<char> {
    protected:
        char do_decimal_point() const override { return ','; }
        char do_thousands_sep() const override { return '.'; }
        std::string do_grouping() const override { return "\3"; }
    };

    stuttometer::DiagnosticReport report{};
    stuttometer::FrameTimelinePoint pt{};
    pt.frame_index = 1;
    pt.relative_index = 0;
    pt.qpc_timestamp = 1100000;
    pt.duration_ms = 45.1234;
    pt.offset_from_trigger_ms = -16.6667;
    report.frame_timeline.push_back(pt);

    std::ostringstream ss;
    ss.imbue(std::locale(std::locale::classic(), new CommaDecimalNumpunct()));

    stuttometer::csv::export_to_stream(report, ss);
    const std::string csv_out = ss.str();
    STUTTO_ASSERT(csv_out.find("1100000,45.1234,-16.6667") != std::string::npos);

    // Verify StreamStateRestorer restored the caller's custom locale
    ss.str("");
    ss.clear();
    ss << 1234.5;
    STUTTO_ASSERT(ss.str() == "1.234,5");

    std::cout << "  -> CSV locale independence & restoration (C3-11) PASSED.\n";
}

static void test_directory_rotation_unicode_filenames() {
    std::cout << "[TEST] Validating Unicode (CJK/Cyrillic) filenames in rotate_directory_by_prefix (H-5)...\n";

    std::error_code ec;
    const std::filesystem::path test_dir = std::filesystem::temp_directory_path() / L"stutto_rot_uni_\u65e5\u672c\u8a9e_\u041f\u0440\u0438\u0432\u0435\u0442";
    std::filesystem::remove_all(test_dir, ec);
    std::filesystem::create_directories(test_dir, ec);
    STUTTO_ASSERT(!ec);

    const std::string prefix_utf8 = "stutto_\xe6\x97\xa5\xe6\x9c\xac_\xd0\x9f\xd1\x80\xd0\xb8\xd0\xb2\xd0\xb5\xd1\x82_";
    const std::wstring prefix_w = L"stutto_\u65e5\u672c_\u041f\u0440\u0438\u0432\u0435\u0442_";
    const auto now = std::filesystem::file_time_type::clock::now();

    for (int i = 0; i < 6; ++i) {
        const std::filesystem::path fpath = test_dir / (prefix_w + std::to_wstring(i) + L".csv");
        std::ofstream out(fpath, std::ios::binary);
        out << "ok";
        out.close();
        std::filesystem::last_write_time(fpath, now - std::chrono::minutes(6 - i), ec);
    }

    // Unrelated Unicode file must remain untouched
    const std::filesystem::path keep_other = test_dir / L"keep_\u4e2d\u6587.csv";
    {
        std::ofstream out(keep_other, std::ios::binary);
        out << "keep";
    }

    stuttometer::rotate_directory_by_prefix(test_dir, prefix_utf8, ".csv", 3);

    // Oldest 3 (0, 1, 2) deleted; newest 3 (3, 4, 5) kept
    for (int i = 0; i < 3; ++i) {
        STUTTO_ASSERT(!std::filesystem::exists(test_dir / (prefix_w + std::to_wstring(i) + L".csv")));
    }
    for (int i = 3; i < 6; ++i) {
        STUTTO_ASSERT(std::filesystem::exists(test_dir / (prefix_w + std::to_wstring(i) + L".csv")));
    }
    STUTTO_ASSERT(std::filesystem::exists(keep_other));

    std::filesystem::remove_all(test_dir, ec);
    std::cout << "  -> Unicode directory rotation (H-5) PASSED.\n";
}

static void test_csv_inherited_hex_showbase_showpos_isolation() {
    std::cout << "[TEST] Phase 7 CSV: Inherited std::hex / std::showbase / std::showpos isolation (A-50)...\n";
    stuttometer::DiagnosticReport report{};
    stuttometer::FrameTimelinePoint pt{};
    pt.frame_index = 10;
    pt.relative_index = 2;
    pt.qpc_timestamp = 123456;
    pt.duration_ms = 16.6667;
    pt.offset_from_trigger_ms = 5.0;
    pt.is_trigger_frame = true;
    report.frame_timeline.push_back(pt);

    std::ostringstream oss;
    oss << std::hex << std::showbase << std::showpos;
    stuttometer::csv::export_to_stream(report, oss);
    const std::string csv_text = oss.str();
    STUTTO_ASSERT(csv_text.find("0x") == std::string::npos);
    STUTTO_ASSERT(csv_text.find("10,+2,123456") == std::string::npos);
    STUTTO_ASSERT(csv_text.find("10,2,123456,16.6667,5.0000,true,false,false") != std::string::npos);
    std::cout << "  -> Inherited stream flag isolation PASSED.\n";
}

int main() {
    std::cout << "=== Stuttometer CSV Exporter Unit Tests ===\n";
    try {
        test_csv_export_and_crlf();
        test_directory_rotation();
        test_directory_rotation_unicode_filenames();
        test_csv_field_escaping();
        test_csv_stream_state_preservation();
        test_csv_export_to_file_flush_and_error();
        test_csv_locale_independence_and_restoration();
        test_csv_inherited_hex_showbase_showpos_isolation();
        std::cout << ">>> All CSV Exporter tests PASSED! <<<\n\n";
        return 0;
    } catch (const std::exception& e) {
        std::cerr << "\n[TEST FAILED] Exception: " << e.what() << "\n";
        return 1;
    }
}
