#include "export_utils.hpp"
#include "gui_i18n.hpp"
#include "gui_state.hpp"
#include "gui_helpers.hpp"
#include "card_renderer.hpp"
#include <stuttometer/json_reporter.hpp>
#include <stuttometer/session_bundle.hpp>
#include <stuttometer/gui_config.hpp>
#include <stuttometer/internal/id_remapper.hpp>
#include "gui_controller.hpp"
#include "stuttometer/internal/gui_constants.hpp"

#include <windows.h>
#include <commctrl.h>
#include <nlohmann/json.hpp>
#include <chrono>
#include <ctime>
#include <filesystem>
#include <iomanip>
#include <sstream>
#include <string>

namespace stuttometer::gui {

namespace {

bool collect_session_export_data(
    std::vector<DiagnosticReport>& reports,
    std::vector<std::vector<EtwEventRecord>>& raw_windows,
    BenchmarkSummary& summary
) {
    if (g_stutters.empty()) {
        return false;
    }

    reports.clear();
    raw_windows.clear();
    reports.reserve(g_stutters.size());
    raw_windows.reserve(g_stutters.size());
    for (const auto& item : g_stutters) {
        if (item.report) {
            reports.push_back(*item.report);
            raw_windows.push_back(item.raw_window);
        }
    }
    if (reports.empty()) {
        return false;
    }

    summary = BenchmarkSummary{};
    if (g_controller) {
        auto bench = g_controller->get_session_benchmark();
        if (bench) {
            // Pass unredacted summary so SessionBundleExporter::serialize_summary_json remaps
            // target_pid through the shared IdRemapper (aligning summary.target_pid with reports[]).
            summary = bench->get_summary(false);
        }
    }
    return true;
}

std::wstring make_session_default_filename() {
    const auto now = std::chrono::system_clock::now();
    const std::time_t t = std::chrono::system_clock::to_time_t(now);
    std::tm utc_tm{};
    gmtime_s(&utc_tm, &t);
    std::wostringstream oss;
    oss << L"stutto_session_" << std::put_time(&utc_tm, L"%Y%m%d_%H%M%S") << L".json";
    return oss.str();
}

} // namespace

void copy_selected_report_json(HWND hwnd) {
    std::vector<const DiagnosticReport*> selected_reports;
    if (g_h_list_stutters) {
        int lv_idx = -1;
        while ((lv_idx = ListView_GetNextItem(g_h_list_stutters, lv_idx, LVNI_SELECTED)) != -1) {
            LVITEMW lvi{};
            lvi.mask = LVIF_PARAM;
            lvi.iItem = lv_idx;
            if (ListView_GetItem(g_h_list_stutters, &lvi)) {
                const uint32_t id = static_cast<uint32_t>(lvi.lParam);
                for (const auto& rec : g_stutters) {
                    if (rec.id == id && rec.report) {
                        selected_reports.push_back(rec.report.get());
                        break;
                    }
                }
            }
        }
    }

    if (selected_reports.empty()) {
        if (g_selected_stutter_index < 0 || g_selected_stutter_index >= static_cast<int>(g_stutters.size())) {
            return;
        }
        const auto& item = g_stutters[g_selected_stutter_index];
        if (!item.report) {
            return;
        }
        selected_reports.push_back(item.report.get());
    }

    JsonReporter reporter;
    const bool effective_redact = g_settings_config.redact ||
        std::any_of(selected_reports.begin(), selected_reports.end(),
            [](const DiagnosticReport* r) { return r && r->redacted; });
    std::string json;
    if (selected_reports.size() == 1) {
        json = reporter.to_json_string(*selected_reports[0], effective_redact, 2);
    } else {
        nlohmann::json arr = nlohmann::json::array();
        IdRemapper remapper;
        for (const DiagnosticReport* report : selected_reports) {
            arr.push_back(reporter.to_json(*report, effective_redact, effective_redact ? &remapper : nullptr));
        }
        json = arr.dump(2, ' ', false, nlohmann::json::error_handler_t::replace);
    }
    copy_utf8_to_clipboard(hwnd, json);
}

void copy_session_bundle(HWND hwnd) {
    const bool redact = g_settings_config.redact;
    std::vector<DiagnosticReport> reports;
    std::vector<std::vector<EtwEventRecord>> raw_windows;
    BenchmarkSummary summary{};
    if (!collect_session_export_data(reports, raw_windows, summary)) {
        return;
    }

    const bool effective_redact = redact ||
        std::any_of(reports.begin(), reports.end(),
            [](const DiagnosticReport& r) { return r.redacted; });
    nlohmann::json config_snapshot = serialize_gui_settings_to_json(g_settings_config, 0, 0, false);
    config_snapshot["capture_mode"] = std::string(capture_mode_to_string(summary.effective_capture_mode()));
    std::string json;
    bool ok = SessionBundleExporter::export_session_string(
        json, reports, summary, effective_redact, nullptr, &config_snapshot, &raw_windows
    );
    if (ok) {
        ok = copy_utf8_to_clipboard(hwnd, json);
    }

    show_button_feedback(hwnd, g_h_btn_copy, i18n::tr(ok ? i18n::StrId::FeedbackCopied : i18n::StrId::FeedbackFailed).data(), gui_constants::BUTTON_FEEDBACK_MS);
}

void export_session_bundle(HWND hwnd) {
    const bool redact = g_settings_config.redact;
    std::vector<DiagnosticReport> reports;
    std::vector<std::vector<EtwEventRecord>> raw_windows;
    BenchmarkSummary summary{};
    if (!collect_session_export_data(reports, raw_windows, summary)) {
        return;
    }

    const std::wstring default_name = make_session_default_filename();
    wchar_t filename_buf[MAX_PATH]{};
    wcsncpy_s(filename_buf, default_name.c_str(), _TRUNCATE);
    if (prompt_save_file(hwnd, i18n::tr(i18n::StrId::ExportFilterJson).data(), L"json", filename_buf)) {
        if (!IsWindow(hwnd)) {
            return;
        }
        const std::filesystem::path out_path(filename_buf);
        const bool effective_redact = redact ||
            std::any_of(reports.begin(), reports.end(),
                [](const DiagnosticReport& r) { return r.redacted; });
        nlohmann::json config_snapshot = serialize_gui_settings_to_json(g_settings_config, 0, 0, false);
        config_snapshot["capture_mode"] = std::string(capture_mode_to_string(summary.effective_capture_mode()));
        const bool ok = SessionBundleExporter::export_session(
            out_path,
            reports,
            summary,
            effective_redact,
            nullptr,
            &config_snapshot,
            &raw_windows
        );
        show_button_feedback(hwnd, g_h_btn_export, i18n::tr(ok ? i18n::StrId::FeedbackExported : i18n::StrId::FeedbackFailed).data(), gui_constants::BUTTON_FEEDBACK_MS);
    }
}

void copy_selected_report_card(HWND hwnd) {
    if (g_selected_stutter_index < 0 || g_selected_stutter_index >= static_cast<int>(g_stutters.size())) {
        return;
    }

    const auto& item = g_stutters[g_selected_stutter_index];
    if (!item.report) {
        return;
    }
    CardRenderOptions opts;
    opts.redact = g_settings_config.redact;
    bool ok = CardRenderer::copy_card_to_clipboard(hwnd, *item.report, opts);

    show_button_feedback(hwnd, g_h_btn_copy_card, i18n::tr(ok ? i18n::StrId::FeedbackCopied : i18n::StrId::FeedbackFailed).data(), gui_constants::BUTTON_FEEDBACK_MS);
}

void export_selected_report_card(HWND hwnd) {
    if (g_selected_stutter_index < 0 || g_selected_stutter_index >= static_cast<int>(g_stutters.size())) {
        return;
    }

    const auto& item = g_stutters[g_selected_stutter_index];
    if (!item.report) {
        return;
    }
    const DiagnosticReport report_copy = *item.report;
    wchar_t filename_buf[MAX_PATH] = L"stutto_card.png";
    if (prompt_save_file(hwnd, i18n::tr(i18n::StrId::ExportFilterPng).data(), L"png", filename_buf)) {
        if (!IsWindow(hwnd)) {
            return;
        }
        CardRenderOptions opts;
        opts.redact = g_settings_config.redact;
        bool ok = CardRenderer::save_card_to_png(report_copy, std::filesystem::path(filename_buf), opts);
        show_button_feedback(hwnd, g_h_btn_export_card, i18n::tr(ok ? i18n::StrId::FeedbackExported : i18n::StrId::FeedbackFailed).data(), gui_constants::BUTTON_FEEDBACK_MS);
    }
}

} // namespace stuttometer::gui
