#include "gui_language.hpp"
#include "dark_controls.hpp"
#include "theme.hpp"
#include "gui_state.hpp"
#include "gui_helpers.hpp"

#include <algorithm>
#include <string>
#include <vector>

namespace stuttometer::gui {

namespace {

[[nodiscard]] int scale_hwnd_px(HWND hwnd, int px) noexcept {
    UINT dpi = hwnd ? GetDpiForWindow(hwnd) : 0;
    if (dpi == 0) dpi = g_current_dpi ? g_current_dpi : 96;
    return scale_px(px, dpi);
}

[[nodiscard]] HFONT resolve_control_font(HWND hwnd, HFONT fallback) noexcept {
    HFONT f = hwnd ? reinterpret_cast<HFONT>(SendMessageW(hwnd, WM_GETFONT, 0, 0)) : nullptr;
    return f ? f : fallback;
}

} // namespace

void apply_combo_popup_border(HWND h_combo, COLORREF color) {
    if (!h_combo) return;
    COMBOBOXINFO cbi = { sizeof(COMBOBOXINFO) };
    if (!GetComboBoxInfo(h_combo, &cbi)) return;
    if (!cbi.hwndList || !IsWindow(cbi.hwndList)) return;

    // Win11: DWMWA_BORDER_COLOR overrides the accent-colored popup border.
    // On Win10 this returns E_INVALIDARG and is a harmless no-op.
    DwmSetWindowAttribute(
        cbi.hwndList,
        DWMWA_BORDER_COLOR,
        &color,
        sizeof(color)
    );

    // Prevent Win32 ComboLBox from opening scrolled past index 0 on short dropdowns
    // when CB_SETCURSEL ran before the popup listbox was sized.
    const LRESULT item_count = SendMessageW(h_combo, CB_GETCOUNT, 0, 0);
    if (item_count > 0 && item_count <= 8) {
        SendMessageW(h_combo, CB_SETTOPINDEX, 0, 0);
    }
}

int measure_edit_font_height(HWND hwnd, HFONT hFont) noexcept {
    if (!hFont) {
        hFont = reinterpret_cast<HFONT>(SendMessageW(hwnd, WM_GETFONT, 0, 0));
    }

    int font_h = scale_hwnd_px(hwnd, 14);
    if (hFont) {
        HDC hdc = GetDC(hwnd);
        if (hdc) {
            HFONT old = reinterpret_cast<HFONT>(SelectObject(hdc, hFont));
            TEXTMETRICW tm{};
            if (GetTextMetricsW(hdc, &tm)) {
                font_h = tm.tmHeight + tm.tmExternalLeading;
            }
            SelectObject(hdc, old);
            ReleaseDC(hwnd, hdc);
        }
    }
    return font_h;
}

LRESULT calc_edit_nc_size(HWND hwnd, WPARAM wParam, LPARAM lParam) noexcept {
    if (!wParam) return 0;
    auto* p = reinterpret_cast<LPNCCALCSIZE_PARAMS>(lParam);
    const int w = p->rgrc[0].right - p->rgrc[0].left;
    const int h = p->rgrc[0].bottom - p->rgrc[0].top;
    if (w > 0) {
        const int horz_pad = scale_hwnd_px(hwnd, 4);
        if (w > 2 * horz_pad) {
            p->rgrc[0].left += horz_pad;
            p->rgrc[0].right -= horz_pad;
        }
    }
    if (h > 0) {
        const int font_h = measure_edit_font_height(hwnd);
        if (h > font_h) {
            const int top_pad = (h - font_h) / 2;
            const int bot_pad = h - font_h - top_pad;
            p->rgrc[0].top += top_pad;
            p->rgrc[0].bottom -= bot_pad;
        }
    }
    return 0;
}

void paint_edit_nc_frame(HWND hwnd) noexcept {
    HDC hdc = GetWindowDC(hwnd);
    if (!hdc) return;

    RECT rc_win;
    GetWindowRect(hwnd, &rc_win);
    RECT rc = { 0, 0, rc_win.right - rc_win.left, rc_win.bottom - rc_win.top };

    POINT pt_client = { 0, 0 };
    ClientToScreen(hwnd, &pt_client);
    RECT rc_client;
    GetClientRect(hwnd, &rc_client);
    int cl_left = pt_client.x - rc_win.left;
    int cl_top = pt_client.y - rc_win.top;
    int cl_right = cl_left + (rc_client.right - rc_client.left);
    int cl_bottom = cl_top + (rc_client.bottom - rc_client.top);

    const int radius = scale_hwnd_px(hwnd, 6);

    // Fill the non-client padding area between the rounded border and the client area with input background
    ExcludeClipRect(hdc, cl_left, cl_top, cl_right, cl_bottom);
    FillRect(hdc, &rc, g_theme.br_input);
    SelectClipRgn(hdc, NULL);

    // Mask and fill only the 4 outer corner regions outside the rounded border
    // with the parent surface brush, preventing any rectangular inner-border artifact.
    HBRUSH corner_bg = GetPropW(hwnd, L"OnHeader") ? g_theme.br_header : g_theme.br_card;
    HRGN hrgn_total = CreateRectRgn(rc.left, rc.top, rc.right, rc.bottom);
    HRGN hrgn_round = CreateRoundRectRgn(rc.left, rc.top, rc.right + 1, rc.bottom + 1, radius, radius);
    HRGN hrgn_corners = CreateRectRgn(0, 0, 0, 0);
    if (hrgn_total && hrgn_round && hrgn_corners) {
        CombineRgn(hrgn_corners, hrgn_total, hrgn_round, RGN_DIFF);
        FillRgn(hdc, hrgn_corners, corner_bg);
    }
    if (hrgn_corners) DeleteObject(hrgn_corners);
    if (hrgn_round) DeleteObject(hrgn_round);
    if (hrgn_total) DeleteObject(hrgn_total);

    HPEN pen = IsWindowEnabled(hwnd) ? g_theme.pen_input_border : g_theme.pen_card_border;
    HGDIOBJ old_pen = SelectObject(hdc, pen);
    HGDIOBJ old_br = SelectObject(hdc, GetStockObject(NULL_BRUSH));
    RoundRect(hdc, rc.left, rc.top, rc.right, rc.bottom, radius, radius);
    SelectObject(hdc, old_br);
    SelectObject(hdc, old_pen);
    ReleaseDC(hwnd, hdc);
}

void paint_edit_border(HWND hwnd) noexcept {
    HDC hdc = GetWindowDC(hwnd);
    if (!hdc) return;

    RECT rc_win;
    GetWindowRect(hwnd, &rc_win);
    RECT rc = { 0, 0, rc_win.right - rc_win.left, rc_win.bottom - rc_win.top };
    const int radius = scale_hwnd_px(hwnd, 6);
    HPEN pen = IsWindowEnabled(hwnd) ? g_theme.pen_input_border : g_theme.pen_card_border;
    HGDIOBJ old_pen = SelectObject(hdc, pen);
    HGDIOBJ old_br = SelectObject(hdc, GetStockObject(NULL_BRUSH));
    RoundRect(hdc, rc.left, rc.top, rc.right, rc.bottom, radius, radius);
    SelectObject(hdc, old_br);
    SelectObject(hdc, old_pen);
    ReleaseDC(hwnd, hdc);
}

void apply_edit_centered_padding(HWND hwnd, HFONT hFont) {
    RECT rc_client;
    GetClientRect(hwnd, &rc_client);
    const int box_h = rc_client.bottom - rc_client.top;
    const int box_w = rc_client.right - rc_client.left;
    if (box_h <= 0 || box_w <= scale_hwnd_px(hwnd, 4)) return;

    const int font_h = measure_edit_font_height(hwnd, hFont);

    LONG style = GetWindowLongW(hwnd, GWL_STYLE);
    if (style & ES_MULTILINE) {
        const int top_pad = (box_h > font_h) ? ((box_h - font_h) / 2) : scale_hwnd_px(hwnd, 2);
        const int horz_pad = scale_hwnd_px(hwnd, 2);
        RECT rc = { horz_pad, top_pad, rc_client.right - horz_pad, rc_client.bottom };
        SendMessageW(hwnd, EM_SETRECTNP, 0, reinterpret_cast<LPARAM>(&rc));
    } else {
        SetWindowPos(hwnd, NULL, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED);
    }
}

LRESULT CALLBACK EditCenteredSubclassProc(HWND hwnd, UINT uMsg, WPARAM wParam, LPARAM lParam, UINT_PTR uIdSubclass, DWORD_PTR /*dwRefData*/) {
    switch (uMsg) {
        case WM_NCDESTROY:
            RemovePropW(hwnd, L"OnCard");
            RemovePropW(hwnd, L"OnHeader");
            RemoveWindowSubclass(hwnd, EditCenteredSubclassProc, uIdSubclass);
            break;

        case WM_NCCALCSIZE: {
            LONG style = GetWindowLongW(hwnd, GWL_STYLE);
            if (!(style & ES_MULTILINE) && wParam) {
                return calc_edit_nc_size(hwnd, wParam, lParam);
            }
            break;
        }

        case WM_NCHITTEST: {
            if (!(GetWindowLongW(hwnd, GWL_STYLE) & ES_MULTILINE)) {
                return HTCLIENT;
            }
            break;
        }

        case WM_NCPAINT: {
            LONG style = GetWindowLongW(hwnd, GWL_STYLE);
            if (!(style & ES_MULTILINE)) {
                paint_edit_nc_frame(hwnd);
                return 0;
            }
            break;
        }

        case WM_ERASEBKGND: {
            HDC hdc = reinterpret_cast<HDC>(wParam);
            RECT rc;
            GetClientRect(hwnd, &rc);
            FillRect(hdc, &rc, g_theme.br_input);
            return 1;
        }

        case WM_SETFONT:
        case WM_SIZE: {
            LRESULT res = DefSubclassProc(hwnd, uMsg, wParam, lParam);
            HFONT hFont = (uMsg == WM_SETFONT) ? reinterpret_cast<HFONT>(wParam) : nullptr;
            apply_edit_centered_padding(hwnd, hFont);
            return res;
        }

        case WM_CHAR: {
            if (wParam == VK_RETURN || wParam == VK_ESCAPE) {
                SetFocus(GetParent(hwnd));
                return 0;
            }
            break;
        }

        case WM_KILLFOCUS: {
            SendMessageW(hwnd, EM_SETSEL, static_cast<WPARAM>(-1), 0);
            break;
        }

        case WM_PAINT: {
            LRESULT res = DefSubclassProc(hwnd, uMsg, wParam, lParam);
            paint_edit_border(hwnd);
            return res;
        }
    }
    return DefSubclassProc(hwnd, uMsg, wParam, lParam);
}

LRESULT CALLBACK ReportInspectorSubclassProc(HWND hwnd, UINT uMsg, WPARAM wParam, LPARAM lParam, UINT_PTR uIdSubclass, DWORD_PTR /*dwRefData*/) {
    switch (uMsg) {
        case WM_NCDESTROY:
            RemoveWindowSubclass(hwnd, ReportInspectorSubclassProc, uIdSubclass);
            break;
        case WM_SETFOCUS: {
            LRESULT res = DefSubclassProc(hwnd, uMsg, wParam, lParam);
            HideCaret(hwnd);
            return res;
        }
        case WM_LBUTTONDOWN:
        case WM_LBUTTONDBLCLK:
        case WM_RBUTTONDOWN: {
            LRESULT res = DefSubclassProc(hwnd, uMsg, wParam, lParam);
            HideCaret(hwnd);
            return res;
        }
    }
    return DefSubclassProc(hwnd, uMsg, wParam, lParam);
}

LRESULT CALLBACK DarkButtonSubclassProc(HWND hwnd, UINT uMsg, WPARAM wParam, LPARAM lParam, UINT_PTR uIdSubclass, DWORD_PTR /*dwRefData*/) {
    switch (uMsg) {
        case WM_NCDESTROY:
            RemovePropW(hwnd, L"Hovered");
            RemovePropW(hwnd, L"BtnStyle");
            RemovePropW(hwnd, L"OnCard");
            RemovePropW(hwnd, L"OnHeader");
            RemoveWindowSubclass(hwnd, DarkButtonSubclassProc, uIdSubclass);
            break;
        case WM_MOUSEMOVE: {
            bool is_hovered = GetPropW(hwnd, L"Hovered") != nullptr;
            if (!is_hovered) {
                SetPropW(hwnd, L"Hovered", (HANDLE)1);
                TRACKMOUSEEVENT tme{};
                tme.cbSize = sizeof(tme);
                tme.dwFlags = TME_LEAVE;
                tme.hwndTrack = hwnd;
                TrackMouseEvent(&tme);
                InvalidateRect(hwnd, NULL, FALSE);
            }
            break;
        }
        case WM_MOUSELEAVE: {
            RemovePropW(hwnd, L"Hovered");
            InvalidateRect(hwnd, NULL, FALSE);
            break;
        }
        case WM_ENABLE: {
            if (!wParam) {
                RemovePropW(hwnd, L"Hovered");
                InvalidateRect(hwnd, NULL, FALSE);
            }
            break;
        }
    }
    return DefSubclassProc(hwnd, uMsg, wParam, lParam);
}

LRESULT CALLBACK HeaderSubclassProc(HWND hwnd, UINT uMsg, WPARAM wParam, LPARAM lParam, UINT_PTR uIdSubclass, DWORD_PTR /*dwRefData*/) {
    switch (uMsg) {
        case WM_NCDESTROY:
            RemoveWindowSubclass(hwnd, HeaderSubclassProc, uIdSubclass);
            break;

        case WM_ERASEBKGND:
            return 1;

        case WM_PAINT: {
            PAINTSTRUCT ps;
            HDC hdc = BeginPaint(hwnd, &ps);

            RECT client_rc;
            GetClientRect(hwnd, &client_rc);

            FillRect(hdc, &client_rc, g_theme.br_list_hdr_bg);

            HPEN old_pen = (HPEN)SelectObject(hdc, g_theme.pen_list_hdr_border);
            MoveToEx(hdc, 0, client_rc.bottom - 1, NULL);
            LineTo(hdc, client_rc.right, client_rc.bottom - 1);

            SetBkMode(hdc, TRANSPARENT);
            SetTextColor(hdc, COLOR_TEXT_LABEL);
            HFONT old_font = (HFONT)SelectObject(hdc, g_font_ui_bold);

            int count = Header_GetItemCount(hwnd);
            for (int i = 0; i < count; ++i) {
                RECT item_rc;
                Header_GetItemRect(hwnd, i, &item_rc);

                if (i < count - 1) {
                    MoveToEx(hdc, item_rc.right - 1, item_rc.top + scale_dpi(4), NULL);
                    LineTo(hdc, item_rc.right - 1, item_rc.bottom - scale_dpi(4));
                }

                wchar_t text[128] = {0};
                HDITEMW hdi{};
                hdi.mask = HDI_TEXT | HDI_FORMAT;
                hdi.pszText = text;
                hdi.cchTextMax = 128;
                Header_GetItem(hwnd, i, &hdi);

                RECT text_rc = item_rc;
                text_rc.left += scale_dpi(8);
                text_rc.right -= scale_dpi(8);

                UINT uFormat = DT_LEFT;
                if (hdi.fmt & HDF_RIGHT) {
                    uFormat = DT_RIGHT;
                } else if (hdi.fmt & HDF_CENTER) {
                    uFormat = DT_CENTER;
                }
                DrawTextW(hdc, text, -1, &text_rc, uFormat | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS | DT_NOPREFIX);
            }

            SelectObject(hdc, old_font);
            SelectObject(hdc, old_pen);
            EndPaint(hwnd, &ps);
            return 0;
        }
    }
    return DefSubclassProc(hwnd, uMsg, wParam, lParam);
}

LRESULT CALLBACK ListViewSubclassProc(HWND hwnd, UINT uMsg, WPARAM wParam, LPARAM lParam, UINT_PTR uIdSubclass, DWORD_PTR /*dwRefData*/) {
    switch (uMsg) {
        case WM_NCDESTROY:
            RemoveWindowSubclass(hwnd, ListViewSubclassProc, uIdSubclass);
            break;

        case WM_ERASEBKGND:
            if (ListView_GetItemCount(hwnd) == 0) {
                return 1;
            }
            break;

        case WM_PAINT: {
            if (ListView_GetItemCount(hwnd) == 0) {
                PAINTSTRUCT ps;
                HDC hdc = BeginPaint(hwnd, &ps);
                if (hdc) {
                    RECT client_rc;
                    GetClientRect(hwnd, &client_rc);

                    HWND hHdr = ListView_GetHeader(hwnd);
                    if (hHdr) {
                        RECT hdr_rc;
                        GetWindowRect(hHdr, &hdr_rc);
                        client_rc.top += (hdr_rc.bottom - hdr_rc.top);
                    }

                    // Fill canvas below header to eliminate column divider grid lines when empty
                    FillRect(hdc, &client_rc, g_theme.br_list_bg);

                    SetBkMode(hdc, TRANSPARENT);

                    int center_y = client_rc.top + (client_rc.bottom - client_rc.top) / 2;

                    bool is_capturing = (g_current_session_state == GuiSessionState::RUNNING || 
                                         g_current_session_state == GuiSessionState::DEGRADED_USER_ONLY || 
                                         g_current_session_state == GuiSessionState::DEGRADED_KERNEL_ONLY);
                    bool is_starting = (g_current_session_state == GuiSessionState::STARTING);
                    bool is_stopping = (g_current_session_state == GuiSessionState::STOPPING);

                    std::wstring title_str;
                    std::wstring subtitle_str;

                    if (is_capturing) {
                        title_str = STUTTO_TEXT(L"Actively Monitoring for Stutters...", L"正在监测卡顿…");
                        subtitle_str = STUTTO_TEXT(L"Trace buffers recording. Stutter events and root-cause diagnoses will appear here when detected.", L"正在记录系统事件。检测到卡顿后，这里将显示事件和原因分析。");
                    } else if (is_starting) {
                        title_str = STUTTO_TEXT(L"Starting Trace Sessions...", L"正在启动跟踪…");
                        subtitle_str = STUTTO_TEXT(L"Initializing kernel and user ETW event providers...", L"正在初始化内核和用户模式 ETW 事件提供程序…");
                    } else if (is_stopping) {
                        title_str = STUTTO_TEXT(L"Stopping Trace Sessions...", L"正在停止跟踪…");
                        subtitle_str = STUTTO_TEXT(L"Flushing in-flight buffers and stopping trace sessions...", L"正在写出缓冲数据并停止跟踪…");
                    } else {
                        title_str = STUTTO_TEXT(L"No Stutter Events Detected", L"暂未检测到卡顿");
                        subtitle_str = STUTTO_TEXT(L"Click 'Start' or press ", L"点击“开始”或按 ") + format_hotkey_display(g_hotkey_mods, g_hotkey_vk) + STUTTO_TEXT(L" to monitor frame drops and ETW telemetry.", L" 监测掉帧和系统事件。");
                    }

                    // Watermark Title (centered vertically without decorative circle pip)
                    HFONT old_font = static_cast<HFONT>(SelectObject(hdc, g_font_ui_bold));
                    SetTextColor(hdc, COLOR_TEXT_LABEL);
                    RECT r_title = client_rc;
                    r_title.top = center_y - scale_dpi(20);
                    r_title.bottom = r_title.top + scale_dpi(20);
                    DrawTextW(hdc, title_str.c_str(), -1, &r_title, DT_CENTER | DT_SINGLELINE | DT_NOPREFIX);

                    // Watermark Subtitle (Enhanced Muted Contrast #94A3B8)
                    SelectObject(hdc, g_font_ui);
                    SetTextColor(hdc, COLOR_TEXT_MUTED);
                    RECT r_sub = client_rc;
                    r_sub.top = r_title.bottom + scale_dpi(4);
                    r_sub.bottom = r_sub.top + scale_dpi(20);
                    DrawTextW(hdc, subtitle_str.c_str(), -1, &r_sub, DT_CENTER | DT_SINGLELINE | DT_NOPREFIX);

                    SelectObject(hdc, old_font);
                    EndPaint(hwnd, &ps);
                }
                return 0;
            }
            return DefSubclassProc(hwnd, uMsg, wParam, lParam);
        }
    }
    return DefSubclassProc(hwnd, uMsg, wParam, lParam);
}

LRESULT CALLBACK DarkComboSubclassProc(HWND hwnd, UINT uMsg, WPARAM wParam, LPARAM lParam, UINT_PTR uIdSubclass, DWORD_PTR /*dwRefData*/) {
    switch (uMsg) {
        case WM_NCDESTROY:
            RemovePropW(hwnd, L"OnCard");
            RemovePropW(hwnd, L"OnHeader");
            RemoveWindowSubclass(hwnd, DarkComboSubclassProc, uIdSubclass);
            break;

        case WM_ERASEBKGND:
            return 1;

        case WM_NCPAINT:
            return 0;

        case CB_SETCURSEL:
        case WM_ENABLE:
        case WM_SETFOCUS:
        case WM_KILLFOCUS: {
            LRESULT res = DefSubclassProc(hwnd, uMsg, wParam, lParam);
            InvalidateRect(hwnd, NULL, TRUE);
            UpdateWindow(hwnd);
            return res;
        }

        case WM_PAINT: {
            PAINTSTRUCT ps;
            HDC hdc = BeginPaint(hwnd, &ps);
            if (!hdc) {
                EndPaint(hwnd, &ps);
                return 0;
            }

            RECT rc;
            GetClientRect(hwnd, &rc);

            // Pre-fill bounding rectangle with parent surface background to eliminate corner artifacts
            HBRUSH combo_bg = GetPropW(hwnd, L"OnHeader")
                ? g_theme.br_header
                : (GetPropW(hwnd, L"OnCard") ? g_theme.br_card : g_theme.br_bg);
            FillRect(hdc, &rc, combo_bg);

            HBRUSH old_br = (HBRUSH)SelectObject(hdc, g_theme.br_input);
            HPEN old_pen = (HPEN)SelectObject(hdc, g_theme.pen_input_border);

            const int radius = scale_hwnd_px(hwnd, 6);
            RoundRect(hdc, rc.left, rc.top, rc.right, rc.bottom, radius, radius);

            SelectObject(hdc, old_br);
            SelectObject(hdc, old_pen);

            std::wstring text;
            LRESULT cur_sel = SendMessageW(hwnd, CB_GETCURSEL, 0, 0);
            if (cur_sel != CB_ERR) {
                LRESULT len = SendMessageW(hwnd, CB_GETLBTEXTLEN, static_cast<WPARAM>(cur_sel), 0);
                if (len != CB_ERR && len > 0) {
                    std::vector<wchar_t> buf(static_cast<size_t>(len) + 1, L'\0');
                    if (SendMessageW(hwnd, CB_GETLBTEXT, static_cast<WPARAM>(cur_sel), reinterpret_cast<LPARAM>(buf.data())) != CB_ERR) {
                        text.assign(buf.data());
                    }
                }
            } else {
                int len = GetWindowTextLengthW(hwnd);
                if (len > 0) {
                    std::vector<wchar_t> buf(static_cast<size_t>(len) + 1, L'\0');
                    GetWindowTextW(hwnd, buf.data(), len + 1);
                    text.assign(buf.data());
                }
            }

            SetBkMode(hdc, TRANSPARENT);
            COLORREF text_col = IsWindowEnabled(hwnd) ? COLOR_TEXT_PRI : COLOR_TEXT_MUTED;
            SetTextColor(hdc, text_col);
            HFONT hFont = resolve_control_font(hwnd, g_font_ui);
            HFONT old_font = static_cast<HFONT>(SelectObject(hdc, hFont));

            RECT text_rc = rc;
            text_rc.left += scale_hwnd_px(hwnd, 8);
            text_rc.right -= scale_hwnd_px(hwnd, 24);
            DrawTextW(hdc, text.c_str(), -1, &text_rc, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS | DT_NOPREFIX);

            COLORREF arrow_col = IsWindowEnabled(hwnd) ? COLOR_TEXT_MUTED : COLOR_TEXT_DIM;
            const int cx = rc.right - scale_hwnd_px(hwnd, 14);
            const int cy = (rc.top + rc.bottom) / 2;
            const int half_w = scale_hwnd_px(hwnd, 4);
            const int half_h = scale_hwnd_px(hwnd, 2);
            const DWORD pen_w = static_cast<DWORD>((std::max)(1, scale_hwnd_px(hwnd, 2)));
            LOGBRUSH lb{ BS_SOLID, arrow_col, 0 };
            HPEN chev_pen = ExtCreatePen(PS_GEOMETRIC | PS_SOLID | PS_ENDCAP_ROUND | PS_JOIN_ROUND, pen_w, &lb, 0, nullptr);
            if (chev_pen) {
                HPEN old_chev_pen = static_cast<HPEN>(SelectObject(hdc, chev_pen));
                POINT pts[3] = {
                    { cx - half_w, cy - half_h },
                    { cx,          cy + half_h },
                    { cx + half_w, cy - half_h }
                };
                Polyline(hdc, pts, 3);
                SelectObject(hdc, old_chev_pen);
                DeleteObject(chev_pen);
            }

            SelectObject(hdc, old_font);
            EndPaint(hwnd, &ps);
            return 0;
        }
    }
    return DefSubclassProc(hwnd, uMsg, wParam, lParam);
}

void draw_custom_button(LPDRAWITEMSTRUCT pdis) {
    HDC hdc = pdis->hDC;
    RECT rc = pdis->rcItem;

    // Pre-fill bounding rectangle with parent container background to eliminate black corner edges.
    HBRUSH bg_parent = GetPropW(pdis->hwndItem, L"OnHeader") ? g_theme.br_header
                     : (GetPropW(pdis->hwndItem, L"OnCard") ? g_theme.br_card : g_theme.br_bg);
    FillRect(hdc, &rc, bg_parent);

    bool is_disabled = (pdis->itemState & ODS_DISABLED) != 0;
    bool is_pressed  = (pdis->itemState & ODS_SELECTED) != 0;
    bool is_hovered  = (GetPropW(pdis->hwndItem, L"Hovered") != nullptr) && !is_disabled;

    BtnStyle style = static_cast<BtnStyle>(reinterpret_cast<INT_PTR>(
        GetPropW(pdis->hwndItem, L"BtnStyle")));
    if (style == static_cast<BtnStyle>(0)) style = BtnStyle::SecondarySlate;

    const auto pal = resolve_button_palette(style, is_disabled, is_pressed, is_hovered);
    HBRUSH   br         = pal.brush;
    HPEN     pen        = pal.pen;
    COLORREF text_color = pal.text_color;

    HBRUSH old_br = (HBRUSH)SelectObject(hdc, br);
    HPEN old_pen = (HPEN)SelectObject(hdc, pen);

    // Crisp 3px radius via scale_hwnd_px(..., 6) diameter
    const int radius = scale_hwnd_px(pdis->hwndItem, 6);
    RoundRect(hdc, rc.left, rc.top, rc.right, rc.bottom, radius, radius);

    SelectObject(hdc, old_br);
    SelectObject(hdc, old_pen);

    wchar_t btn_text[128] = {0};
    GetWindowTextW(pdis->hwndItem, btn_text, 128);

    SetBkMode(hdc, TRANSPARENT);
    SetTextColor(hdc, text_color);
    HFONT hFont = resolve_control_font(pdis->hwndItem, g_font_ui_bold);
    HFONT old_font = static_cast<HFONT>(SelectObject(hdc, hFont));

    RECT calc_rc = { 0, 0, 0, 0 };
    DrawTextW(hdc, btn_text, -1, &calc_rc, DT_CALCRECT | DT_SINGLELINE | DT_NOPREFIX);
    const int text_w = calc_rc.right - calc_rc.left;
    const int btn_w = rc.right - rc.left;
    const int pad_x = scale_hwnd_px(pdis->hwndItem, 4);
    const int offset_x = is_pressed ? 1 : 0;
    const int offset_y = is_pressed ? 1 : 0;
    const int centered_x = rc.left + (btn_w - text_w) / 2;
    const int start_x = (std::max<int>)(rc.left + pad_x, centered_x) + offset_x;
    const int max_right = (std::max<int>)(start_x, rc.right - pad_x + offset_x);

    RECT text_rc = { start_x, rc.top + offset_y, (std::min<int>)(start_x + text_w, max_right), rc.bottom + offset_y };
    DrawTextW(hdc, btn_text, -1, &text_rc, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX | DT_END_ELLIPSIS);

    SelectObject(hdc, old_font);
}

} // namespace stuttometer::gui
