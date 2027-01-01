#include "stuttometer/session_bundle.hpp"
#include "stuttometer/json_reporter.hpp"
#include "stuttometer/ndjson_writer.hpp"
#include "stuttometer/privilege_utils.hpp"
#include "stuttometer/internal/redaction_utils.hpp"
#include "stuttometer/version.hpp"

#include <atomic>
#include <chrono>
#include <cstring>
#include <ctime>
#include <iomanip>
#include <sstream>
#include <system_error>
#ifdef _WIN32
#include <process.h>
#else
#include <unistd.h>
#endif

namespace stuttometer {

namespace {

std::tm current_utc_tm() noexcept {
    const auto now = std::chrono::system_clock::now();
    const std::time_t t = std::chrono::system_clock::to_time_t(now);
    std::tm utc_tm{};
    gmtime_s(&utc_tm, &t);
    return utc_tm;
}

std::string format_utc_iso8601() {
    const std::tm utc_tm = current_utc_tm();
    std::ostringstream oss;
    oss << std::put_time(&utc_tm, "%Y-%m-%dT%H:%M:%SZ");
    return oss.str();
}

std::string format_utc_filename_stamp() {
    const std::tm utc_tm = current_utc_tm();
    std::ostringstream oss;
    oss << std::put_time(&utc_tm, "%Y%m%d_%H%M%S");
    return oss.str();
}

bool is_path_key(const std::string& key) {
    std::string lower;
    lower.reserve(key.size());
    for (unsigned char ch : key) {
        lower.push_back(static_cast<char>(std::tolower(ch)));
    }
    auto ends_with = [](const std::string& s, const std::string& suffix) {
        return s.size() >= suffix.size() &&
               s.compare(s.size() - suffix.size(), suffix.size(), suffix) == 0;
    };
    return ends_with(lower, "_dir") ||
           ends_with(lower, "_path") ||
           ends_with(lower, "_file") ||
           lower == "output_dir" ||
           lower == "session_file";
}

bool is_id_key(const std::string& key) {
    std::string lower;
    lower.reserve(key.size());
    for (unsigned char ch : key) {
        lower.push_back(static_cast<char>(std::tolower(ch)));
    }
    auto ends_with = [](const std::string& s, const std::string& suffix) {
        return s.size() >= suffix.size() &&
               s.compare(s.size() - suffix.size(), suffix.size(), suffix) == 0;
    };
    return lower == "pid" || lower == "tid" ||
           ends_with(lower, "_pid") || ends_with(lower, "_tid");
}

bool is_enum_config_key(const std::string& key) {
    static constexpr const char* kEnumKeys[] = {
        "capture_mode",
        "provider_tier",
        "auto_save_mode",
        "detection_preset",
        "frame_trigger_mode",
        "pacing_profile",
        "min_report_severity",
        "min_osd_severity",
        "list_severity_filter",
        "osd_position",
        "ui_language"
    };
    for (const char* k : kEnumKeys) {
        if (key == k) return true;
    }
    return false;
}

nlohmann::json sanitize_config_value(const nlohmann::json& val, IdRemapper* remapper) {
    if (val.is_object()) {
        nlohmann::json cleaned = nlohmann::json::object();
        for (auto it = val.begin(); it != val.end(); ++it) {
            if (is_path_key(it.key())) {
                continue;
            }
            if (is_enum_config_key(it.key()) && it.value().is_string()) {
                cleaned[it.key()] = it.value();
                continue;
            }
            if (remapper && is_id_key(it.key()) &&
                (it.value().is_number_unsigned() || it.value().is_number_integer())) {
                const uint64_t raw = it.value().is_number_unsigned()
                    ? it.value().get<uint64_t>()
                    : static_cast<uint64_t>(std::max<int64_t>(0, it.value().get<int64_t>()));
                if (raw > 0 && raw <= UINT32_MAX) {
                    cleaned[it.key()] = remapper->map_id(static_cast<uint32_t>(raw));
                } else {
                    cleaned[it.key()] = it.value();
                }
                continue;
            }
            cleaned[it.key()] = sanitize_config_value(it.value(), remapper);
        }
        return cleaned;
    }
    if (val.is_array()) {
        nlohmann::json cleaned = nlohmann::json::array();
        for (const auto& elem : val) {
            cleaned.push_back(sanitize_config_value(elem, remapper));
        }
        return cleaned;
    }
    if (val.is_string()) {
        std::string scrubbed = redact_paths_and_usernames_in_text(val.get<std::string>());
        return remapper ? remapper->remap_text(scrubbed) : scrubbed;
    }
    return val;
}

nlohmann::json sanitize_config_snapshot(
    const nlohmann::json& snapshot,
    bool redact,
    IdRemapper* remapper = nullptr
) {
    if (!snapshot.is_object()) {
        return nlohmann::json::object();
    }
    if (!redact) {
        return snapshot;
    }
    return sanitize_config_value(snapshot, remapper);
}

nlohmann::json serialize_summary_json(const BenchmarkSummary& summary, bool redact, IdRemapper* remapper) {
    if (!redact) {
        return nlohmann::json::parse(summary.to_json(), nullptr, false);
    }

    BenchmarkSummary sanitized = summary;
    sanitized.redacted = true;
    auto scrub_text = [remapper](std::string_view text) -> std::string {
        std::string scrubbed = redact_paths_and_usernames_in_text(text);
        return remapper ? remapper->remap_text(scrubbed) : scrubbed;
    };

    if (remapper) {
        sanitized.target_pid = remapper->map_id(sanitized.target_pid);
    }
    sanitized.target_process = scrub_text(sanitized.target_process);
    for (auto& culprit : sanitized.culprits) {
        culprit.top_driver_module = scrub_text(culprit.top_driver_module);
        culprit.top_driver = culprit.top_driver_module;
    }

    return nlohmann::json::parse(sanitized.to_json(), nullptr, false);
}

} // namespace

SessionBundleWriter::~SessionBundleWriter() {
    close();
    remapper_ = IdRemapper{};
}

std::filesystem::path SessionBundleWriter::make_session_filename(const std::filesystem::path& dir) {
    static std::atomic<uint64_t> filename_seq{0};
#ifdef _WIN32
    const int pid = _getpid();
#else
    const int pid = static_cast<int>(getpid());
#endif
    const uint64_t seq = filename_seq.fetch_add(1, std::memory_order_relaxed);
    char seq_buf[32]{};
    std::snprintf(seq_buf, sizeof(seq_buf), "%06llu", static_cast<unsigned long long>(seq));
    const std::string name = "stutto_session_" + format_utc_filename_stamp() + "_" +
                             std::to_string(pid) + "_" + seq_buf + ".jsonl";
    return dir / name;
}

bool SessionBundleWriter::open(
    const std::filesystem::path& file_path,
    const nlohmann::json& config_snapshot,
    bool redact,
    size_t max_retained_files,
    bool rotate_dir,
    bool redact_addresses
) {
    close();
    remapper_ = IdRemapper{};

    std::error_code ec;
    const std::filesystem::path parent = file_path.parent_path();
    if (!parent.empty()) {
        std::filesystem::create_directories(parent, ec);
        if (ec) {
            redact_ = false;
            redact_addresses_ = false;
            return false;
        }
    }

    bool needs_header = true;
    bool needs_leading_newline = false;
    if (std::filesystem::exists(file_path, ec) && !ec) {
        const auto sz = std::filesystem::file_size(file_path, ec);
        if (!ec && sz > 0) {
            needs_header = false;
            std::ifstream check(file_path, std::ios::in | std::ios::binary);
            if (check.is_open()) {
                check.seekg(-1, std::ios::end);
                char last_byte = 0;
                if (check.get(last_byte) && last_byte != '\n') {
                    needs_leading_newline = true;
                }
            }
        }
    }

    file_.open(file_path, std::ios::out | std::ios::app);
    if (!file_.is_open()) {
        redact_ = false;
        redact_addresses_ = false;
        return false;
    }

    if (needs_leading_newline) {
        file_ << '\n';
        file_.flush();
        if (!file_.good()) {
            close();
            remapper_ = IdRemapper{};
            redact_ = false;
            redact_addresses_ = false;
            return false;
        }
    }

    path_ = file_path;
    redact_ = redact;
    redact_addresses_ = redact_addresses;
    any_report_redacted_ = false;

    if (needs_header) {
        nlohmann::json header = {
            {"type", "header"},
            {"bundle_schema", "1.0"},
            {"tool_version", std::string(TOOL_VERSION)},
            {"started_utc", format_utc_iso8601()},
            {"redacted", redact},
            {"config_snapshot", sanitize_config_snapshot(config_snapshot, redact, redact ? &remapper_ : nullptr)}
        };
        file_ << header.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace) << '\n';
        file_.flush();
        if (!file_.good()) {
            close();
            remapper_ = IdRemapper{};
            redact_ = false;
            redact_addresses_ = false;
            return false;
        }
    }

    if (rotate_dir && max_retained_files > 0) {
        const std::filesystem::path rot_dir = parent.empty() ? std::filesystem::path(".") : parent;
        rotate_directory_by_prefix(rot_dir, "stutto_session_", ".jsonl", max_retained_files, path_);
    }

    return true;
}

bool SessionBundleWriter::open_in_dir(
    const std::filesystem::path& dir,
    const nlohmann::json& config_snapshot,
    bool redact,
    size_t max_retained_files,
    bool redact_addresses
) {
    return open(make_session_filename(dir), config_snapshot, redact, max_retained_files, true, redact_addresses);
}

bool SessionBundleWriter::write_report(const DiagnosticReport& report, bool redact) {
    if (!file_.is_open()) {
        return false;
    }

    const bool effective_redact = redact_ || redact;
    if (effective_redact) {
        any_report_redacted_ = true;
    }
    JsonReporter reporter(redact_addresses_);
    nlohmann::json line = {
        {"type", "report"},
        {"report", reporter.to_json(report, effective_redact, effective_redact ? &remapper_ : nullptr)}
    };
    file_ << line.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace) << '\n';
    file_.flush();
    return file_.good();
}

bool SessionBundleWriter::write_summary(const BenchmarkSummary& summary, bool redact) {
    if (!file_.is_open()) {
        return false;
    }

    const bool effective_redact = redact_ || redact || any_report_redacted_;
    nlohmann::json summary_json = serialize_summary_json(summary, effective_redact, effective_redact ? &remapper_ : nullptr);
    if (summary_json.is_discarded()) {
        return false;
    }

    nlohmann::json line = {
        {"type", "summary"},
        {"summary", std::move(summary_json)}
    };
    file_ << line.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace) << '\n';
    file_.flush();
    return file_.good();
}

bool SessionBundleWriter::write_cli_summary(
    uint64_t reports_total,
    double duration_ms,
    CaptureMode capture_mode
) {
    if (!file_.is_open()) {
        return false;
    }

    nlohmann::json line = {
        {"type", "summary"},
        {"reports_total", reports_total},
        {"duration_ms", duration_ms}
    };
    if (capture_mode != CaptureMode::UNSPECIFIED) {
        line["capture_mode"] = capture_mode_to_string(capture_mode);
    }
    file_ << line.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace) << '\n';
    file_.flush();
    return file_.good();
}

void SessionBundleWriter::close() {
    if (file_.is_open()) {
        file_.flush();
        file_.close();
    }
    path_.clear();
    redact_ = false;
    redact_addresses_ = false;
    any_report_redacted_ = false;
}

namespace {

std::string sanitize_vocab(std::string_view val, const char* const* allowed, size_t count) {
    for (size_t i = 0; i < count; ++i) {
        if (val == allowed[i]) return std::string(val);
    }
    return "unsure";
}

nlohmann::json sanitize_annotation_json(const BundleAnnotation& ann, bool redact, IdRemapper* remapper) {
    static constexpr const char* CONTEXT_VOCAB[] = {
        "gameplay", "loading", "menu", "alt_tab", "transition_other", "unsure"
    };
    static constexpr const char* VERDICT_VOCAB[] = {
        "correct", "false_positive", "missed_event", "wrong_cause", "unsure"
    };

    std::string clean_note;
    clean_note.reserve(ann.note.size());
    for (unsigned char c : ann.note) {
        if (c == '\r' || c == '\n' || c == '\t') {
            clean_note.push_back(' ');
        } else if (c >= 0x20 && c != 0x7F) {
            clean_note.push_back(static_cast<char>(c));
        }
    }
    clean_note = redact_paths_and_usernames_in_text(clean_note);
    if (redact && remapper) {
        clean_note = remapper->remap_text(clean_note);
    }
    if (clean_note.size() > 200) {
        clean_note.resize(200);
        // Trim any incomplete trailing UTF-8 sequence caused by the 200-byte cap
        size_t len = clean_note.size();
        size_t cont = 0;
        while (len > 0 && (static_cast<unsigned char>(clean_note[len - 1]) & 0xC0u) == 0x80u) {
            --len;
            ++cont;
        }
        if (len > 0) {
            const unsigned char lead = static_cast<unsigned char>(clean_note[len - 1]);
            size_t expected_len = 1;
            if ((lead & 0x80u) == 0x00u) expected_len = 1;
            else if ((lead & 0xE0u) == 0xC0u) expected_len = 2;
            else if ((lead & 0xF0u) == 0xE0u) expected_len = 3;
            else if ((lead & 0xF8u) == 0xF0u) expected_len = 4;
            if (cont + 1 < expected_len) {
                clean_note.resize(len - 1);
            }
        } else {
            clean_note.clear();
        }
    }

    return {
        {"context", sanitize_vocab(ann.context, CONTEXT_VOCAB, sizeof(CONTEXT_VOCAB) / sizeof(CONTEXT_VOCAB[0]))},
        {"verdict", sanitize_vocab(ann.verdict, VERDICT_VOCAB, sizeof(VERDICT_VOCAB) / sizeof(VERDICT_VOCAB[0]))},
        {"note", clean_note}
    };
}

nlohmann::json serialize_raw_record_v2(const EtwEventRecord& rec, bool redact, IdRemapper* remapper, bool redact_addresses) {
    uint32_t pid = rec.pid;
    uint32_t tid = rec.tid;
    uint64_t aux = rec.auxiliary_data;
    uint64_t payload_u64 = 0;
    std::memcpy(&payload_u64, &rec.payload, sizeof(payload_u64));

    if (redact && remapper) {
        pid = remapper->map_id(pid);
        tid = remapper->map_id(tid);
        if (rec.category == static_cast<uint16_t>(EventCategory::CSWITCH)) {
            EtwEventRecord tmp = rec;
            tmp.payload.cswitch.prev_pid = remapper->map_id(rec.payload.cswitch.prev_pid);
            tmp.payload.cswitch.prev_tid = remapper->map_id(rec.payload.cswitch.prev_tid);
            std::memcpy(&payload_u64, &tmp.payload, sizeof(payload_u64));
        }
    }

    if (redact_addresses) {
        const auto cat = static_cast<EventCategory>(rec.category);
        if (cat == EventCategory::DPC ||
            cat == EventCategory::ISR ||
            cat == EventCategory::PROFILE) {
            payload_u64 = 0;
            aux = 0;
        } else if (cat == EventCategory::MEM_VIRTUAL_ALLOC ||
                   cat == EventCategory::DISK ||
                   cat == EventCategory::PAGE_FAULT) {
            payload_u64 = 0;
        } else if (cat == EventCategory::DXGKRNL_MMIOFLIP ||
                   cat == EventCategory::D3D12_PSO_CREATE ||
                   cat == EventCategory::DXGI) {
            aux = 0;
        }
    }

    const std::string_view cat_sv = category_to_string(static_cast<EventCategory>(rec.category));
    return {
        {"v", NDJSON_LINE_SCHEMA_VERSION},
        {"ts_qpc", rec.qpc_timestamp},
        {"cat", cat_sv},
        {"id", rec.event_id},
        {"op", rec.opcode},
        {"pid", pid},
        {"tid", tid},
        {"cpu", rec.cpu_index},
        {"dur_us", rec.duration_us},
        {"aux", aux},
        {"flags", rec.flags},
        {"p", payload_u64}
    };
}

} // namespace

bool SessionBundleExporter::export_session_to_stream(
    std::ostream& out,
    const std::vector<DiagnosticReport>& reports,
    const BenchmarkSummary& summary,
    bool redact,
    const BundleAnnotation* annotation,
    const nlohmann::json* config_snapshot,
    const std::vector<std::vector<EtwEventRecord>>* raw_windows,
    bool redact_addresses
) {
    IdRemapper remapper;
    nlohmann::json summary_json = serialize_summary_json(summary, redact, redact ? &remapper : nullptr);
    if (summary_json.is_discarded()) {
        return false;
    }

    const bool is_v1_1 = (annotation != nullptr || config_snapshot != nullptr || raw_windows != nullptr);

    out << "{\n"
        << "  \"session_schema\": \"" << (is_v1_1 ? "1.1" : "1.0") << "\",\n"
        << "  \"tool_version\": " << nlohmann::json(std::string(TOOL_VERSION)).dump(-1, ' ', false, nlohmann::json::error_handler_t::replace) << ",\n"
        << "  \"exported_utc\": " << nlohmann::json(format_utc_iso8601()).dump(-1, ' ', false, nlohmann::json::error_handler_t::replace) << ",\n";
    if (is_v1_1) {
        out << "  \"os_build\": " << nlohmann::json(get_os_build_string()).dump(-1, ' ', false, nlohmann::json::error_handler_t::replace) << ",\n";
    }
    out << "  \"redacted\": " << (redact ? "true" : "false") << ",\n";
    if (annotation != nullptr) {
        out << "  \"annotation\": "
            << sanitize_annotation_json(*annotation, redact, redact ? &remapper : nullptr).dump(-1, ' ', false, nlohmann::json::error_handler_t::replace)
            << ",\n";
    }
    if (config_snapshot != nullptr) {
        out << "  \"config_snapshot\": " << sanitize_config_snapshot(*config_snapshot, redact, redact ? &remapper : nullptr).dump(-1, ' ', false, nlohmann::json::error_handler_t::replace) << ",\n";
    }
    out << "  \"benchmark_summary\": " << summary_json.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace) << ",\n"
        << "  \"reports\": [";

    JsonReporter reporter(redact_addresses);
    for (size_t i = 0; i < reports.size(); ++i) {
        if (i > 0) {
            out << ',';
        }
        nlohmann::json rep_json = reporter.to_json(reports[i], redact, redact ? &remapper : nullptr);
        if (raw_windows != nullptr) {
            if (i < raw_windows->size() && !(*raw_windows)[i].empty()) {
                rep_json["raw_coverage"] = "full";
                nlohmann::json raw_arr = nlohmann::json::array();
                for (const auto& rec : (*raw_windows)[i]) {
                    raw_arr.push_back(serialize_raw_record_v2(rec, redact, redact ? &remapper : nullptr, redact_addresses));
                }
                rep_json["raw_window"] = std::move(raw_arr);
            } else {
                rep_json["raw_coverage"] = "none";
            }
        }
        out << "\n    " << rep_json.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
    }

    if (!reports.empty()) {
        out << '\n' << "  ";
    }
    out << "]\n}\n";
    out.flush();
    return out.good();
}

bool SessionBundleExporter::export_session_string(
    std::string& out_json,
    const std::vector<DiagnosticReport>& reports,
    const BenchmarkSummary& summary,
    bool redact
) {
    return export_session_string(out_json, reports, summary, redact, nullptr, nullptr, nullptr, false);
}

bool SessionBundleExporter::export_session_string(
    std::string& out_json,
    const std::vector<DiagnosticReport>& reports,
    const BenchmarkSummary& summary,
    bool redact,
    const BundleAnnotation* annotation,
    const nlohmann::json* config_snapshot,
    const std::vector<std::vector<EtwEventRecord>>* raw_windows,
    bool redact_addresses
) {
    std::ostringstream oss;
    if (!export_session_to_stream(oss, reports, summary, redact, annotation, config_snapshot, raw_windows, redact_addresses)) {
        return false;
    }
    out_json = oss.str();
    return true;
}

bool SessionBundleExporter::export_session(
    const std::filesystem::path& file_path,
    const std::vector<DiagnosticReport>& reports,
    const BenchmarkSummary& summary,
    bool redact
) {
    return export_session(file_path, reports, summary, redact, nullptr, nullptr, nullptr, false);
}

bool SessionBundleExporter::export_session(
    const std::filesystem::path& file_path,
    const std::vector<DiagnosticReport>& reports,
    const BenchmarkSummary& summary,
    bool redact,
    const BundleAnnotation* annotation,
    const nlohmann::json* config_snapshot,
    const std::vector<std::vector<EtwEventRecord>>* raw_windows,
    bool redact_addresses
) {
    std::error_code ec;
    const std::filesystem::path parent = file_path.parent_path();
    if (!parent.empty()) {
        std::filesystem::create_directories(parent, ec);
        if (ec) {
            return false;
        }
    }

    static std::atomic<uint64_t> tmp_seq{0};
#ifdef _WIN32
    const int pid = _getpid();
#else
    const int pid = static_cast<int>(getpid());
#endif
    const uint64_t seq = tmp_seq.fetch_add(1, std::memory_order_relaxed);
    std::filesystem::path tmp_path = file_path;
#ifdef _WIN32
    tmp_path.concat(L".tmp." + std::to_wstring(pid) + L"." + std::to_wstring(seq));
#else
    tmp_path.concat(".tmp." + std::to_string(pid) + "." + std::to_string(seq));
#endif

    {
        std::ofstream out(tmp_path, std::ios::out | std::ios::trunc);
        if (!out.is_open()) {
            return false;
        }
        const bool ok = export_session_to_stream(out, reports, summary, redact, annotation, config_snapshot, raw_windows, redact_addresses);
        out.flush();
        const bool good_after_flush = out.good();
        out.close();
        if (!ok || !good_after_flush || !out.good()) {
            std::error_code rm_ec;
            std::filesystem::remove(tmp_path, rm_ec);
            return false;
        }
    }

    std::filesystem::rename(tmp_path, file_path, ec);
    if (ec) {
        std::error_code rm_ec;
        std::filesystem::remove(tmp_path, rm_ec);
        return false;
    }
    return true;
}

} // namespace stuttometer
