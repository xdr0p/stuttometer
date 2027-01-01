#include "benchmark_view.hpp"
#include "gui_state.hpp"
#include "theme.hpp"
#include "gui_i18n.hpp"
#include "gui_helpers.hpp"
#include "gui_string_utils.hpp"
#include "stuttometer/internal/gui_constants.hpp"
#include "stuttometer/internal/display_strings.hpp"
#include <commctrl.h>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>
#include <cmath>
#include <functional>

namespace stuttometer::gui {

static std::atomic<bool> s_benchmark_dialog_open{false};

constexpr int IDC_BENCH_COPY_SUMMARY  = 3001;
constexpr int IDC_BENCH_EXPORT_JSON   = 3002;
constexpr int IDC_BENCH_RESET_SESSION = 3003;
constexpr int IDC_BENCH_CLOSE         = 3004;
constexpr UINT_PTR IDT_BENCH_REFRESH  = 4001;

struct BenchmarkViewState {
    std::shared_ptr<SessionBenchmark> benchmark;
    bool redact{false};
    HWND h_btn_copy{nullptr};
    HWND h_btn_export{nullptr};
    HWND h_btn_reset{nullptr};
    HWND h_btn_close{nullptr};
    HFONT font_title{nullptr};
    HFONT font_metric_val{nullptr};
    HFONT font_regular{nullptr};
    HFONT font_bold{nullptr};
    HFONT font_small{nullptr};
    int dpi{96};
    std::wstring copy_btn_text{i18n::tr(i18n::StrId::BenchCopySummary)};
    std::wstring export_btn_text{i18n::tr(i18n::StrId::BenchExportJson)};
    // cached_summary is UI-thread-only state. All mutations occur in WM_CREATE,
    // WM_TIMER, WM_COMMAND, and (one-shot) WM_PAINT. No synchronization required.
    BenchmarkSummary cached_summary{};
    bool summary_valid{false};
    std::function<bool()> is_capturing_fn{nullptr};
    std::function<void()> on_reset_fn{nullptr};
};

namespace {

enum class ColumnAlign : uint8_t { Left, Center, Right };

struct TableColumn {
    const wchar_t* header;
    int            width_px;
    ColumnAlign    align;
};

struct RowCell {
    std::wstring text;
    COLORREF     color{RGB(226, 232, 240)};
    double       bar_pct{-1.0}; // >= 0.0 renders a proportional horizontal bar on the left side of the cell
};

UINT align_to_dt(ColumnAlign a) noexcept {
    switch (a) {
        case ColumnAlign::Center: return DT_CENTER;
        case ColumnAlign::Right:  return DT_RIGHT;
        case ColumnAlign::Left:
        default:                  return DT_LEFT;
    }
}

void draw_table(HDC hdc, const RECT& table_rc, int dpi,
                const TableColumn* columns, size_t num_columns,
                const std::vector<std::vector<RowCell>>& rows,
                HFONT font_header, HFONT font_cell,
                HBRUSH br_alt_row, HPEN pen_divider,
                const wchar_t* empty_msg = nullptr)
{
    auto scale = [dpi](int px) { return scale_px(px, static_cast<UINT>(dpi)); };

    const int pad      = scale(10);
    const int row_h    = scale(25);
    const int hdr_h    = scale(20);
    const int sep_y    = scale(22);
    const int v_top    = scale(2);
    const int v_bot    = scale(18);
    const int outer    = scale(16);
    const int inner    = scale(8);

    std::vector<std::pair<int,int>> col_bounds;
    col_bounds.reserve(num_columns);

    int cur_x = table_rc.left + outer;
    const int table_inner_right = table_rc.right - outer;
    const int available_w = std::max(0, table_inner_right - cur_x);

    int fixed_total = 0;
    for (size_t i = 1; i < num_columns; ++i) fixed_total += columns[i].width_px;

    const int min_col0 = std::min(scale(150), available_w);
    std::vector<int> col_widths(num_columns, 0);
    if (fixed_total + min_col0 > available_w && fixed_total > 0) {
        // Proportionally shrink fixed columns so total width never overflows table_inner_right
        const int budget_fixed = std::max(0, available_w - min_col0);
        int assigned_fixed = 0;
        for (size_t i = 1; i < num_columns; ++i) {
            col_widths[i] = static_cast<int>((static_cast<long long>(columns[i].width_px) * budget_fixed) / fixed_total);
            assigned_fixed += col_widths[i];
        }
        col_widths[0] = std::max(0, available_w - assigned_fixed);
    } else {
        col_widths[0] = std::max(min_col0, available_w - fixed_total);
        for (size_t i = 1; i < num_columns; ++i) {
            col_widths[i] = columns[i].width_px;
        }
    }

    for (size_t i = 0; i < num_columns; ++i) {
        col_bounds.push_back({cur_x, cur_x + col_widths[i]});
        cur_x += col_widths[i];
    }

    // 1. Header (ALWAYS drawn)
    const int hdr_y = table_rc.top + scale(38);
    HGDIOBJ old_font = SelectObject(hdc, font_header);
    SetTextColor(hdc, RGB(100, 116, 139));
    for (size_t i = 0; i < num_columns; ++i) {
        RECT rc = { col_bounds[i].first + pad, hdr_y,
                    col_bounds[i].second - pad, hdr_y + hdr_h };
        DrawTextW(hdc, columns[i].header, -1, &rc,
                  align_to_dt(columns[i].align) | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
    }

    // 2. Dividers (ALWAYS drawn)
    HGDIOBJ old_pen = SelectObject(hdc, pen_divider);
    for (size_t i = 0; i + 1 < num_columns; ++i) {
        MoveToEx(hdc, col_bounds[i].second, hdr_y + v_top, NULL);
        LineTo  (hdc, col_bounds[i].second, hdr_y + v_bot);
    }
    MoveToEx(hdc, table_rc.left + scale(12), hdr_y + sep_y, NULL);
    LineTo  (hdc, table_rc.right - scale(12), hdr_y + sep_y);
    SelectObject(hdc, old_pen);

    // 3. Body: Either empty message or culprit rows
    if (rows.empty()) {
        if (empty_msg) {
            SelectObject(hdc, font_cell);
            SetTextColor(hdc, RGB(148, 163, 184));
            RECT empty_rc = { table_rc.left + outer, hdr_y + scale(28),
                              table_rc.right - outer, table_rc.bottom - scale(16) };
            DrawTextW(hdc, empty_msg, -1, &empty_rc, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
        }
    } else {
        int row_y = hdr_y + scale(26);
        SelectObject(hdc, font_cell);
        for (size_t r = 0; r < rows.size(); ++r) {
            if (row_y + row_h > table_rc.bottom - scale(8)) break;

            if (r % 2 == 1) {
                RECT rr = { table_rc.left + inner, row_y,
                            table_rc.right - inner, row_y + row_h };
                FillRect(hdc, &rr, br_alt_row);
            }
            const auto& cells = rows[r];
            for (size_t c = 0; c < cells.size() && c < num_columns; ++c) {
                SetTextColor(hdc, cells[c].color);
                RECT cr = { col_bounds[c].first + pad, row_y,
                            col_bounds[c].second - pad, row_y + row_h };
                const int cell_w = cr.right - cr.left;
                if (cells[c].bar_pct >= 0.0 && cell_w >= scale(68)) {
                    const int bar_w  = std::max(scale(18), cell_w - scale(52));
                    const int bar_h  = scale(4);
                    const int bar_y  = row_y + (row_h - bar_h) / 2;
                    RECT track_rc = { cr.left, bar_y, cr.left + bar_w, bar_y + bar_h };
                    HBRUSH br_track = CreateSolidBrush(RGB(20, 24, 33));
                    FillRect(hdc, &track_rc, br_track);
                    DeleteObject(br_track);

                    double clamped = std::clamp(cells[c].bar_pct, 0.0, 100.0);
                    int fill_w = static_cast<int>(std::lround((clamped / 100.0) * bar_w));
                    if (clamped > 0.0 && fill_w < scale(2)) fill_w = std::min(bar_w, scale(2));
                    fill_w = std::min(bar_w, fill_w);
                    if (fill_w > 0) {
                        RECT fill_rc = { cr.left, bar_y, cr.left + fill_w, bar_y + bar_h };
                        HBRUSH br_fill = CreateSolidBrush(COLOR_ACCENT_AMB);
                        FillRect(hdc, &fill_rc, br_fill);
                        DeleteObject(br_fill);
                    }

                    RECT txt_rc = { cr.left + bar_w + scale(6), row_y, cr.right, row_y + row_h };
                    DrawTextW(hdc, cells[c].text.c_str(), -1, &txt_rc,
                              DT_RIGHT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
                } else {
                    DrawTextW(hdc, cells[c].text.c_str(), -1, &cr,
                              align_to_dt(columns[c].align) | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
                }
            }
            row_y += row_h;
        }
    }

    SelectObject(hdc, old_font);
}

[[nodiscard]] bool benchmark_has_any_data(const BenchmarkSummary& s) noexcept {
    return s.total_frames > 0 ||
           s.total_triggers > 0 ||
           s.audio_glitches_detected > 0 ||
           !s.culprits.empty();
}

} // anonymous namespace

static void update_button_states(BenchmarkViewState* state) {
    if (!state) return;
    const bool has_data = benchmark_has_any_data(state->cached_summary);
    if (state->h_btn_copy)   EnableWindow(state->h_btn_copy, has_data ? TRUE : FALSE);
    if (state->h_btn_export) EnableWindow(state->h_btn_export, has_data ? TRUE : FALSE);
    if (state->h_btn_reset)  EnableWindow(state->h_btn_reset, has_data ? TRUE : FALSE);
}

static void refresh_cached_summary(BenchmarkViewState* state) {
    if (!state || !state->benchmark) return;
    state->cached_summary = state->benchmark->get_summary(state->redact);
    state->summary_valid = true;
    update_button_states(state);
}

static void update_fonts(BenchmarkViewState* state, int dpi) {
    state->dpi = dpi;
    if (state->font_title) DeleteObject(state->font_title);
    if (state->font_metric_val) DeleteObject(state->font_metric_val);
    if (state->font_regular) DeleteObject(state->font_regular);
    if (state->font_bold) DeleteObject(state->font_bold);
    if (state->font_small) DeleteObject(state->font_small);

    const wchar_t* ui_font = i18n::ui_font_family();
    auto make_font = [dpi, ui_font](int pt, int weight) {
        int height = -static_cast<int>(std::lround(MulDiv(pt, dpi, 72) * g_ui_scale));
        return CreateFontW(height, 0, 0, 0, weight, FALSE, FALSE, FALSE,
                           DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                           CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_DONTCARE, ui_font);
    };

    state->font_title = make_font(13, FW_BOLD);
    state->font_metric_val = make_font(16, FW_BOLD);
    state->font_regular = make_font(9, FW_NORMAL);
    state->font_bold = make_font(9, FW_BOLD);
    state->font_small = make_font(8, FW_NORMAL);
}

static void draw_rounded_card(HDC hdc, const RECT& rc, COLORREF bg_color, COLORREF border_color, int radius) {
    HBRUSH br = CreateSolidBrush(bg_color);
    HPEN pen = CreatePen(PS_SOLID, 1, border_color);
    HGDIOBJ old_br = SelectObject(hdc, br);
    HGDIOBJ old_pen = SelectObject(hdc, pen);

    RoundRect(hdc, rc.left, rc.top, rc.right, rc.bottom, radius, radius);

    SelectObject(hdc, old_pen);
    SelectObject(hdc, old_br);
    DeleteObject(pen);
    DeleteObject(br);
}

struct BenchmarkInitParams {
    std::shared_ptr<SessionBenchmark> benchmark;
    bool redact{false};
    std::function<bool()> is_capturing_fn{nullptr};
    std::function<void()> on_reset_fn{nullptr};
};

static LRESULT CALLBACK BenchmarkWindowProc(HWND hwnd, UINT uMsg, WPARAM wParam, LPARAM lParam) {
    auto* state = reinterpret_cast<BenchmarkViewState*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));

    switch (uMsg) {
        case WM_CLOSE: {
            dismiss_modal_dialog(hwnd);
            return 0;
        }

        case WM_CREATE: {
            auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
            auto* params = reinterpret_cast<BenchmarkInitParams*>(cs->lpCreateParams);
            state = new BenchmarkViewState();
            if (params) {
                state->benchmark = params->benchmark;
                state->redact = params->redact;
                state->is_capturing_fn = params->is_capturing_fn;
                state->on_reset_fn = params->on_reset_fn;
            }
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(state));

            UINT dpi = GetDpiForWindow(hwnd);
            if (dpi == 0) dpi = 96;
            update_fonts(state, dpi);

            HINSTANCE hInst = cs->hInstance;
            state->h_btn_copy = CreateWindowExW(0, L"BUTTON", i18n::tr(i18n::StrId::BenchCopySummary).data(), WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_OWNERDRAW,
                                                0, 0, 0, 0, hwnd, (HMENU)(INT_PTR)IDC_BENCH_COPY_SUMMARY, hInst, NULL);
            state->h_btn_export = CreateWindowExW(0, L"BUTTON", i18n::tr(i18n::StrId::BenchExportJson).data(), WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_OWNERDRAW,
                                                  0, 0, 0, 0, hwnd, (HMENU)(INT_PTR)IDC_BENCH_EXPORT_JSON, hInst, NULL);
            state->h_btn_reset = CreateWindowExW(0, L"BUTTON", i18n::tr(i18n::StrId::BenchResetBtn).data(), WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_OWNERDRAW,
                                                 0, 0, 0, 0, hwnd, (HMENU)(INT_PTR)IDC_BENCH_RESET_SESSION, hInst, NULL);
            state->h_btn_close = CreateWindowExW(0, L"BUTTON", i18n::tr(i18n::StrId::Close).data(), WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_OWNERDRAW,
                                                 0, 0, 0, 0, hwnd, (HMENU)(INT_PTR)IDC_BENCH_CLOSE, hInst, NULL);

            SetWindowSubclass(state->h_btn_copy, DarkButtonSubclassProc, IDC_BENCH_COPY_SUMMARY, 0);
            SetWindowSubclass(state->h_btn_export, DarkButtonSubclassProc, IDC_BENCH_EXPORT_JSON, 0);
            SetWindowSubclass(state->h_btn_reset, DarkButtonSubclassProc, IDC_BENCH_RESET_SESSION, 0);
            SetWindowSubclass(state->h_btn_close, DarkButtonSubclassProc, IDC_BENCH_CLOSE, 0);

            SetTimer(hwnd, IDT_BENCH_REFRESH, gui_constants::BENCHMARK_REFRESH_MS, NULL);
            refresh_cached_summary(state);
            return 0;
        }

        case WM_SIZE: {
            if (!state) return 0;
            int width = LOWORD(lParam);
            int height = HIWORD(lParam);
            int dpi = state->dpi;
            auto scale = [dpi](int val) { return scale_px(val, static_cast<UINT>(dpi)); };

            int margin = scale(16);
            int btn_h = scale(34); // Standard 34px dialog action button height matching Settings dialog
            int btn_y = std::max(0, height - margin - btn_h);

            int btn_copy_w = scale(130);
            int btn_export_w = scale(120);
            int btn_reset_w = scale(84);
            int btn_close_w = scale(95);
            int gap = scale(10);
            int div_gap = scale(25); // 12px + 1px divider + 12px

            int bx = margin;
            MoveWindow(state->h_btn_copy, bx, btn_y, btn_copy_w, btn_h, TRUE);
            bx += btn_copy_w + gap;
            MoveWindow(state->h_btn_export, bx, btn_y, btn_export_w, btn_h, TRUE);
            bx += btn_export_w + div_gap;
            MoveWindow(state->h_btn_reset, bx, btn_y, btn_reset_w, btn_h, TRUE);

            int close_x = width - margin - btn_close_w;
            MoveWindow(state->h_btn_close, close_x, btn_y, btn_close_w, btn_h, TRUE);
            return 0;
        }

        case WM_DPICHANGED: {
            if (!state) return 0;
            UINT new_dpi = HIWORD(wParam);
            update_fonts(state, new_dpi);
            RECT* prc = reinterpret_cast<RECT*>(lParam);
            SetWindowPos(hwnd, NULL, prc->left, prc->top, prc->right - prc->left, prc->bottom - prc->top,
                         SWP_NOZORDER | SWP_NOACTIVATE);
            InvalidateRect(hwnd, NULL, TRUE);
            return 0;
        }

        case WM_TIMER: {
            if (wParam == IDT_BENCH_REFRESH) {
                refresh_cached_summary(state);
                InvalidateRect(hwnd, NULL, FALSE);
            }
            return 0;
        }

        case WM_CTLCOLORBTN: {
            SetBkColor((HDC)wParam, COLOR_BG);
            return (LRESULT)g_theme.br_bg;
        }

        case WM_DRAWITEM: {
            auto* pDIS = reinterpret_cast<LPDRAWITEMSTRUCT>(lParam);
            if (!pDIS || !state) return FALSE;

            HDC hdc = pDIS->hDC;
            RECT rc = pDIS->rcItem;
            bool is_pressed = (pDIS->itemState & ODS_SELECTED);
            bool is_disabled = (pDIS->itemState & ODS_DISABLED);
            bool is_hovered = (GetPropW(pDIS->hwndItem, L"Hovered") != nullptr) && !is_disabled;

            // Pre-fill bounding rectangle with dialog background to eliminate light corner artifacts
            HBRUSH bg_parent = CreateSolidBrush(RGB(17, 19, 23));
            FillRect(hdc, &rc, bg_parent);
            DeleteObject(bg_parent);

            // Resolve button palette from g_theme via shared helper (Reset uses SecondarySlate like Settings)
            const auto pal = resolve_button_palette(BtnStyle::SecondarySlate, is_disabled, is_pressed, is_hovered);

            int dpi = state->dpi;
            int radius_px = scale_px(6, static_cast<UINT>(dpi)); // Crisp 3px corner radius, matching main_gui.cpp
            HGDIOBJ old_br = SelectObject(hdc, pal.brush);
            HGDIOBJ old_pen = SelectObject(hdc, pal.pen);
            RoundRect(hdc, rc.left, rc.top, rc.right, rc.bottom, radius_px, radius_px);
            SelectObject(hdc, old_pen);
            SelectObject(hdc, old_br);

            SetBkMode(hdc, TRANSPARENT);
            SetTextColor(hdc, pal.text_color);
            HGDIOBJ old_font = SelectObject(hdc, state->font_bold);

            std::wstring text;
            if (pDIS->CtlID == IDC_BENCH_COPY_SUMMARY) text = state->copy_btn_text;
            else if (pDIS->CtlID == IDC_BENCH_EXPORT_JSON) text = state->export_btn_text;
            else if (pDIS->CtlID == IDC_BENCH_RESET_SESSION) text = std::wstring(i18n::tr(i18n::StrId::BenchResetBtn));
            else if (pDIS->CtlID == IDC_BENCH_CLOSE) text = std::wstring(i18n::tr(i18n::StrId::Close));

            // Tactile 1px vertical offset when pressed, matching main_gui.cpp
            RECT text_rc = rc;
            if (is_pressed) {
                text_rc.top += 1;
                text_rc.bottom += 1;
            }

            DrawTextW(hdc, text.c_str(), -1, &text_rc, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
            SelectObject(hdc, old_font);
            return TRUE;
        }

        case WM_COMMAND: {
            int id = LOWORD(wParam);
            if (!state || !state->benchmark) break;

            if (id == IDC_BENCH_CLOSE || id == IDCANCEL) {
                dismiss_modal_dialog(hwnd);
                return 0;
            } else if (id == IDC_BENCH_RESET_SESSION) {
                int res = show_centered_message_box(hwnd,
                    i18n::tr(i18n::StrId::BenchResetConfirmBody).data(),
                    i18n::tr(i18n::StrId::BenchResetConfirmTitle).data(),
                    MB_YESNO | MB_ICONWARNING | MB_DEFBUTTON2);
                if (!IsWindow(hwnd)) return 0;
                state = reinterpret_cast<BenchmarkViewState*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
                if (!state || !state->benchmark) return 0;
                if (res != IDYES) return 0;

                state->copy_btn_text = std::wstring(i18n::tr(i18n::StrId::BenchCopySummary));
                state->export_btn_text = std::wstring(i18n::tr(i18n::StrId::BenchExportJson));
                const bool is_capturing = state->is_capturing_fn ? state->is_capturing_fn() : false;
                if (is_capturing) {
                    state->benchmark->reset();
                    if (g_controller) {
                        g_controller->notify_gui_activated();
                    } else {
                        state->benchmark->set_target_foreground(false, false);
                    }
                } else {
                    state->benchmark->retarget(0);
                }
                refresh_cached_summary(state);
                if (state->on_reset_fn) {
                    state->on_reset_fn();
                }
                InvalidateRect(hwnd, NULL, TRUE);
                InvalidateRect(state->h_btn_copy, NULL, TRUE);
                InvalidateRect(state->h_btn_export, NULL, TRUE);
                InvalidateRect(state->h_btn_reset, NULL, TRUE);
                if (state->h_btn_close) SetFocus(state->h_btn_close);
            } else if (id == IDC_BENCH_COPY_SUMMARY) {
                auto summary = state->benchmark->get_summary(state->redact);
                const bool ok = copy_utf8_to_clipboard(hwnd, summary.to_markdown());
                state->copy_btn_text = std::wstring(i18n::tr(ok ? i18n::StrId::FeedbackCopied : i18n::StrId::FeedbackFailed));
                InvalidateRect(state->h_btn_copy, NULL, TRUE);
            } else if (id == IDC_BENCH_EXPORT_JSON) {
                auto summary = state->benchmark->get_summary(state->redact);
                wchar_t filename_buf[MAX_PATH] = L"stutto_benchmark_summary.json";
                if (prompt_save_file(hwnd, i18n::tr(i18n::StrId::ExportFilterJson).data(), L"json", filename_buf)) {
                    if (!IsWindow(hwnd)) return 0;
                    state = reinterpret_cast<BenchmarkViewState*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
                    if (!state) return 0;
                    std::ofstream ofs(std::filesystem::path(filename_buf), std::ios::binary);
                    bool ok = false;
                    if (ofs.is_open()) {
                        ofs << summary.to_json();
                        ofs.flush();
                        ok = ofs.good();
                        ofs.close();
                        ok = ok && !ofs.fail();
                    }
                    state->export_btn_text = std::wstring(i18n::tr(ok ? i18n::StrId::FeedbackExported : i18n::StrId::FeedbackFailed));
                    InvalidateRect(state->h_btn_export, NULL, TRUE);
                }
            }
            return 0;
        }

        case WM_PAINT: {
            PAINTSTRUCT ps;
            HDC hdc = BeginPaint(hwnd, &ps);
            if (!state || !state->benchmark) {
                EndPaint(hwnd, &ps);
                return 0;
            }

            RECT client_rc;
            GetClientRect(hwnd, &client_rc);
            int width = client_rc.right - client_rc.left;
            int height = client_rc.bottom - client_rc.top;

            // Double buffering
            MemoryPaintDC mem_dc(hdc, width, height);
            HFONT old_mem_font = static_cast<HFONT>(GetCurrentObject(mem_dc, OBJ_FONT));

            // Fill background
            HBRUSH bg_br = CreateSolidBrush(RGB(17, 19, 23));
            FillRect(mem_dc, &client_rc, bg_br);
            DeleteObject(bg_br);

            int dpi = state->dpi;
            auto scale = [dpi](int val) { return scale_px(val, static_cast<UINT>(dpi)); };
            int margin = scale(16);

            if (!state->summary_valid) {
                refresh_cached_summary(state);
            }
            const auto& summary = state->cached_summary;
            const bool has_data = benchmark_has_any_data(summary);
            bool is_capturing = state->is_capturing_fn ? state->is_capturing_fn() : false;

            // 1. Top Banner Strip (Full-bleed header band, no floating card)
            int banner_y = 0;
            int banner_h = scale(72);
            RECT banner_rc = { 0, banner_y, width, banner_y + banner_h };
            HBRUSH hdr_br = CreateSolidBrush(COLOR_HEADER_BG);
            FillRect(mem_dc, &banner_rc, hdr_br);
            DeleteObject(hdr_br);
            HPEN hdr_pen = CreatePen(PS_SOLID, 1, COLOR_HEADER_BORDER);
            HGDIOBJ old_hdr_pen = SelectObject(mem_dc, hdr_pen);
            MoveToEx(mem_dc, 0, banner_h, nullptr);
            LineTo(mem_dc, width, banner_h);
            SelectObject(mem_dc, old_hdr_pen);
            DeleteObject(hdr_pen);

            SetBkMode(mem_dc, TRANSPARENT);

            // Target Process & PID
            const CaptureMode mode = summary.effective_capture_mode();
            std::wstring w_proc = std::wstring(i18n::tr(i18n::StrId::ProcessAllSystemWide));
            if (!is_capturing && !has_data && mode != CaptureMode::TARGETED) {
                w_proc = std::wstring(i18n::tr(i18n::StrId::BenchNoActiveSession));
            } else if (mode == CaptureMode::WAITING_FOR_PROCESS) {
                w_proc = !g_armed_target_name.empty()
                    ? (state->redact ? L"Process_REDACTED" : utf8_to_wide(g_armed_target_name))
                    : std::wstring(i18n::tr(i18n::StrId::StatusWaitingTarget));
            } else if (mode == CaptureMode::MONITOR_ALL) {
                w_proc = std::wstring(i18n::tr(i18n::StrId::ProcessAllSystemWide));
            } else if (!summary.target_process.empty()) {
                w_proc = utf8_to_wide(summary.target_process);
                if (summary.target_pid != 0) {
                    w_proc += L" (PID: " + std::to_wstring(summary.target_pid) + L")";
                }
            } else if (summary.target_pid != 0) {
                w_proc = L"PID: " + std::to_wstring(summary.target_pid);
            }

            SelectObject(mem_dc, state->font_title);
            SetTextColor(mem_dc, RGB(241, 245, 249));
            RECT title_rc = { margin, banner_rc.top + scale(12), width - margin - scale(180), banner_rc.top + scale(36) };
            DrawTextW(mem_dc, w_proc.c_str(), -1, &title_rc, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);

            // Duration (MM:SS), Frames, Stutters Detected / Session state
            std::wstring sub_text;
            if (summary.total_frames == 0) {
                if (has_data) {
                    if (summary.audio_glitches_detected > 0) {
                        sub_text = i18n::tr_fmt(i18n::StrId::BenchSubMonitorAllAudioFmt, {
                            std::to_wstring(summary.stutters_detected),
                            std::to_wstring(summary.audio_glitches_detected)
                        });
                    } else {
                        sub_text = i18n::tr_fmt(i18n::StrId::BenchSubMonitorAllFmt, {
                            std::to_wstring(summary.stutters_detected)
                        });
                    }
                } else if (is_capturing) {
                    if (mode == CaptureMode::WAITING_FOR_PROCESS) {
                        if (!g_armed_target_name.empty()) {
                            const std::wstring armed_label = state->redact
                                ? L"Process_REDACTED"
                                : utf8_to_wide(g_armed_target_name);
                            sub_text = i18n::tr_fmt(i18n::StrId::BenchSubWaitingTargetFmt, { armed_label });
                        } else {
                            sub_text = std::wstring(i18n::tr(i18n::StrId::StatusWaitingTarget));
                        }
                    } else if (mode == CaptureMode::MONITOR_ALL) {
                        sub_text = std::wstring(i18n::tr(i18n::StrId::BenchSubActiveSystemWide));
                    } else {
                        sub_text = std::wstring(i18n::tr(i18n::StrId::BenchSubActiveWaitingFrames));
                    }
                } else {
                    sub_text = std::wstring(i18n::tr(i18n::StrId::BenchSubIdleStart));
                }
            } else {
                const double safe_dur_ms = (std::isfinite(summary.duration_ms) && summary.duration_ms > 0.0) ? summary.duration_ms : 0.0;
                const unsigned total_sec = static_cast<unsigned>(safe_dur_ms / 1000.0);
                const unsigned mins = total_sec / 60;
                const unsigned secs = total_sec % 60;
                wchar_t dur_buf[32]{};
                wfmt(dur_buf, L"%02u:%02u", mins, secs);
                if (summary.audio_glitches_detected > 0) {
                    sub_text = i18n::tr_fmt(i18n::StrId::BenchSubMetricsAudioFmt, {
                        std::wstring(dur_buf),
                        std::to_wstring(summary.total_frames),
                        std::to_wstring(summary.stutters_detected),
                        std::to_wstring(summary.audio_glitches_detected)
                    });
                } else {
                    sub_text = i18n::tr_fmt(i18n::StrId::BenchSubMetricsFmt, {
                        std::wstring(dur_buf),
                        std::to_wstring(summary.total_frames),
                        std::to_wstring(summary.stutters_detected)
                    });
                }
            }

            SelectObject(mem_dc, state->font_regular);
            SetTextColor(mem_dc, RGB(148, 163, 184));
            RECT sub_rc = { margin, banner_rc.top + scale(38), width - margin, banner_rc.top + scale(60) };
            DrawTextW(mem_dc, sub_text.c_str(), -1, &sub_rc, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);

            // 2. Unified 6-Column Hairline-Divided KPI Strip
            int grid_y = banner_y + banner_h + scale(12);
            int grid_h = scale(70);
            int num_cards = 6;
            int strip_w = width - 2 * margin;
            int col_w = strip_w / num_cards;

            struct MetricCardData {
                std::wstring label;
                std::wstring value;
                COLORREF val_color;
            };

            std::wstring avg_fps_str = (summary.frametimes.avg_fps > 0.0)
                ? std::to_wstring(static_cast<int>(std::round(summary.frametimes.avg_fps)))
                : L"--";
            COLORREF avg_color = (summary.frametimes.avg_fps > 0.0) ? COLOR_TEXT_BRIGHT : COLOR_TEXT_MUTED;

            std::wstring low_1_str = (summary.frametimes.low_1pct_fps > 0.0)
                ? std::to_wstring(static_cast<int>(std::round(summary.frametimes.low_1pct_fps)))
                : L"--";
            COLORREF low_1_color = (summary.frametimes.low_1pct_fps > 0.0) ? COLOR_TEXT_BRIGHT : COLOR_TEXT_MUTED;

            // Architectural note: The static thresholds below (low_01pct_fps < 30/< 60,
            // net_stall_ms > 100/> 500, worst_stutter_ms > 50/> 150) are aggregate-level session
            // summary display heuristics. They operate intentionally outside the per-trigger
            // perceptual severity model (classify_severity).
            std::wstring low_01_str;
            COLORREF low_01_color;
            if (summary.frametimes.low_01pct_fps <= 0.0) {
                low_01_str = L"--";
                low_01_color = COLOR_TEXT_MUTED;
            } else {
                low_01_str = std::to_wstring(static_cast<int>(std::round(summary.frametimes.low_01pct_fps)));
                if (summary.frametimes.low_01pct_fps < 30.0) {
                    low_01_color = COLOR_ACCENT_DANGER;
                } else if (summary.frametimes.low_01pct_fps < 60.0) {
                    low_01_color = COLOR_ACCENT_AMB;
                } else {
                    low_01_color = COLOR_TEXT_BRIGHT;
                }
            }

            std::wstring stall_str;
            COLORREF stall_color;
            if (!has_data) {
                stall_str = L"--";
                stall_color = COLOR_TEXT_MUTED;
            } else {
                const double safe_stall_ms = std::isfinite(summary.net_stall_ms) ? std::clamp(summary.net_stall_ms, 0.0, 1e9) : 0.0;
                wchar_t stall_buf[64]{};
                wfmt(stall_buf, L"%.1f ms", safe_stall_ms);
                stall_str = stall_buf;
                if (summary.net_stall_ms > 500.0) {
                    stall_color = COLOR_ACCENT_DANGER;
                } else if (summary.net_stall_ms > 100.0) {
                    stall_color = COLOR_ACCENT_AMB;
                } else {
                    stall_color = COLOR_TEXT_BRIGHT;
                }
            }

            std::wstring worst_str;
            COLORREF worst_color;
            if (!has_data) {
                worst_str = L"--";
                worst_color = COLOR_TEXT_MUTED;
            } else if (summary.worst_stutter_ms > 0.0) {
                const double safe_worst_ms = std::isfinite(summary.worst_stutter_ms) ? std::clamp(summary.worst_stutter_ms, 0.0, 1e9) : 0.0;
                wchar_t worst_buf[64]{};
                wfmt(worst_buf, L"%.1f ms", safe_worst_ms);
                worst_str = worst_buf;
                if (summary.worst_stutter_ms > 150.0) {
                    worst_color = COLOR_ACCENT_DANGER;
                } else if (summary.worst_stutter_ms > 50.0) {
                    worst_color = COLOR_ACCENT_AMB;
                } else {
                    worst_color = COLOR_TEXT_BRIGHT;
                }
            } else {
                worst_str = std::wstring(i18n::tr(i18n::StrId::None));
                worst_color = COLOR_TEXT_LABEL;
            }

            std::wstring minor_str;
            COLORREF minor_color;
            if (!has_data) {
                minor_str = L"--";
                minor_color = COLOR_TEXT_MUTED;
            } else {
                minor_str = std::to_wstring(summary.minor_stutters);
                minor_color = (summary.minor_stutters > 0) ? COLOR_TEXT_BRIGHT : COLOR_TEXT_MUTED;
            }

            MetricCardData cards[6] = {
                { std::wstring(i18n::tr(i18n::StrId::BenchKpiAvgFps)), avg_fps_str, avg_color },
                { std::wstring(i18n::tr(i18n::StrId::BenchKpi1PctLow)), low_1_str, low_1_color },
                { std::wstring(i18n::tr(i18n::StrId::BenchKpi01PctLow)), low_01_str, low_01_color },
                { std::wstring(i18n::tr(i18n::StrId::BenchKpiTotalStall)), stall_str, stall_color },
                { std::wstring(i18n::tr(i18n::StrId::BenchKpiWorstStutter)), worst_str, worst_color },
                { std::wstring(i18n::tr(i18n::StrId::BenchKpiMinorFiltered)), minor_str, minor_color }
            };

            RECT strip_rc = { margin, grid_y, width - margin, grid_y + grid_h };
            draw_rounded_card(mem_dc, strip_rc, COLOR_CARD_BG, COLOR_CARD_BORDER, scale(6));

            HPEN pen_kpi_div = CreatePen(PS_SOLID, 1, COLOR_CARD_DIVIDER);
            HGDIOBJ old_kpi_pen = SelectObject(mem_dc, pen_kpi_div);
            for (int i = 1; i < num_cards; ++i) {
                int dx = margin + i * col_w;
                MoveToEx(mem_dc, dx, grid_y + scale(12), nullptr);
                LineTo(mem_dc, dx, grid_y + grid_h - scale(12));
            }
            SelectObject(mem_dc, old_kpi_pen);
            DeleteObject(pen_kpi_div);

            for (int i = 0; i < num_cards; ++i) {
                int cx = margin + i * col_w;
                int cw = (i + 1 == num_cards) ? (width - margin - cx) : col_w;
                int pad_l = scale(14);
                int pad_r = scale(10);

                SelectObject(mem_dc, state->font_small);
                SetTextColor(mem_dc, COLOR_TEXT_MUTED);
                RECT lbl_rc = { cx + pad_l, grid_y + scale(9), cx + cw - pad_r, grid_y + scale(25) };
                DrawTextW(mem_dc, cards[i].label.c_str(), -1, &lbl_rc, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);

                SelectObject(mem_dc, state->font_metric_val);
                SetTextColor(mem_dc, cards[i].val_color);
                RECT val_rc = { cx + pad_l, grid_y + scale(26), cx + cw - pad_r, grid_y + grid_h - scale(8) };
                DrawTextW(mem_dc, cards[i].value.c_str(), -1, &val_rc, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
            }

            // 3. Presentation Cadence Card (2-column key-value grid)
            int cadence_y = grid_y + grid_h + scale(12);
            int cadence_h = scale(104);
            RECT cadence_rc = { margin, cadence_y, width - margin, cadence_y + cadence_h };
            draw_rounded_card(mem_dc, cadence_rc, COLOR_CARD_BG, COLOR_CARD_BORDER, scale(6));

            SelectObject(mem_dc, state->font_bold);
            SetTextColor(mem_dc, RGB(241, 245, 249));
            RECT cad_title_rc = { cadence_rc.left + scale(16), cadence_rc.top + scale(10), cadence_rc.right - scale(16), cadence_rc.top + scale(28) };
            DrawTextW(mem_dc, i18n::tr(i18n::StrId::BenchCadenceTitle).data(), -1, &cad_title_rc, DT_LEFT | DT_VCENTER | DT_SINGLELINE);

            if (summary.total_frames == 0 && !is_capturing) {
                // Intentionally covers both never-started and zero-frame sessions
                SelectObject(mem_dc, state->font_regular);
                SetTextColor(mem_dc, RGB(148, 163, 184));
                RECT msg_rc = { cadence_rc.left + scale(16), cadence_rc.top + scale(36), cadence_rc.right - scale(16), cadence_rc.top + scale(62) };
                DrawTextW(mem_dc, i18n::tr(i18n::StrId::BenchCadenceNoTarget).data(), -1, &msg_rc, DT_LEFT | DT_VCENTER | DT_SINGLELINE);
            } else if (mode == CaptureMode::WAITING_FOR_PROCESS) {
                SelectObject(mem_dc, state->font_regular);
                SetTextColor(mem_dc, RGB(148, 163, 184));
                RECT msg_rc = { cadence_rc.left + scale(16), cadence_rc.top + scale(36), cadence_rc.right - scale(16), cadence_rc.top + scale(62) };
                DrawTextW(mem_dc, i18n::tr(i18n::StrId::BenchCadenceWaitingTarget).data(), -1, &msg_rc, DT_LEFT | DT_VCENTER | DT_SINGLELINE);
            } else if (mode == CaptureMode::MONITOR_ALL) {
                SelectObject(mem_dc, state->font_regular);
                SetTextColor(mem_dc, RGB(148, 163, 184));
                RECT msg_rc = { cadence_rc.left + scale(16), cadence_rc.top + scale(36), cadence_rc.right - scale(16), cadence_rc.top + scale(62) };
                DrawTextW(mem_dc, i18n::tr(i18n::StrId::BenchCadenceMonitorAll).data(), -1, &msg_rc, DT_LEFT | DT_VCENTER | DT_SINGLELINE);
            } else if (summary.binding_floor_source == BindingFloorSource::NONE && summary.total_frames == 0) {
                SelectObject(mem_dc, state->font_regular);
                SetTextColor(mem_dc, RGB(148, 163, 184));
                RECT msg_rc = { cadence_rc.left + scale(16), cadence_rc.top + scale(36), cadence_rc.right - scale(16), cadence_rc.top + scale(62) };
                DrawTextW(mem_dc, i18n::tr(i18n::StrId::BenchCadenceWaiting).data(), -1, &msg_rc, DT_LEFT | DT_VCENTER | DT_SINGLELINE);
            } else {
                std::wstring profile_name;
                switch (summary.pacing_profile) {
                    case PacingProfile::AUTO_ADAPTIVE: profile_name = std::wstring(i18n::tr(i18n::StrId::BenchProfAutoAdaptive)); break;
                    case PacingProfile::HIGH_REFRESH:  profile_name = std::wstring(i18n::tr(i18n::StrId::BenchProfHighRefresh)); break;
                    case PacingProfile::CONSERVATIVE:  profile_name = std::wstring(i18n::tr(i18n::StrId::BenchProfConservative)); break;
                    case PacingProfile::CUSTOM:        profile_name = std::wstring(i18n::tr(i18n::StrId::BenchProfCustom)); break;
                    default:                           profile_name = std::wstring(i18n::tr(i18n::StrId::BenchProfAutoAdaptive)); break;
                }

                std::wstring baseline_str;
                std::wstring dyn_trig_str;
                std::wstring bind_floor_str;

                if (summary.binding_floor_source == BindingFloorSource::NONE) {
                    const std::wstring warmup_str(i18n::tr(i18n::StrId::BenchCadencePendingWarmup));
                    baseline_str = warmup_str;
                    dyn_trig_str = warmup_str;
                    bind_floor_str = warmup_str;
                } else {
                    const double safe_base = std::isfinite(summary.rolling_baseline_ms) ? std::clamp(summary.rolling_baseline_ms, 0.0, 1e6) : 0.0;
                    const double safe_dyn  = std::isfinite(summary.estimated_dynamic_floor_ms) ? std::clamp(summary.estimated_dynamic_floor_ms, 0.0, 1e6) : 0.0;
                    const double safe_bind = std::isfinite(summary.estimated_binding_floor_ms) ? std::clamp(summary.estimated_binding_floor_ms, 0.0, 1e6) : 0.0;
                    wchar_t b_buf[128]{};
                    wfmt(b_buf, L"%.1f ms", safe_base);
                    baseline_str = b_buf;

                    wchar_t d_buf[128]{};
                    if (safe_base > 0.0) {
                        double ratio = std::clamp(safe_dyn / safe_base, 0.0, 1e6);
                        wfmt(d_buf, L"\u2265 %.1f ms (%.2f\u00D7)", safe_dyn, ratio);
                    } else {
                        wfmt(d_buf, L"\u2265 %.1f ms", safe_dyn);
                    }
                    dyn_trig_str = d_buf;

                    wchar_t bf_buf[128]{};
                    const auto bind_src_lbl = i18n::tr(
                        summary.binding_floor_source == BindingFloorSource::DYNAMIC
                            ? i18n::StrId::BenchCadenceDynamic
                            : i18n::StrId::BenchCadenceStatic);
                    wfmt(bf_buf, L"\u2265 %.1f ms (%s)", safe_bind, bind_src_lbl.data());
                    bind_floor_str = bf_buf;
                }

                const double safe_static = std::isfinite(summary.static_floor_ms) ? std::clamp(summary.static_floor_ms, 0.0, 1e6) : 0.0;
                double base_thresh = invert_effective_static_threshold(safe_static);
                wchar_t sf_a[32]{}, sf_b[32]{};
                wfmt(sf_a, L"%.1f", safe_static);
                wfmt(sf_b, L"%.1f", base_thresh);
                std::wstring static_thresh_str = i18n::tr_fmt(i18n::StrId::BenchCadenceMarginFmt, { sf_a, sf_b });

                const int pad_x = scale(16);
                const int col_gap = scale(24);
                const int inner_w = (cadence_rc.right - cadence_rc.left) - 2 * pad_x;
                const int col_w_cad = (inner_w - col_gap) / 2;
                const int left_x = cadence_rc.left + pad_x;
                const int right_x = left_x + col_w_cad + col_gap;
                const int lbl_w_left = scale(118);
                const int lbl_w_right = scale(108);
                const int row_h_cad = scale(20);
                const int r1_y = cadence_rc.top + scale(33);
                const int r2_y = cadence_rc.top + scale(55);
                const int r3_y = cadence_rc.top + scale(77);

                auto draw_kv = [&](int x, int y, int lbl_w, int total_w, const wchar_t* label, const std::wstring& val) {
                    SelectObject(mem_dc, state->font_regular);
                    SetTextColor(mem_dc, COLOR_TEXT_MUTED);
                    RECT rc_l = { x, y, x + lbl_w, y + row_h_cad };
                    DrawTextW(mem_dc, label, -1, &rc_l, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);

                    SelectObject(mem_dc, state->font_bold);
                    SetTextColor(mem_dc, COLOR_TEXT_BRIGHT);
                    RECT rc_v = { x + lbl_w + scale(6), y, x + total_w, y + row_h_cad };
                    DrawTextW(mem_dc, val.c_str(), -1, &rc_v, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
                };

                draw_kv(left_x,  r1_y, lbl_w_left,  col_w_cad, i18n::tr(i18n::StrId::BenchCadenceBaseline).data(),     baseline_str);
                draw_kv(left_x,  r2_y, lbl_w_left,  col_w_cad, i18n::tr(i18n::StrId::BenchCadenceDynTrigger).data(),   dyn_trig_str);
                draw_kv(left_x,  r3_y, lbl_w_left,  col_w_cad, i18n::tr(i18n::StrId::BenchCadenceStaticThresh).data(), static_thresh_str);

                draw_kv(right_x, r1_y, lbl_w_right, col_w_cad, i18n::tr(i18n::StrId::BenchCadenceActiveProfile).data(), profile_name);
                draw_kv(right_x, r2_y, lbl_w_right, col_w_cad, i18n::tr(i18n::StrId::BenchCadenceBindingFloor).data(),  bind_floor_str);
                if (summary.unfocused_frames_excluded > 0) {
                    std::wstring unf_str = i18n::tr_fmt(i18n::StrId::BenchCadenceFramesFmt, { std::to_wstring(summary.unfocused_frames_excluded) });
                    draw_kv(right_x, r3_y, lbl_w_right, col_w_cad, i18n::tr(i18n::StrId::BenchCadenceUnfocusedSkip).data(), unf_str);
                }
            }

            // 4. Culprit Attribution Card (Top 5 + Other)
            int table_y = cadence_y + cadence_h + scale(12);
            int btn_h = scale(34); // Standard 34px dialog action button height matching Settings dialog
            int table_h = std::max(0, height - margin - btn_h - scale(12) - table_y);
            RECT table_rc = { margin, table_y, width - margin, table_y + table_h };
            if (table_h > 0) {
                draw_rounded_card(mem_dc, table_rc, RGB(28, 33, 44), RGB(40, 48, 66), scale(6));
            }

            if (table_h >= scale(64)) {
                int saved_dc = SaveDC(mem_dc);
                IntersectClipRect(mem_dc, table_rc.left, table_rc.top, table_rc.right, table_rc.bottom);

                // Table Title
                SelectObject(mem_dc, state->font_bold);
                SetTextColor(mem_dc, RGB(241, 245, 249));
                const std::wstring_view tbl_title_sv = i18n::tr(i18n::StrId::BenchTopHypotheses);
                RECT tbl_title_rc = { table_rc.left + scale(16), table_rc.top + scale(12), table_rc.right - scale(16), table_rc.top + scale(32) };
                DrawTextW(mem_dc, tbl_title_sv.data(), static_cast<int>(tbl_title_sv.size()), &tbl_title_rc, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);

                if (summary.judder_episodes > 0 || summary.periodic_trend.detected) {
                    RECT title_meas = tbl_title_rc;
                    DrawTextW(mem_dc, tbl_title_sv.data(), static_cast<int>(tbl_title_sv.size()), &title_meas, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX | DT_CALCRECT);

                    wchar_t span_buf[32]{}, worst_buf[32]{}, intv_buf[32]{}, jit_buf[32]{};
                    wfmt(span_buf, L"%.1f", summary.judder_total_span_ms);
                    wfmt(worst_buf, L"%.1f", summary.worst_judder_span_ms);
                    wfmt(intv_buf, L"%.1f", summary.periodic_trend.interval_sec);
                    wfmt(jit_buf, L"%.1f", summary.periodic_trend.jitter_sec);

                    std::wstring meta_str;
                    if (summary.judder_episodes > 0 && summary.periodic_trend.detected) {
                        meta_str = i18n::tr_fmt(i18n::StrId::BenchMetaJudderPeriodicFmt, {
                            std::to_wstring(summary.judder_episodes),
                            span_buf,
                            std::to_wstring(summary.periodic_trend.matched_count),
                            std::to_wstring(summary.periodic_trend.total_count),
                            intv_buf,
                            jit_buf
                        });
                    } else if (summary.judder_episodes > 0) {
                        meta_str = i18n::tr_fmt(i18n::StrId::BenchMetaJudderFmt, {
                            std::to_wstring(summary.judder_episodes),
                            span_buf,
                            worst_buf
                        });
                    } else {
                        meta_str = i18n::tr_fmt(i18n::StrId::BenchMetaPeriodicFmt, {
                            std::to_wstring(summary.periodic_trend.matched_count),
                            std::to_wstring(summary.periodic_trend.total_count),
                            intv_buf,
                            jit_buf
                        });
                    }
                    RECT tbl_meta_rc = tbl_title_rc;
                    tbl_meta_rc.left = (std::min)(tbl_title_rc.right, tbl_title_rc.left + (title_meas.right - title_meas.left) + scale(12));
                    SelectObject(mem_dc, state->font_small);
                    SetTextColor(mem_dc, RGB(148, 163, 184));
                    DrawTextW(mem_dc, meta_str.c_str(), -1, &tbl_meta_rc, DT_RIGHT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS | DT_NOPREFIX);
                }

                const TableColumn columns[] = {
                    { i18n::tr(i18n::StrId::BenchColHypothesis).data(), 0,          ColumnAlign::Left   }, // Dynamically auto-stretched
                    { i18n::tr(i18n::StrId::BenchColTopDriver).data(),  scale(175), ColumnAlign::Left   },
                    { i18n::tr(i18n::StrId::BenchColCount).data(),      scale(70),  ColumnAlign::Center },
                    { i18n::tr(i18n::StrId::BenchColTotalStall).data(), scale(105), ColumnAlign::Right  },
                    { i18n::tr(i18n::StrId::BenchColStallPct).data(),   scale(112), ColumnAlign::Right  },
                };

                std::vector<std::vector<RowCell>> rows;
                rows.reserve(summary.culprits.size());
                for (const auto& c : summary.culprits) {
                    wchar_t stl_buf[64]{};
                    wchar_t pct_buf[64]{};
                    wfmt(stl_buf, L"%.1f ms", c.total_stall_ms);
                    wfmt(pct_buf, L"%.1f%%", c.stall_pct);
                    const std::wstring_view hyp_loc = i18n::tr_display_hypothesis(c.hypothesis);
                    std::wstring hyp_text = !hyp_loc.empty()
                        ? std::wstring(hyp_loc)
                        : utf8_to_wide(display::hypothesis_display(c.hypothesis));
                    rows.push_back({
                        { std::move(hyp_text) },
                        { c.top_driver_module.empty() ? L"-" : utf8_to_wide(c.top_driver_module) },
                        { std::to_wstring(c.count) },
                        { stl_buf },
                        { pct_buf, RGB(226, 232, 240), c.stall_pct },
                    });
                }

                const wchar_t* empty_msg = !has_data
                    ? i18n::tr(i18n::StrId::BenchEmptyNoTelemetry).data()
                    : i18n::tr(i18n::StrId::BenchEmptySmooth).data();

                HBRUSH br_alt = CreateSolidBrush(COLOR_TABLE_ROW_ALT);
                HPEN   pen_dv = CreatePen(PS_SOLID, 1, RGB(40, 48, 66));

                draw_table(mem_dc, table_rc, dpi, columns, 5, rows,
                           state->font_small, state->font_regular,
                           br_alt, pen_dv, empty_msg);

                DeleteObject(br_alt);
                DeleteObject(pen_dv);
                RestoreDC(mem_dc, saved_dc);
            }

            // Footer vertical divider between Export JSON and Reset
            {
                const int div_x = margin + scale(130) + scale(10) + scale(120) + scale(12);
                const int btn_y = std::max(0, height - margin - btn_h);
                HPEN pen_ftr = CreatePen(PS_SOLID, 1, COLOR_CARD_BORDER);
                HGDIOBJ old_ftr_pen = SelectObject(mem_dc, pen_ftr);
                MoveToEx(mem_dc, div_x, btn_y + scale(7), nullptr);
                LineTo(mem_dc, div_x, btn_y + btn_h - scale(7));
                SelectObject(mem_dc, old_ftr_pen);
                DeleteObject(pen_ftr);
            }

            // Blit buffer to screen
            if (old_mem_font) {
                SelectObject(mem_dc, old_mem_font);
            }
            mem_dc.blit();
            EndPaint(hwnd, &ps);
            return 0;
        }

        case WM_DESTROY: {
            HWND hParent = GetWindow(hwnd, GW_OWNER);
            if (hParent && IsWindow(hParent) && !IsWindowEnabled(hParent)) {
                EnableWindow(hParent, TRUE);
                SetForegroundWindow(hParent);
                SetFocus(hParent);
            }
            return 0;
        }

        case WM_NCDESTROY: {
            KillTimer(hwnd, IDT_BENCH_REFRESH);
            if (state) {
                if (state->font_title) DeleteObject(state->font_title);
                if (state->font_metric_val) DeleteObject(state->font_metric_val);
                if (state->font_regular) DeleteObject(state->font_regular);
                if (state->font_bold) DeleteObject(state->font_bold);
                if (state->font_small) DeleteObject(state->font_small);
                delete state;
                SetWindowLongPtrW(hwnd, GWLP_USERDATA, 0);
            }
            return 0;
        }

        default:
            return DefWindowProcW(hwnd, uMsg, wParam, lParam);
    }
    return 0;
}

void ShowBenchmarkView(
    HWND parent_hwnd,
    std::shared_ptr<SessionBenchmark> benchmark,
    bool redact,
    std::function<bool()> is_capturing_fn,
    std::function<void()> on_reset_fn
) {
    if (!benchmark) return;

    bool expected = false;
    if (!s_benchmark_dialog_open.compare_exchange_strong(expected, true)) {
        // Already open: do not allow second dialog
        return;
    }
    struct DialogOpenGuard {
        ~DialogOpenGuard() noexcept {
            s_benchmark_dialog_open.store(false, std::memory_order_release);
        }
    } dialog_open_guard;

    HINSTANCE hInstance = parent_hwnd ? (HINSTANCE)GetWindowLongPtrW(parent_hwnd, GWLP_HINSTANCE) : GetModuleHandleW(NULL);

    static bool s_class_registered = false;
    register_window_class_once(s_class_registered, L"StuttometerBenchmarkWindowClass", BenchmarkWindowProc, hInstance);

    const DWORD dwStyle = WS_POPUP | WS_CAPTION | WS_SYSMENU | WS_CLIPCHILDREN | WS_CLIPSIBLINGS;
    const DWORD dwExStyle = WS_EX_DLGMODALFRAME;
    const RECT rc = compute_centered_dialog_rect(parent_hwnd, 840, 582, dwStyle, dwExStyle);

    BenchmarkInitParams params{ benchmark, redact, is_capturing_fn, on_reset_fn };

    HWND hDlg = CreateWindowExW(
        dwExStyle,
        L"StuttometerBenchmarkWindowClass",
        i18n::tr(i18n::StrId::BtnBenchmark).data(),
        dwStyle,
        rc.left, rc.top,
        rc.right - rc.left, rc.bottom - rc.top,
        parent_hwnd, NULL, hInstance, &params
    );

    if (!hDlg) {
        return;
    }

    const auto quit_code = run_modal_message_loop(hDlg, parent_hwnd);

    if (quit_code.has_value()) {
        PostQuitMessage(*quit_code);
    }
}

} // namespace stuttometer::gui
