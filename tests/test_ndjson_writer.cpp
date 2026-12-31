#include "test_common.hpp"
#include "stuttometer/ndjson_writer.hpp"
#include "stuttometer/trigger_engine.hpp"
#include "nlohmann/json.hpp"
#include <iostream>
#include <fstream>
#include <thread>
#include <vector>
#include <filesystem>
#include <string>
#ifdef _WIN32
#include <windows.h>
#endif

static void test_ndjson_line_schema() {
    std::cout << "[TEST] Validating NDJSON Line Schema...\n";

    const std::filesystem::path test_dir = std::filesystem::temp_directory_path() / "stutto_test_ndjson_schema";
    std::filesystem::remove_all(test_dir);
    std::filesystem::create_directories(test_dir);
    const std::filesystem::path file_path = test_dir / "schema_test.ndjson";

    {
        auto writer = stuttometer::NdjsonWriter::create_for_file(file_path, 10 * 1024 * 1024, 3);
        STUTTO_ASSERT(writer != nullptr);

        stuttometer::EtwEventRecord rec{};
        rec.category = static_cast<uint16_t>(stuttometer::EventCategory::DXGI);
        rec.event_id = 43;
        rec.pid = 4321;
        rec.tid = 8765;
        rec.cpu_index = 2;
        rec.duration_us = 16670;
        rec.qpc_timestamp = 9876543210ULL;
        rec.auxiliary_data = 12345ULL;
        rec.flags = 7;
        rec.payload.dxgi_present.sync_interval = 1;
        rec.payload.dxgi_present.present_flags = 0x200;

        bool pushed = writer->push(rec);
        STUTTO_ASSERT(pushed);
        writer->stop();
    }

    // Read back and parse JSON
    std::ifstream in(file_path);
    STUTTO_ASSERT(in.is_open());
    std::string line;
    STUTTO_ASSERT(std::getline(in, line));
    in.close();

    auto j = nlohmann::json::parse(line);
    STUTTO_ASSERT(j["v"] == stuttometer::NDJSON_LINE_SCHEMA_VERSION);
    STUTTO_ASSERT(j["v"] == 3);
    STUTTO_ASSERT(j.contains("op"));
    STUTTO_ASSERT(j["ts_qpc"] == 9876543210ULL);
    STUTTO_ASSERT(j["cat"] == "DXGI");
    STUTTO_ASSERT(j["id"] == 43);
    STUTTO_ASSERT(j["pid"] == 4321);
    STUTTO_ASSERT(j["tid"] == 8765);
    STUTTO_ASSERT(j["cpu"] == 2);
    STUTTO_ASSERT(j["dur_us"] == 16670);
    STUTTO_ASSERT(j["aux"] == 12345ULL);
    STUTTO_ASSERT(j["flags"] == 7);
    STUTTO_ASSERT(j.contains("p"));
    uint64_t decoded_p = j["p"].get<uint64_t>();
    stuttometer::EtwEventRecord roundtrip{};
    std::memcpy(&roundtrip.payload, &decoded_p, sizeof(decoded_p));
    STUTTO_ASSERT(roundtrip.payload.dxgi_present.sync_interval == 1);
    STUTTO_ASSERT(roundtrip.payload.dxgi_present.present_flags == 0x200);

    std::filesystem::remove_all(test_dir);
    std::cout << "  -> NDJSON schema verification PASSED.\n";
}

static void test_deterministic_saturation() {
    std::cout << "[TEST] Validating Deterministic Saturation (65536 capacity)...\n";

    const std::filesystem::path test_dir = std::filesystem::temp_directory_path() / "stutto_test_ndjson_sat";
    std::filesystem::remove_all(test_dir);
    std::filesystem::create_directories(test_dir);
    const std::filesystem::path file_path = test_dir / "saturation.ndjson";

    auto writer = stuttometer::NdjsonWriter::create_for_file(file_path, 100 * 1024 * 1024, 3);
    STUTTO_ASSERT(writer != nullptr);

    // Pause worker thread before any pushes occur
    writer->pause_worker_for_test();

    stuttometer::EtwEventRecord rec{};
    rec.category = static_cast<uint16_t>(stuttometer::EventCategory::DXGI);
    rec.event_id = 43;
    rec.pid = 1000;

    // Push exactly 65,536 records into the un-drained ring buffer
    for (size_t i = 0; i < 65536; ++i) {
        rec.qpc_timestamp = i;
        bool ok = writer->push(rec);
        if (!ok) {
            std::cerr << "Failed push at index: " << i << "\n";
        }
        STUTTO_ASSERT(ok);
    }

    // Next 100 pushes MUST fail and increment dropped_records_
    for (size_t i = 0; i < 100; ++i) {
        rec.qpc_timestamp = 65536 + i;
        bool ok = writer->push(rec);
        STUTTO_ASSERT(!ok);
    }

    STUTTO_ASSERT(writer->dropped_records() == 100);

    // Resume worker thread to drain buffer
    writer->resume_worker_for_test();

    // Stop synchronously drains all 65,536 records and closes file
    writer->stop();

    STUTTO_ASSERT(writer->written_records() == 65536);
    STUTTO_ASSERT(writer->dropped_records() == 100);

    std::filesystem::remove_all(test_dir);
    std::cout << "  -> Deterministic saturation PASSED (65536 written, 100 dropped).\n";
}

static void test_mpsc_concurrency_stress() {
    std::cout << "[TEST] Validating MPSC Concurrency Stress (8 threads x 5000 records)...\n";

    const std::filesystem::path test_dir = std::filesystem::temp_directory_path() / "stutto_test_ndjson_mpsc";
    std::filesystem::remove_all(test_dir);
    std::filesystem::create_directories(test_dir);
    const std::filesystem::path file_path = test_dir / "mpsc_stress.ndjson";

    auto writer = stuttometer::NdjsonWriter::create_for_file(file_path, 100 * 1024 * 1024, 3);
    STUTTO_ASSERT(writer != nullptr);

    constexpr size_t THREAD_COUNT = 8;
    constexpr size_t RECORDS_PER_THREAD = 5000;

    std::vector<std::thread> producers;
    producers.reserve(THREAD_COUNT);

    for (size_t t = 0; t < THREAD_COUNT; ++t) {
        producers.emplace_back([&writer, t]() {
            stuttometer::EtwEventRecord rec{};
            rec.category = static_cast<uint16_t>(stuttometer::EventCategory::DPC);
            rec.event_id = 1;
            rec.pid = 4;
            rec.cpu_index = static_cast<uint8_t>(t);
            for (size_t i = 0; i < RECORDS_PER_THREAD; ++i) {
                rec.qpc_timestamp = (t * 1000000) + i;
                writer->push(rec);
            }
        });
    }

    for (auto& t : producers) {
        t.join();
    }

    writer->stop();

    const uint64_t written = writer->written_records();
    const uint64_t dropped = writer->dropped_records();
    STUTTO_ASSERT(written + dropped == THREAD_COUNT * RECORDS_PER_THREAD);
    STUTTO_ASSERT(written > 0);

    std::filesystem::remove_all(test_dir);
    std::cout << "  -> MPSC concurrency stress PASSED (" << written << " written, " << dropped << " dropped).\n";
}

static void test_file_rotation() {
    std::cout << "[TEST] Validating File Rotation bounded to max_files...\n";

    const std::filesystem::path test_dir = std::filesystem::temp_directory_path() / "stutto_test_ndjson_rot";
    std::filesystem::remove_all(test_dir);
    std::filesystem::create_directories(test_dir);
    const std::filesystem::path file_path = test_dir / "trace.ndjson";

    // 1. max_files = 3, small max_bytes = 4096 bytes (~30 lines)
    {
        auto writer = stuttometer::NdjsonWriter::create_for_file(file_path, 4096, 3);
        STUTTO_ASSERT(writer != nullptr);

        stuttometer::EtwEventRecord rec{};
        rec.category = static_cast<uint16_t>(stuttometer::EventCategory::DISK);
        rec.event_id = 10;
        rec.pid = 1234;

        // Push enough records to cause multiple rotations (> 200 records * ~130 bytes > 26KB)
        for (size_t i = 0; i < 200; ++i) {
            rec.qpc_timestamp = i;
            writer->push(rec);
        }

        writer->stop();

        // Check files on disk: trace.ndjson, trace.ndjson.1, trace.ndjson.2 should exist
        // trace.ndjson.3 must NOT exist
        STUTTO_ASSERT(std::filesystem::exists(file_path));
        STUTTO_ASSERT(std::filesystem::exists(file_path.string() + ".1"));
        STUTTO_ASSERT(std::filesystem::exists(file_path.string() + ".2"));
        STUTTO_ASSERT(!std::filesystem::exists(file_path.string() + ".3"));
    }

    std::filesystem::remove_all(test_dir);
    std::filesystem::create_directories(test_dir);

    // 2. max_files = 2: Exactly 2 files (trace.ndjson, trace.ndjson.1), no trace.ndjson.2
    {
        auto writer = stuttometer::NdjsonWriter::create_for_file(file_path, 4096, 2);
        STUTTO_ASSERT(writer != nullptr);

        stuttometer::EtwEventRecord rec{};
        rec.category = static_cast<uint16_t>(stuttometer::EventCategory::DISK);
        rec.event_id = 10;
        rec.pid = 1234;

        for (size_t i = 0; i < 200; ++i) {
            rec.qpc_timestamp = i;
            writer->push(rec);
        }

        writer->stop();

        STUTTO_ASSERT(std::filesystem::exists(file_path));
        STUTTO_ASSERT(std::filesystem::exists(file_path.string() + ".1"));
        STUTTO_ASSERT(!std::filesystem::exists(file_path.string() + ".2"));
    }

    std::filesystem::remove_all(test_dir);
    std::filesystem::create_directories(test_dir);

    // 3. max_files = 1: Truncation behavior, no .1 files created
    {
        auto writer = stuttometer::NdjsonWriter::create_for_file(file_path, 2048, 1);
        STUTTO_ASSERT(writer != nullptr);

        stuttometer::EtwEventRecord rec{};
        rec.category = static_cast<uint16_t>(stuttometer::EventCategory::DISK);
        rec.event_id = 10;
        rec.pid = 1234;

        for (size_t i = 0; i < 100; ++i) {
            rec.qpc_timestamp = i;
            writer->push(rec);
        }

        writer->stop();

        STUTTO_ASSERT(std::filesystem::exists(file_path));
        STUTTO_ASSERT(!std::filesystem::exists(file_path.string() + ".1"));
        // Final file size should be within bounds
        auto sz = std::filesystem::file_size(file_path);
        STUTTO_ASSERT(sz <= 3000); // within 1-2 lines of 2048
    }

    std::filesystem::remove_all(test_dir);
    std::cout << "  -> File rotation bounding PASSED (max_files = 3, 2, 1).\n";
}

static void test_ndjson_idle_wakeup_and_stop() {
    std::cout << "[TEST] Validating NDJSON idle wakeup, pause/resume, and instant stop...\n";

    const std::filesystem::path test_dir = std::filesystem::temp_directory_path() / "stutto_test_ndjson_idle";
    std::filesystem::remove_all(test_dir);
    std::filesystem::create_directories(test_dir);
    const std::filesystem::path file_path = test_dir / "idle_test.ndjson";

    auto writer = stuttometer::NdjsonWriter::create_for_file(file_path, 10 * 1024 * 1024, 3);
    STUTTO_ASSERT(writer != nullptr);

    // Let the worker enter its idle state (wait on resume_cv_ with 2ms timeout)
    std::this_thread::sleep_for(std::chrono::milliseconds(10));

    // 1. Verify pause_worker_for_test wakes worker instantly and pauses it
    auto t0 = std::chrono::steady_clock::now();
    writer->pause_worker_for_test();
    auto t_pause = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
    STUTTO_ASSERT(t_pause < 100); // Should be nearly instantaneous

    // 2. Push an event while paused
    stuttometer::EtwEventRecord rec{};
    rec.category = static_cast<uint16_t>(stuttometer::EventCategory::DXGI);
    rec.event_id = 43;
    rec.pid = 1234;
    rec.qpc_timestamp = 100;
    STUTTO_ASSERT(writer->push(rec));

    auto wait_for_written = [&](uint64_t expected) {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(500);
        while (writer->written_records() < expected && std::chrono::steady_clock::now() < deadline) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    };

    // 3. Resume worker and verify it drains
    writer->resume_worker_for_test();
    wait_for_written(1);
    STUTTO_ASSERT(writer->written_records() == 1);

    // 4. Let worker go idle again (sleep 10ms)
    std::this_thread::sleep_for(std::chrono::milliseconds(10));

    // Push after idle resets idle_spins and writes within 2ms wait_for timeout
    rec.qpc_timestamp = 200;
    STUTTO_ASSERT(writer->push(rec));
    wait_for_written(2);
    STUTTO_ASSERT(writer->written_records() == 2);

    // 5. Verify stop() wakes sleeping worker instantly
    t0 = std::chrono::steady_clock::now();
    writer->stop();
    auto t_stop = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
    STUTTO_ASSERT(t_stop < 100); // Instant shutdown without hang

    std::filesystem::remove_all(test_dir);
    std::cout << "  -> NDJSON idle wakeup, pause/resume, and stop PASSED.\n";
}

static void test_ndjson_max_files_zero_clamping() {
    std::cout << "[TEST] Validating NDJSON max_files == 0 clamps to 1...\n";

    const std::filesystem::path test_dir = std::filesystem::temp_directory_path() / "stutto_test_ndjson_clamp";
    std::filesystem::remove_all(test_dir);
    std::filesystem::create_directories(test_dir);
    const std::filesystem::path file_path = test_dir / "clamp.ndjson";

    // Pass max_files = 0
    auto writer = stuttometer::NdjsonWriter::create_for_file(file_path, 2048, 0);
    STUTTO_ASSERT(writer != nullptr);

    stuttometer::EtwEventRecord rec{};
    rec.category = static_cast<uint16_t>(stuttometer::EventCategory::DISK);
    rec.event_id = 10;
    rec.pid = 1234;

    for (size_t i = 0; i < 100; ++i) {
        rec.qpc_timestamp = i;
        writer->push(rec);
    }

    writer->stop();

    STUTTO_ASSERT(std::filesystem::exists(file_path));
    // No .1 files should exist
    STUTTO_ASSERT(!std::filesystem::exists(file_path.string() + ".1"));
    STUTTO_ASSERT(writer->written_records() == 100);

    std::filesystem::remove_all(test_dir);
    std::cout << "  -> NDJSON max_files == 0 clamped to 1 PASSED.\n";
}

static void test_ndjson_rotation_failure_dropped_records() {
    std::cout << "[TEST] Validating dropped records on rotation file reopen failure...\n";

    const std::filesystem::path test_dir = std::filesystem::temp_directory_path() / "stutto_test_ndjson_rot_fail";
    std::error_code ec;
    std::filesystem::remove_all(test_dir, ec);
    std::filesystem::create_directories(test_dir, ec);
    const std::filesystem::path file_path = test_dir / "rot_fail.ndjson";

    // Small max_bytes = 200 bytes so rotation occurs on second record, max_files = 1
    auto writer = stuttometer::NdjsonWriter::create_for_file(file_path, 200, 1);
    STUTTO_ASSERT(writer != nullptr);

    stuttometer::EtwEventRecord rec{};
    rec.category = static_cast<uint16_t>(stuttometer::EventCategory::DISK);
    rec.event_id = 10;
    rec.pid = 1234;
    rec.qpc_timestamp = 1;
    writer->push(rec);

    // Wait until 1st record is written (bounded deadline to prevent infinite spin)
    const auto first_rec_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (writer->written_records() == 0 && std::chrono::steady_clock::now() < first_rec_deadline) {
        std::this_thread::yield();
    }
    STUTTO_ASSERT(writer->written_records() >= 1);

    // Mark file as read-only so that when rotation closes and reopens with "wb", _wfopen will fail with access denied
#ifdef _WIN32
    SetFileAttributesW(file_path.c_str(), FILE_ATTRIBUTE_READONLY);
#else
    std::filesystem::permissions(file_path, std::filesystem::perms::owner_read | std::filesystem::perms::group_read | std::filesystem::perms::others_read, std::filesystem::perm_options::replace, ec);
#endif

    // Push more records to exceed 200 bytes and force rotation
    for (size_t i = 2; i <= 20; ++i) {
        rec.qpc_timestamp = i;
        writer->push(rec);
    }

    // Give worker time to process and encounter rotation reopen failure
    std::this_thread::sleep_for(std::chrono::milliseconds(50));

    writer->stop();

#ifdef _WIN32
    SetFileAttributesW(file_path.c_str(), FILE_ATTRIBUTE_NORMAL);
#endif

    // Records pushed after rotation failure must be recorded as dropped due to file_ == nullptr
    STUTTO_ASSERT(writer->dropped_records() > 0);

    std::filesystem::remove_all(test_dir, ec);
    std::cout << "  -> Dropped records on rotation reopen failure PASSED (" 
              << writer->dropped_records() << " dropped).\n";
}

static void test_ndjson_trigger_filtered_category() {
    std::cout << "[TEST] Validating NDJSON Line Schema for TRIGGER_FILTERED (Category 20)...\n";

    const std::filesystem::path test_dir = std::filesystem::temp_directory_path() / "stutto_test_ndjson_cat20";
    std::error_code ec;
    std::filesystem::remove_all(test_dir, ec);
    std::filesystem::create_directories(test_dir, ec);
    const std::filesystem::path file_path = test_dir / "cat20_test.ndjson";

    {
        auto writer = stuttometer::NdjsonWriter::create_for_file(file_path, 10 * 1024 * 1024, 3);
        STUTTO_ASSERT(writer != nullptr);

        stuttometer::EtwEventRecord rec{};
        rec.category = static_cast<uint16_t>(stuttometer::EventCategory::TRIGGER_FILTERED);
        rec.event_id = static_cast<uint16_t>(stuttometer::TriggerReason::RELATIVE_SPIKE);
        rec.flags = static_cast<uint16_t>(stuttometer::TriggerSource::DXGI_PRESENT_STUTTER);
        rec.pid = 9999;
        rec.tid = 8888;
        rec.cpu_index = 5;
        rec.duration_us = 25000;
        rec.qpc_timestamp = 123456789ULL;
        // aux = severity | (filter_kind << 4)
        rec.auxiliary_data = 1 | (0 << 4);

        bool pushed = writer->push(rec);
        STUTTO_ASSERT(pushed);
        writer->stop();
    }

    std::ifstream in(file_path);
    STUTTO_ASSERT(in.is_open());
    std::string line;
    STUTTO_ASSERT(std::getline(in, line));
    in.close();

    auto j = nlohmann::json::parse(line);
    STUTTO_ASSERT(j["v"] == 3);
    STUTTO_ASSERT(j["cat"] == "TRIGGER_FILTERED");
    STUTTO_ASSERT(j["id"] == static_cast<int>(stuttometer::TriggerReason::RELATIVE_SPIKE));
    STUTTO_ASSERT(j["flags"] == static_cast<int>(stuttometer::TriggerSource::DXGI_PRESENT_STUTTER));
    STUTTO_ASSERT(j["aux"] == 1);
    STUTTO_ASSERT(j["dur_us"] == 25000);

    std::filesystem::remove_all(test_dir, ec);
    std::cout << "  -> TRIGGER_FILTERED NDJSON schema validation PASSED.\n";
}

static void test_v2_payload_variants_and_meta_rotation() {
    std::cout << "[TEST] Validating v2 payload round-trip and meta line re-emission on rotation...\n";

    const std::filesystem::path test_dir = std::filesystem::temp_directory_path() / "stutto_test_ndjson_v2_meta";
    std::error_code ec;
    std::filesystem::remove_all(test_dir, ec);
    std::filesystem::create_directories(test_dir, ec);
    const std::filesystem::path file_path = test_dir / "v2_meta.ndjson";

    {
        auto writer = stuttometer::NdjsonWriter::create_for_file(file_path, 1500, 2);
        STUTTO_ASSERT(writer != nullptr);
        writer->set_meta_source([]() {
            stuttometer::NdjsonMetaSnapshot snap;
            snap.qpc_freq = 10000000ULL;
            snap.sync_utc = 133000000000000000ULL;
            snap.sync_qpc = 500000000ULL;
            return snap;
        });

        stuttometer::EtwEventRecord cs{};
        cs.category = static_cast<uint16_t>(stuttometer::EventCategory::CSWITCH);
        cs.event_id = 36;
        cs.pid = 111;
        cs.tid = 222;
        cs.payload.cswitch.prev_pid = 333;
        cs.payload.cswitch.prev_tid = 444;
        STUTTO_ASSERT(writer->push(cs));

        // Push enough records to trigger a single rotation (> 1500 bytes)
        stuttometer::EtwEventRecord disk{};
        disk.category = static_cast<uint16_t>(stuttometer::EventCategory::DISK);
        disk.event_id = 10;
        disk.pid = 111;
        for (size_t i = 0; i < 15; ++i) {
            disk.qpc_timestamp = i + 1;
            STUTTO_ASSERT(writer->push(disk));
        }

        writer->stop();
    }

    STUTTO_ASSERT(std::filesystem::exists(file_path));
    STUTTO_ASSERT(std::filesystem::exists(file_path.string() + ".1"));

    // Verify rotated file begins with a meta line
    std::ifstream in(file_path);
    STUTTO_ASSERT(in.is_open());
    std::string first_line;
    STUTTO_ASSERT(std::getline(in, first_line));
    auto meta = nlohmann::json::parse(first_line);
    STUTTO_ASSERT(meta["v"] == 3);
    STUTTO_ASSERT(meta["type"] == "meta");
    STUTTO_ASSERT(meta["time_domain"] == "qpc");
    STUTTO_ASSERT(meta["qpc_freq"] == 10000000ULL);
    STUTTO_ASSERT(meta["sync_utc"] == 133000000000000000ULL);
    STUTTO_ASSERT(meta["sync_qpc"] == 500000000ULL);
    in.close();

    // Verify cswitch payload in .1 (or current)
    std::ifstream in1(file_path.string() + ".1");
    STUTTO_ASSERT(in1.is_open());
    bool found_cswitch = false;
    std::string l;
    while (std::getline(in1, l)) {
        if (l.empty()) continue;
        auto j = nlohmann::json::parse(l);
        if (j.contains("cat") && j["cat"] == "CSWITCH") {
            uint64_t p = j["p"].get<uint64_t>();
            stuttometer::EtwEventRecord dec{};
            std::memcpy(&dec.payload, &p, sizeof(p));
            STUTTO_ASSERT(dec.payload.cswitch.prev_pid == 333);
            STUTTO_ASSERT(dec.payload.cswitch.prev_tid == 444);
            found_cswitch = true;
        }
    }
    in1.close();
    STUTTO_ASSERT(found_cswitch);

    std::filesystem::remove_all(test_dir, ec);
    std::cout << "  -> v2 payload & meta rotation verification PASSED.\n";
}

static void test_ndjson_unicode_path_rotation() {
    std::cout << "[TEST] Verifying NdjsonWriter rotation on non-ASCII Unicode wide paths...\n";
    // Non-ASCII characters (Cyrillic + CJK) that fail narrow ANSI path::string() on Windows
    const std::filesystem::path test_dir =
        std::filesystem::temp_directory_path() / std::filesystem::path(L"stuttometer_ndjson_\u0442\u0435\u0441\u0442_\u65e5\u672c");
    std::error_code ec;
    std::filesystem::remove_all(test_dir, ec);
    std::filesystem::create_directories(test_dir, ec);

    const std::filesystem::path file_path = test_dir / std::filesystem::path(L"events_\u0444\u0430\u0439\u043b.ndjson");
    {
        auto writer = stuttometer::NdjsonWriter::create_for_file(file_path, /*max_bytes=*/512, /*max_files=*/2);
        STUTTO_ASSERT(writer != nullptr);
        stuttometer::EtwEventRecord rec{};
        rec.category = static_cast<uint16_t>(stuttometer::EventCategory::DISK);
        rec.event_id = 10;
        rec.pid = 42;
        for (size_t i = 0; i < 20; ++i) {
            rec.qpc_timestamp = i + 1;
            STUTTO_ASSERT(writer->push(rec));
        }
        writer->stop();
        STUTTO_ASSERT(writer->io_errors() == 0);
    }

    std::filesystem::path rotated1(file_path);
    rotated1.concat(L".1");
    STUTTO_ASSERT(std::filesystem::exists(file_path));
    STUTTO_ASSERT(std::filesystem::exists(rotated1));

    std::filesystem::remove_all(test_dir, ec);
    std::cout << "  -> Unicode wide-path rotation verification PASSED.\n";
}

static void test_ndjson_pause_resume_stop_no_deadlock() {
    std::cout << "[TEST] Verifying NdjsonWriter pause/resume/stop has no lost-wakeup deadlock (C3-5)...\n";
    const std::filesystem::path test_dir = std::filesystem::temp_directory_path() / "stuttometer_test_c3_5_pause";
    std::error_code ec;
    std::filesystem::remove_all(test_dir, ec);
    std::filesystem::create_directories(test_dir, ec);
    const auto file_path = test_dir / "pause.ndjson";

    auto writer = stuttometer::NdjsonWriter::create_for_file(file_path, 1024 * 1024, 2);
    STUTTO_ASSERT(writer != nullptr);

    // 1. 50 tight pause/resume cycles without sleeps
    for (int i = 0; i < 50; ++i) {
        writer->pause_worker_for_test();
        writer->resume_worker_for_test();
    }

    // 2. Pause worker, enqueue 1 record, call stop() while paused -> drains cleanly
    writer->pause_worker_for_test();
    stuttometer::EtwEventRecord rec{};
    rec.category = static_cast<uint16_t>(stuttometer::EventCategory::DXGI);
    rec.qpc_timestamp = 12345ULL;
    STUTTO_ASSERT(writer->push(rec));
    writer->stop();
    STUTTO_ASSERT(writer->written_records() == 1);

    // 3. Calling pause_worker_for_test() after stop() returns immediately (no hang on pause_cv_)
    writer->pause_worker_for_test();

    std::filesystem::remove_all(test_dir, ec);
    std::cout << "  -> NdjsonWriter pause/resume/stop no deadlock (C3-5) PASSED.\n";
}

static void test_meta_resync_emitted_before_stop() {
    std::cout << "[TEST] Verifying pending meta & notify_resync emitted before worker exits on stop() (C3-8)...\n";
    const std::filesystem::path test_dir = std::filesystem::temp_directory_path() / "stuttometer_test_c3_8_meta";
    std::error_code ec;
    std::filesystem::remove_all(test_dir, ec);
    std::filesystem::create_directories(test_dir, ec);

    for (int iter = 0; iter < 20; ++iter) {
        // 1. set_meta_source + 0 events + immediate stop() -> meta line emitted
        {
            const auto p = test_dir / ("meta_init_" + std::to_string(iter) + ".ndjson");
            auto writer = stuttometer::NdjsonWriter::create_for_file(p, 1024 * 1024, 2);
            STUTTO_ASSERT(writer != nullptr);
            writer->set_meta_source([]() {
                return stuttometer::NdjsonMetaSnapshot{10000000ULL, 133000000000000000ULL, 777000ULL};
            });
            writer->stop();

            std::ifstream ifs(p);
            std::string line;
            STUTTO_ASSERT(static_cast<bool>(std::getline(ifs, line)));
            const auto j = nlohmann::json::parse(line);
            STUTTO_ASSERT(j["type"] == "meta");
            STUTTO_ASSERT(j["sync_qpc"] == 777000ULL);
        }

        // 2. Drain initial meta (via 1 event), update sync_qpc, call notify_resync() + immediate stop()
        {
            const auto p = test_dir / ("meta_resync_" + std::to_string(iter) + ".ndjson");
            auto writer = stuttometer::NdjsonWriter::create_for_file(p, 1024 * 1024, 2);
            STUTTO_ASSERT(writer != nullptr);

            std::atomic<uint64_t> cur_qpc{1000ULL};
            writer->set_meta_source([&cur_qpc]() {
                return stuttometer::NdjsonMetaSnapshot{10000000ULL, 133000000000000000ULL, cur_qpc.load(std::memory_order_acquire)};
            });

            stuttometer::EtwEventRecord rec{};
            rec.category = static_cast<uint16_t>(stuttometer::EventCategory::DXGI);
            rec.qpc_timestamp = 1000ULL;
            STUTTO_ASSERT(writer->push(rec));

            const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
            while (writer->written_records() < 1 && std::chrono::steady_clock::now() < deadline) {
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
            STUTTO_ASSERT(writer->written_records() >= 1);

            cur_qpc.store(2000ULL + static_cast<uint64_t>(iter), std::memory_order_release);
            writer->notify_resync();
            writer->stop();

            std::ifstream ifs(p);
            std::string line;
            int meta_lines = 0;
            uint64_t last_sync_qpc = 0;
            while (std::getline(ifs, line)) {
                if (line.empty()) continue;
                const auto j = nlohmann::json::parse(line);
                if (j.value("type", "") == "meta") {
                    ++meta_lines;
                    last_sync_qpc = j["sync_qpc"].get<uint64_t>();
                }
            }
            STUTTO_ASSERT(meta_lines >= 2);
            STUTTO_ASSERT(last_sync_qpc == 2000ULL + static_cast<uint64_t>(iter));
        }
    }

    std::filesystem::remove_all(test_dir, ec);
    std::cout << "  -> Pending meta & notify_resync before stop (C3-8) PASSED.\n";
}

static void test_ndjson_rotation_rename_failure_and_io_errors() {
    std::cout << "[TEST] Verifying NdjsonWriter rotation rename failure append preservation, 2x cap & io_errors (C3-9)...\n";
    const std::filesystem::path test_dir = std::filesystem::temp_directory_path() / "stuttometer_test_c3_9_rot";
    std::error_code ec;
    std::filesystem::remove_all(test_dir, ec);
    std::filesystem::create_directories(test_dir, ec);

    // 1. Reopen failure (read-only file with max_files = 1) must increment io_errors() > 0
    {
        const auto ro_path = test_dir / "ro.ndjson";
        auto writer = stuttometer::NdjsonWriter::create_for_file(ro_path, /*max_bytes=*/128, /*max_files=*/1);
        STUTTO_ASSERT(writer != nullptr);

        stuttometer::EtwEventRecord rec{};
        rec.category = static_cast<uint16_t>(stuttometer::EventCategory::DXGI);
        rec.qpc_timestamp = 1;
        STUTTO_ASSERT(writer->push(rec));
        const auto d1 = std::chrono::steady_clock::now() + std::chrono::seconds(2);
        while (writer->written_records() < 1 && std::chrono::steady_clock::now() < d1) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }

        SetFileAttributesW(ro_path.c_str(), FILE_ATTRIBUTE_READONLY);
        for (int i = 0; i < 15; ++i) {
            rec.qpc_timestamp = static_cast<uint64_t>(i + 2);
            writer->push(rec);
        }
        writer->stop();
        SetFileAttributesW(ro_path.c_str(), FILE_ATTRIBUTE_NORMAL);

        STUTTO_ASSERT(writer->io_errors() > 0);
        STUTTO_ASSERT(writer->dropped_records() > 0);
    }

    // 2. Rename failure (Windows sharing lock omitting FILE_SHARE_DELETE):
    //    reopens "ab" preserving line 1 while < 2 * max_bytes, then caps & drops when >= 2 * max_bytes
    {
        const auto base_path = test_dir / "locked.ndjson";
        constexpr uint64_t MAX_BYTES = 512;
        auto writer = stuttometer::NdjsonWriter::create_for_file(base_path, MAX_BYTES, /*max_files=*/2);
        STUTTO_ASSERT(writer != nullptr);

        stuttometer::EtwEventRecord rec{};
        rec.category = static_cast<uint16_t>(stuttometer::EventCategory::DISK);
        rec.pid = 42;
        rec.qpc_timestamp = 11111ULL;
        STUTTO_ASSERT(writer->push(rec));
        {
            const auto d = std::chrono::steady_clock::now() + std::chrono::seconds(2);
            while (writer->written_records() < 1 && std::chrono::steady_clock::now() < d) {
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
            STUTTO_ASSERT(writer->written_records() >= 1);
        }

        struct HandleGuard {
            HANDLE h{INVALID_HANDLE_VALUE};
            ~HandleGuard() {
                if (h != INVALID_HANDLE_VALUE) CloseHandle(h);
            }
        } lock_guard;

        // Omit FILE_SHARE_DELETE so rename(base, base.1) fails while "ab" reopen succeeds
        lock_guard.h = CreateFileW(
            base_path.c_str(),
            GENERIC_READ,
            FILE_SHARE_READ | FILE_SHARE_WRITE,
            nullptr,
            OPEN_EXISTING,
            FILE_ATTRIBUTE_NORMAL,
            nullptr
        );
        STUTTO_ASSERT(lock_guard.h != INVALID_HANDLE_VALUE);

        // Push enough records (~650 bytes) to trigger first failed rotation while staying < 2 * 512
        for (int i = 0; i < 6; ++i) {
            rec.qpc_timestamp = 20000ULL + static_cast<uint64_t>(i);
            STUTTO_ASSERT(writer->push(rec));
        }
        {
            const auto d = std::chrono::steady_clock::now() + std::chrono::seconds(2);
            while (writer->io_errors() < 1 && std::chrono::steady_clock::now() < d) {
                std::this_thread::sleep_for(std::chrono::milliseconds(2));
            }
            STUTTO_ASSERT(writer->io_errors() >= 1);
        }

        // Push ~35 more records (~4 KB >> 2 * 512) -> must hit 2x cap and drop rather than grow unbounded
        for (int i = 0; i < 35; ++i) {
            rec.qpc_timestamp = 30000ULL + static_cast<uint64_t>(i);
            writer->push(rec);
        }
        writer->stop();
        STUTTO_ASSERT(writer->dropped_records() > 0);

        // Release lock before inspecting & cleaning up
        CloseHandle(lock_guard.h);
        lock_guard.h = INVALID_HANDLE_VALUE;

        const auto rot1 = std::filesystem::path(base_path.wstring() + L".1");
        STUTTO_ASSERT(!std::filesystem::exists(rot1));
        STUTTO_ASSERT(std::filesystem::file_size(base_path) < 2500ULL);

        // Line 1 must still have ts_qpc == 11111 (proves "ab" preserved data, never truncated with "wb")
        std::ifstream ifs(base_path);
        std::string first_line;
        STUTTO_ASSERT(static_cast<bool>(std::getline(ifs, first_line)));
        const auto j1 = nlohmann::json::parse(first_line);
        STUTTO_ASSERT(j1["ts_qpc"].get<uint64_t>() == 11111ULL);
    }

    std::filesystem::remove_all(test_dir, ec);
    std::cout << "  -> NdjsonWriter rotation rename failure, 2x cap & io_errors (C3-9) PASSED.\n";
}

static void test_phase6_meta_exception_and_concurrent_stop() {
    std::cout << "[TEST] Verifying Phase 6 NdjsonWriter meta exception safety (M-13) & concurrent stop join (L-11)...\n";
    const std::filesystem::path test_dir = std::filesystem::temp_directory_path() / "stuttometer_test_phase6_ndjson";
    std::error_code ec;
    std::filesystem::remove_all(test_dir, ec);
    std::filesystem::create_directories(test_dir, ec);

    // 1. Throwing meta_source_ must not terminate the process; io_errors() increments cleanly
    {
        const auto p = test_dir / "throw_meta.ndjson";
        auto writer = stuttometer::NdjsonWriter::create_for_file(p, 1024 * 1024, 2);
        STUTTO_ASSERT(writer != nullptr);
        writer->set_meta_source([]() -> stuttometer::NdjsonMetaSnapshot {
            throw std::runtime_error("intentional meta_source failure");
        });
        writer->stop();
        STUTTO_ASSERT(writer->io_errors() >= 1);
    }

    // 2. Concurrent stop() callers must all wait until worker join & flush complete
    {
        const auto p = test_dir / "concurrent_stop.ndjson";
        auto writer = stuttometer::NdjsonWriter::create_for_file(p, 1024 * 1024, 2);
        STUTTO_ASSERT(writer != nullptr);
        std::atomic<bool> meta_finished{false};
        writer->set_meta_source([&meta_finished]() {
            std::this_thread::sleep_for(std::chrono::milliseconds(25));
            meta_finished.store(true, std::memory_order_release);
            return stuttometer::NdjsonMetaSnapshot{10000000ULL, 133000000000000000ULL, 12345ULL};
        });

        std::atomic<bool> go{false};
        std::atomic<bool> all_saw_finished{true};
        std::vector<std::thread> stoppers;
        for (int i = 0; i < 4; ++i) {
            stoppers.emplace_back([&]() {
                while (!go.load(std::memory_order_acquire)) std::this_thread::yield();
                writer->stop();
                if (!meta_finished.load(std::memory_order_acquire)) {
                    all_saw_finished.store(false, std::memory_order_release);
                }
            });
        }
        go.store(true, std::memory_order_release);
        for (auto& t : stoppers) t.join();
        STUTTO_ASSERT(all_saw_finished.load(std::memory_order_acquire));
    }

    std::filesystem::remove_all(test_dir, ec);
    std::cout << "  -> Phase 6 NdjsonWriter meta exception safety & concurrent stop PASSED.\n";
}

static void test_phase7_initial_meta_line_order() {
    std::cout << "[TEST] Phase 7 NdjsonWriter: synchronous line-1 meta ordering (A-20)...\n";
    const auto test_dir = std::filesystem::temp_directory_path() / "stutto_phase7_ndjson_meta";
    std::error_code ec;
    std::filesystem::remove_all(test_dir, ec);
    std::filesystem::create_directories(test_dir, ec);

    const auto p = test_dir / "meta_first.ndjson";
    auto writer = stuttometer::NdjsonWriter::create_for_file(
        p, 1024 * 1024, 2, 1024,
        []() { return stuttometer::NdjsonMetaSnapshot{10000000ULL, 133000000000000000ULL, 55555ULL}; });
    STUTTO_ASSERT(writer != nullptr);

    stuttometer::EtwEventRecord rec{};
    rec.category = static_cast<uint16_t>(stuttometer::EventCategory::DXGI);
    rec.qpc_timestamp = 60000ULL;
    rec.pid = 1234;
    STUTTO_ASSERT(writer->push(rec));
    writer->stop();

    std::ifstream ifs(p);
    std::string line1, line2;
    STUTTO_ASSERT(static_cast<bool>(std::getline(ifs, line1)));
    STUTTO_ASSERT(static_cast<bool>(std::getline(ifs, line2)));
    STUTTO_ASSERT(line1.find("\"type\":\"meta\"") != std::string::npos);
    STUTTO_ASSERT(line2.find("\"cat\":\"DXGI\"") != std::string::npos);

    std::filesystem::remove_all(test_dir, ec);
    std::cout << "  -> Synchronous line-1 meta ordering PASSED.\n";
}

int main() {
    std::cout << "=== Stuttometer NDJSON Writer Unit Tests ===\n";
    try {
        test_ndjson_line_schema();
        test_ndjson_trigger_filtered_category();
        test_v2_payload_variants_and_meta_rotation();
        test_deterministic_saturation();
        test_mpsc_concurrency_stress();
        test_file_rotation();
        test_ndjson_idle_wakeup_and_stop();
        test_ndjson_max_files_zero_clamping();
        test_ndjson_rotation_failure_dropped_records();
        test_ndjson_unicode_path_rotation();
        test_ndjson_pause_resume_stop_no_deadlock();
        test_meta_resync_emitted_before_stop();
        test_ndjson_rotation_rename_failure_and_io_errors();
        test_phase6_meta_exception_and_concurrent_stop();
        test_phase7_initial_meta_line_order();
        std::cout << ">>> All NDJSON Writer tests PASSED! <<<\n\n";
        return 0;
    } catch (const std::exception& e) {
        std::cerr << "\n[TEST FAILED] Exception: " << e.what() << "\n";
        return 1;
    }
}
