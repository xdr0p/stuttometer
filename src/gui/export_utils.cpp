#include "export_utils.hpp"
#include "gui_state.hpp"
#include "gui_helpers.hpp"
#include "card_renderer.hpp"
#include <stuttometer/json_reporter.hpp>
#include <stuttometer/session_bundle.hpp>
#include <stuttometer/gui_config.hpp>
#include "gui_controller.hpp"
#include "stuttometer/internal/gui_constants.hpp"

#include <windows.h>
#include <commctrl.h>
#include <commdlg.h>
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
    BenchmarkSummary& summary,
    bool redact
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
            summary = bench->get_summary(redact);
        }
    }
    return true;
}

std::wstring make_feedback_default_filename() {
    const auto now = std::chrono::system_clock::now();
    const std::time_t t = std::chrono::system_clock::to_time_t(now);
    std::tm utc_tm{};
    gmtime_s(&utc_tm, &t);
    std::wostringstream oss;
    oss << L"stutto_feedback_" << std::put_time(&utc_tm, L"%Y%m%d_%H%M%S") << L".json";
    return oss.str();
}

enum class AnnotationModalResult {
    CANCEL = 0,
    SKIP = 1,
    EXPORT = 2
};

struct AnnotationModalState {
    HWND h_combo_context{nullptr};
    HWND h_combo_verdict{nullptr};
    HWND h_edit_note{nullptr};
    HWND h_chk_dont_ask{nullptr};
    BundleAnnotation annotation{};
    bool dont_ask_again{false};
    AnnotationModalResult result{AnnotationModalResult::CANCEL};
};

constexpr int IDC_FB_CONTEXT  = 2101;
constexpr int IDC_FB_VERDICT  = 2102;
constexpr int IDC_FB_NOTE     = 2103;
constexpr int IDC_FB_DONT_ASK = 2104;
constexpr int IDC_FB_SKIP     = 2105;
constexpr int IDC_FB_EXPORT   = 2106;

LRESULT CALLBACK FeedbackAnnotationWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    auto* state = reinterpret_cast<AnnotationModalState*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    switch (msg) {
        case WM_CREATE: {
            auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
            state = reinterpret_cast<AnnotationModalState*>(cs->lpCreateParams);
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(state));

            HFONT hFont = static_cast<HFONT>(GetStockObject(DEFAULT_GUI_FONT));

            auto mk_label = [&](const wchar_t* text, int x, int y, int w, int h) {
                HWND hw = CreateWindowExW(0, L"STATIC", text, WS_CHILD | WS_VISIBLE, x, y, w, h, hwnd, nullptr, cs->hInstance, nullptr);
                SendMessageW(hw, WM_SETFONT, reinterpret_cast<WPARAM>(hFont), TRUE);
            };

            mk_label(L"What was happening on screen?", 16, 14, 380, 18);
            state->h_combo_context = CreateWindowExW(
                0, L"COMBOBOX", nullptr,
                WS_CHILD | WS_VISIBLE | WS_TABSTOP | CBS_DROPDOWNLIST | WS_VSCROLL,
                16, 36, 380, 180, hwnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDC_FB_CONTEXT)), cs->hInstance, nullptr
            );
            SendMessageW(state->h_combo_context, WM_SETFONT, reinterpret_cast<WPARAM>(hFont), TRUE);
            const wchar_t* ctx_labels[] = {
                L"Unsure", L"Gameplay", L"Loading screen", L"Menu / Map", L"Alt-tab / Focus change", L"Other transition"
            };
            for (const wchar_t* lbl : ctx_labels) {
                SendMessageW(state->h_combo_context, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(lbl));
            }
            SendMessageW(state->h_combo_context, CB_SETCURSEL, 0, 0);

            mk_label(L"Was the report accurate?", 16, 70, 380, 18);
            state->h_combo_verdict = CreateWindowExW(
                0, L"COMBOBOX", nullptr,
                WS_CHILD | WS_VISIBLE | WS_TABSTOP | CBS_DROPDOWNLIST | WS_VSCROLL,
                16, 92, 380, 160, hwnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDC_FB_VERDICT)), cs->hInstance, nullptr
            );
            SendMessageW(state->h_combo_verdict, WM_SETFONT, reinterpret_cast<WPARAM>(hFont), TRUE);
            const wchar_t* verdict_labels[] = {
                L"Unsure", L"Report was right", L"False positive (not a stutter)", L"Missed a stutter", L"Wrong root cause"
            };
            for (const wchar_t* lbl : verdict_labels) {
                SendMessageW(state->h_combo_verdict, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(lbl));
            }
            SendMessageW(state->h_combo_verdict, CB_SETCURSEL, 0, 0);

            mk_label(L"Optional note (paths/usernames scrubbed automatically):", 16, 126, 380, 18);
            state->h_edit_note = CreateWindowExW(
                WS_EX_CLIENTEDGE, L"EDIT", L"",
                WS_CHILD | WS_VISIBLE | WS_TABSTOP | ES_AUTOHSCROLL,
                16, 148, 380, 24, hwnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDC_FB_NOTE)), cs->hInstance, nullptr
            );
            SendMessageW(state->h_edit_note, WM_SETFONT, reinterpret_cast<WPARAM>(hFont), TRUE);
            SendMessageW(state->h_edit_note, EM_LIMITTEXT, 200, 0);

            state->h_chk_dont_ask = CreateWindowExW(
                0, L"BUTTON", L"Don't ask again this session",
                WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_AUTOCHECKBOX,
                16, 184, 240, 20, hwnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDC_FB_DONT_ASK)), cs->hInstance, nullptr
            );
            SendMessageW(state->h_chk_dont_ask, WM_SETFONT, reinterpret_cast<WPARAM>(hFont), TRUE);

            HWND hSkip = CreateWindowExW(
                0, L"BUTTON", L"Skip",
                WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_PUSHBUTTON,
                216, 218, 84, 28, hwnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDC_FB_SKIP)), cs->hInstance, nullptr
            );
            SendMessageW(hSkip, WM_SETFONT, reinterpret_cast<WPARAM>(hFont), TRUE);

            HWND hExport = CreateWindowExW(
                0, L"BUTTON", L"Export",
                WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_DEFPUSHBUTTON,
                312, 218, 84, 28, hwnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDC_FB_EXPORT)), cs->hInstance, nullptr
            );
            SendMessageW(hExport, WM_SETFONT, reinterpret_cast<WPARAM>(hFont), TRUE);
            return 0;
        }

        case WM_COMMAND: {
            if (!state) break;
            const int id = LOWORD(wParam);
            if (id == IDC_FB_SKIP || id == IDC_FB_EXPORT) {
                state->dont_ask_again = (SendMessageW(state->h_chk_dont_ask, BM_GETCHECK, 0, 0) == BST_CHECKED);
                if (id == IDC_FB_EXPORT) {
                    static constexpr const char* CTX_KEYS[] = {
                        "unsure", "gameplay", "loading", "menu", "alt_tab", "transition_other"
                    };
                    static constexpr const char* VERDICT_KEYS[] = {
                        "unsure", "correct", "false_positive", "missed_event", "wrong_cause"
                    };
                    LRESULT ctx_idx = SendMessageW(state->h_combo_context, CB_GETCURSEL, 0, 0);
                    LRESULT ver_idx = SendMessageW(state->h_combo_verdict, CB_GETCURSEL, 0, 0);
                    state->annotation.context = (ctx_idx >= 0 && ctx_idx < 6) ? CTX_KEYS[ctx_idx] : "unsure";
                    state->annotation.verdict = (ver_idx >= 0 && ver_idx < 5) ? VERDICT_KEYS[ver_idx] : "unsure";

                    wchar_t note_w[256]{};
                    GetWindowTextW(state->h_edit_note, note_w, 255);
                    state->annotation.note = wstring_to_utf8(note_w);
                    state->result = AnnotationModalResult::EXPORT;
                } else {
                    state->result = AnnotationModalResult::SKIP;
                }
                DestroyWindow(hwnd);
                return 0;
            }
            break;
        }

        case WM_CLOSE: {
            if (state) {
                state->result = AnnotationModalResult::CANCEL;
            }
            DestroyWindow(hwnd);
            return 0;
        }
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

AnnotationModalResult show_feedback_annotation_modal(
    HWND parent,
    BundleAnnotation& out_annotation,
    bool& out_dont_ask_again
) {
    static bool s_class_registered = false;
    const wchar_t* cls_name = L"StuttometerFeedbackAnnotationClass";
    if (!register_window_class_once(s_class_registered, cls_name, FeedbackAnnotationWndProc, GetModuleHandleW(nullptr))) {
        return AnnotationModalResult::SKIP;
    }

    const DWORD style = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU;
    const RECT rc = compute_centered_dialog_rect(parent, 416, 262, style);
    AnnotationModalState state{};
    HWND hDlg = CreateWindowExW(
        WS_EX_DLGMODALFRAME, cls_name, L"Export Feedback Bundle",
        style, rc.left, rc.top, rc.right - rc.left, rc.bottom - rc.top,
        parent, nullptr, GetModuleHandleW(nullptr), &state
    );
    if (!hDlg) {
        return AnnotationModalResult::SKIP;
    }

    ShowWindow(hDlg, SW_SHOW);
    UpdateWindow(hDlg);
    run_modal_message_loop(hDlg, parent);

    out_annotation = state.annotation;
    out_dont_ask_again = state.dont_ask_again;
    return state.result;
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
    const bool redact = g_settings_config.redact;
    std::string json;
    if (selected_reports.size() == 1) {
        json = reporter.to_json_string(*selected_reports[0], redact, 2);
    } else {
        nlohmann::json arr = nlohmann::json::array();
        for (const DiagnosticReport* report : selected_reports) {
            arr.push_back(reporter.to_json(*report, redact));
        }
        json = arr.dump(2);
    }
    copy_utf8_to_clipboard(hwnd, json);
}

void copy_session_bundle(HWND hwnd) {
    const bool redact = g_settings_config.redact;
    std::vector<DiagnosticReport> reports;
    std::vector<std::vector<EtwEventRecord>> raw_windows;
    BenchmarkSummary summary{};
    if (!collect_session_export_data(reports, raw_windows, summary, redact)) {
        return;
    }

    const nlohmann::json config_snapshot = serialize_gui_settings_to_json(g_settings_config, 0, 0, false);
    std::string json;
    bool ok = SessionBundleExporter::export_session_string(
        json, reports, summary, redact, nullptr, &config_snapshot, &raw_windows
    );
    if (ok) {
        ok = copy_utf8_to_clipboard(hwnd, json);
    }

    show_button_feedback(hwnd, g_h_btn_copy, ok ? L"Copied \u2713" : L"Failed \u2715", gui_constants::BUTTON_FEEDBACK_MS);
}

void export_session_bundle(HWND hwnd) {
    const bool redact = g_settings_config.redact;
    std::vector<DiagnosticReport> reports;
    std::vector<std::vector<EtwEventRecord>> raw_windows;
    BenchmarkSummary summary{};
    if (!collect_session_export_data(reports, raw_windows, summary, redact)) {
        return;
    }

    static bool s_skip_annotation_this_session = false;
    BundleAnnotation annotation{};
    bool use_annotation = false;
    if (!s_skip_annotation_this_session) {
        bool dont_ask = false;
        const auto modal_res = show_feedback_annotation_modal(hwnd, annotation, dont_ask);
        if (modal_res == AnnotationModalResult::CANCEL) {
            return;
        }
        if (dont_ask) {
            s_skip_annotation_this_session = true;
        }
        use_annotation = (modal_res == AnnotationModalResult::EXPORT);
    }

    const std::wstring default_name = make_feedback_default_filename();
    wchar_t filename_buf[MAX_PATH]{};
    wcsncpy_s(filename_buf, default_name.c_str(), _TRUNCATE);
    if (prompt_save_file(hwnd, L"JSON Files (*.json)\0*.json\0All Files (*.*)\0*.*\0", L"json", filename_buf)) {
        const std::filesystem::path out_path(filename_buf);
        const nlohmann::json config_snapshot = serialize_gui_settings_to_json(g_settings_config, 0, 0, false);
        const bool ok = SessionBundleExporter::export_session(
            out_path,
            reports,
            summary,
            redact,
            use_annotation ? &annotation : nullptr,
            &config_snapshot,
            &raw_windows
        );
        show_button_feedback(hwnd, g_h_btn_export, ok ? L"Exported \u2713" : L"Failed \u2715", gui_constants::BUTTON_FEEDBACK_MS);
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
    bool ok = CardRenderer::copy_card_to_clipboard(hwnd, *item.report, opts);

    show_button_feedback(hwnd, g_h_btn_copy_card, ok ? L"Copied \u2713" : L"Failed \u2715", gui_constants::BUTTON_FEEDBACK_MS);
}

void export_selected_report_card(HWND hwnd) {
    if (g_selected_stutter_index < 0 || g_selected_stutter_index >= static_cast<int>(g_stutters.size())) {
        return;
    }

    const auto& item = g_stutters[g_selected_stutter_index];
    if (!item.report) {
        return;
    }
    wchar_t filename_buf[MAX_PATH] = L"stutto_card.png";
    if (prompt_save_file(hwnd, L"PNG Image (*.png)\0*.png\0All Files (*.*)\0*.*\0", L"png", filename_buf)) {
        CardRenderOptions opts;
        bool ok = CardRenderer::save_card_to_png(*item.report, std::filesystem::path(filename_buf), opts);
        show_button_feedback(hwnd, g_h_btn_export_card, ok ? L"Exported \u2713" : L"Failed \u2715", gui_constants::BUTTON_FEEDBACK_MS);
    }
}

} // namespace stuttometer::gui
