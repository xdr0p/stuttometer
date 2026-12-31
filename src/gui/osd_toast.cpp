#include "osd_toast.hpp"
#include "gui_helpers.hpp"
#include "theme.hpp"
#include "gui_string_utils.hpp"
#include "stuttometer/internal/redaction_utils.hpp"
#include "stuttometer/internal/gui_constants.hpp"

#include <mutex>
#include <algorithm>
#include <cmath>
#include <sstream>
#include <iomanip>

namespace stuttometer::gui {

static const wchar_t* OSD_CLASS_NAME = L"StuttometerOSDToastClass";
static std::once_flag s_osd_class_flag;

struct ProcessWindowSearch {
    DWORD pid{0};
    HWND hwnd{nullptr};
};

// MIN_WINDOW_DIMENSION_PX (100 px) filters out microscopic tooltip / offscreen helper windows for OSD overlay.
// Note: gui_controller.cpp uses a distinct zero-size check because the process-selection ComboBox is the primary UI,
// whereas OSD filtering targets tooltip/offscreen helper windows.
// Locates the process's primary viewport window by filtering out message-only,
// zero-sized, invisible tray helper, or tooltip windows via a >100x100px rect heuristic.
static BOOL CALLBACK EnumProcessWindowsProc(HWND hwnd, LPARAM lParam) {
    auto* pSearch = reinterpret_cast<ProcessWindowSearch*>(lParam);
    DWORD process_id = 0;
    GetWindowThreadProcessId(hwnd, &process_id);
    if (process_id == pSearch->pid) {
        if (IsWindowVisible(hwnd) && GetWindow(hwnd, GW_OWNER) == nullptr) {
            RECT rc{};
            GetWindowRect(hwnd, &rc);
            if ((rc.right - rc.left) > gui_constants::MIN_WINDOW_DIMENSION_PX && (rc.bottom - rc.top) > gui_constants::MIN_WINDOW_DIMENSION_PX) {
                pSearch->hwnd = hwnd;
                return FALSE; // Found main window
            }
        }
    }
    return TRUE;
}

static HWND find_process_main_window(uint32_t target_pid) {
    if (target_pid == 0) return nullptr;
    ProcessWindowSearch search;
    search.pid = target_pid;
    EnumWindows(EnumProcessWindowsProc, reinterpret_cast<LPARAM>(&search));
    return search.hwnd;
}



static UINT query_monitor_dpi(HMONITOR hMon, HWND fallback_hwnd) noexcept {
    using GetDpiForMonitorFn = HRESULT(WINAPI*)(HMONITOR, int, UINT*, UINT*);
    static GetDpiForMonitorFn s_get_dpi_for_monitor = []() noexcept -> GetDpiForMonitorFn {
        HMODULE hShcore = LoadLibraryExW(L"shcore.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (!hShcore) return nullptr;
        return reinterpret_cast<GetDpiForMonitorFn>(GetProcAddress(hShcore, "GetDpiForMonitor"));
    }();
    if (hMon && s_get_dpi_for_monitor) {
        UINT dpi_x = 0, dpi_y = 0;
        if (SUCCEEDED(s_get_dpi_for_monitor(hMon, 0 /* MDT_EFFECTIVE_DPI */, &dpi_x, &dpi_y)) && dpi_y > 0) {
            return dpi_y;
        }
    }
    UINT dpi = fallback_hwnd ? GetDpiForWindow(fallback_hwnd) : 0;
    return (dpi > 0) ? dpi : 96;
}

OsdToast::OsdToast() noexcept = default;

OsdToast::~OsdToast() noexcept {
    destroy();
}

LRESULT CALLBACK OsdToast::WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    if (msg == WM_NCCREATE) {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(cs->lpCreateParams));
        return DefWindowProcW(hwnd, msg, wParam, lParam);
    }

    auto* toast = reinterpret_cast<OsdToast*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (!toast) {
        return DefWindowProcW(hwnd, msg, wParam, lParam);
    }

    switch (msg) {
        case WM_TIMER:
            if (wParam == TIMER_ID) {
                toast->on_timer();
            }
            return 0;

        case WM_PAINT: {
            PAINTSTRUCT ps;
            HDC hdc = BeginPaint(hwnd, &ps);
            RECT rc;
            GetClientRect(hwnd, &rc);
            toast->render(hdc, rc);
            EndPaint(hwnd, &ps);
            return 0;
        }

        case WM_CLOSE:
            toast->hide();
            return 0;

        case WM_NCDESTROY:
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, 0);
            toast->hwnd_ = nullptr;
            toast->timer_id_ = 0;
            toast->state_ = State::HIDDEN;
            return DefWindowProcW(hwnd, msg, wParam, lParam);

        case WM_DPICHANGED: {
            if (toast->updating_position_) {
                return 0; // Ignore double-scaled prc triggered by our own SetWindowPos
            }
            UINT new_dpi = HIWORD(wParam);
            toast->recreate_fonts(new_dpi);
            toast->update_position(toast->last_position_, toast->last_target_pid_);
            InvalidateRect(hwnd, nullptr, TRUE);
            return 0;
        }

        case WM_ERASEBKGND:
            return 1; // Double-buffered in WM_PAINT

        default:
            return DefWindowProcW(hwnd, msg, wParam, lParam);
    }
}

void OsdToast::recreate_fonts(UINT dpi) noexcept {
    try {
        if (dpi == 0) dpi = 96;
        current_dpi_ = dpi;
        font_scale_ = g_ui_scale;
        font_lang_ = i18n::active_language();
        const wchar_t* ui_font = i18n::ui_font_family();

        if (font_title_) { DeleteObject(font_title_); font_title_ = nullptr; }
        if (font_main_)  { DeleteObject(font_main_);  font_main_  = nullptr; }
        if (font_sub_)   { DeleteObject(font_sub_);   font_sub_   = nullptr; }

        font_title_ = CreateFontW(-scale_px(13, dpi), 0, 0, 0, FW_BOLD, FALSE, FALSE, FALSE,
                                  DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                                  CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_DONTCARE, ui_font);
        font_main_  = CreateFontW(-scale_px(11, dpi), 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
                                  DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                                  CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_DONTCARE, ui_font);
        font_sub_   = CreateFontW(-scale_px(10, dpi), 0, 0, 0, FW_BOLD, FALSE, FALSE, FALSE,
                                  DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                                  CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_DONTCARE, ui_font);
    } catch (...) {
    }
}

void OsdToast::init_gdi_resources() noexcept {
    try {
        if (!br_bg_) br_bg_ = CreateSolidBrush(COLOR_CANVAS_OSD);
        if (!pen_border_) pen_border_ = CreatePen(PS_SOLID, 1, COLOR_BORDER_OSD);
    } catch (...) {
    }
}

void OsdToast::destroy_gdi_resources() noexcept {
    try {
        if (br_bg_) { DeleteObject(br_bg_); br_bg_ = nullptr; }
        if (pen_border_) { DeleteObject(pen_border_); pen_border_ = nullptr; }
    } catch (...) {
    }
}

bool OsdToast::create(HINSTANCE hInst) noexcept {
    try {
        if (hwnd_) {
            return true; // Idempotent check
        }

        std::call_once(s_osd_class_flag, [hInst]() {
            WNDCLASSEXW wc{};
            wc.cbSize = sizeof(WNDCLASSEXW);
            wc.style = CS_HREDRAW | CS_VREDRAW;
            wc.lpfnWndProc = OsdToast::WndProc;
            wc.hInstance = hInst;
            wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
            wc.hbrBackground = nullptr;
            wc.lpszClassName = OSD_CLASS_NAME;
            RegisterClassExW(&wc);
        });

        DWORD exStyle = WS_EX_TOPMOST | WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW | WS_EX_TRANSPARENT | WS_EX_LAYERED;
        DWORD style = WS_POPUP;

        hwnd_ = CreateWindowExW(
            exStyle,
            OSD_CLASS_NAME,
            L"StuttometerOSDToast",
            style,
            0, 0, 0, 0,
            nullptr, nullptr, hInst, this
        );

        if (!hwnd_) {
            return false;
        }

        SetLayeredWindowAttributes(hwnd_, 0, 255, LWA_ALPHA);

        UINT dpi = GetDpiForWindow(hwnd_);
        recreate_fonts(dpi);
        init_gdi_resources();

        return true;
    } catch (...) {
        return false;
    }
}

void OsdToast::destroy() noexcept {
    try {
        if (hwnd_) {
            if (timer_id_) {
                KillTimer(hwnd_, timer_id_);
                timer_id_ = 0;
            }
            DestroyWindow(hwnd_);
            hwnd_ = nullptr;
        }
        if (font_title_) { DeleteObject(font_title_); font_title_ = nullptr; }
        if (font_main_)  { DeleteObject(font_main_);  font_main_  = nullptr; }
        if (font_sub_)   { DeleteObject(font_sub_);   font_sub_   = nullptr; }
        destroy_gdi_resources();

        state_ = State::HIDDEN;
    } catch (...) {
    }
}

void OsdToast::show(const DiagnosticReport& report, uint32_t duration_ms, OsdPosition position) noexcept {
    try {
        if (!hwnd_) {
            return;
        }

        // Populate OsdToastData respecting redaction
        current_data_.source = report.trigger.source;
        current_data_.glitch_count = report.trigger.glitch_count;
        current_data_.duration_ms = report.trigger.duration_ms;
        current_data_.attribution = report.attribution;
        current_data_.present_threshold_ms = report.present_threshold_ms;
        current_data_.hardware_vblank_ms = report.hardware_vblank_ms;
        current_data_.configured_warn_ratio = report.configured_warn_ratio;
        current_data_.trigger = report.trigger;

        if (report.redacted) {
            current_data_.process_name = "Process_REDACTED";
        } else if (!report.target_process.empty()) {
            current_data_.process_name = report.target_process;
        } else if (report.trigger.source == TriggerSource::AUDIO_GLITCH) {
            current_data_.process_name = utf16_to_utf8(i18n::tr(i18n::StrId::ProcSystemAudio));
        } else if (report.trigger.source == TriggerSource::DWM_GLITCH) {
            current_data_.process_name = utf16_to_utf8(i18n::tr(i18n::StrId::ProcDesktopDwm));
        } else {
            current_data_.process_name = utf16_to_utf8(i18n::tr(i18n::StrId::ProcSystemWide));
        }

        if (report.redacted || report.attribution_redacted) {
            current_data_.culprit = get_redacted_module_name(report.attribution_process, true);
        } else {
            // Leave empty when unattributed so render() cleanly skips the prefix in all languages (Catch 3).
            current_data_.culprit = report.attribution_process;
        }

        if (!report.diagnoses.empty()) {
            current_data_.confidence = report.diagnoses[0].confidence;
            std::string sum = report.diagnoses[0].summary;
            if (report.redacted || report.attribution_redacted) {
                const auto ids = collect_report_ids(report);
                sum = redact_diagnosis_summary(report, report.diagnoses[0], ids);
            }
            current_data_.summary = std::move(sum);
        } else {
            current_data_.confidence = 0.0;
            current_data_.summary = utf16_to_utf8(i18n::tr(i18n::StrId::OsdNoDiagnosis));
        }

        display_duration_ms_ = duration_ms > 0 ? duration_ms : 3500;
        const auto now = std::chrono::steady_clock::now();
        const bool was_hidden = (state_ == State::HIDDEN);

        update_position(position, report.trigger.target_pid);
        state_ = State::DISPLAYING;
        display_deadline_ = now + std::chrono::milliseconds(display_duration_ms_);

        if (was_hidden) {
            ShowWindow(hwnd_, SW_SHOWNOACTIVATE);
        }
        timer_id_ = SetTimer(hwnd_, TIMER_ID, display_duration_ms_, nullptr);
        InvalidateRect(hwnd_, nullptr, TRUE);
    } catch (...) {
    }
}

void OsdToast::hide() noexcept {
    try {
        if (!hwnd_) return;
        state_ = State::HIDDEN;
        ShowWindow(hwnd_, SW_HIDE);
        if (timer_id_) {
            KillTimer(hwnd_, timer_id_);
            timer_id_ = 0;
        }
    } catch (...) {
    }
}

bool OsdToast::is_visible() const noexcept {
    return state_ != State::HIDDEN;
}

void OsdToast::on_timer() noexcept {
    try {
        if (!hwnd_ || state_ == State::HIDDEN) {
            return;
        }

        const auto now = std::chrono::steady_clock::now();
        if (now >= display_deadline_) {
            hide();
        } else {
            const auto remaining_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                display_deadline_ - now
            ).count();
            const UINT next_ms = static_cast<UINT>((std::max<long long>)(10, remaining_ms));
            timer_id_ = SetTimer(hwnd_, TIMER_ID, next_ms, nullptr);
        }
    } catch (...) {
    }
}

void OsdToast::update_position(OsdPosition position, uint32_t target_pid) noexcept {
    try {
        if (!hwnd_) return;

        last_position_ = position;
        last_target_pid_ = target_pid;

        HWND hTarget = (target_pid != 0) ? find_process_main_window(target_pid) : GetForegroundWindow();
        if (!hTarget) hTarget = GetDesktopWindow();
        HMONITOR hMon = MonitorFromWindow(hTarget, MONITOR_DEFAULTTONEAREST);

        MONITORINFO mi{};
        mi.cbSize = sizeof(MONITORINFO);
        RECT work_area{};
        if (hMon && GetMonitorInfoW(hMon, &mi)) {
            work_area = mi.rcWork;
        } else {
            SystemParametersInfoW(SPI_GETWORKAREA, 0, &work_area, 0);
        }

        UINT dpi = query_monitor_dpi(hMon, hwnd_);
        if (dpi != current_dpi_ || font_scale_ != g_ui_scale || font_lang_ != i18n::active_language()) {
            recreate_fonts(dpi);
        }

        int toast_w = scale_px(360, dpi);
        int toast_h = scale_px(80, dpi);
        int pad = scale_px(24, dpi);

        int x = 0;
        int y = 0;
        switch (position) {
            case OsdPosition::TOP_RIGHT:
                x = work_area.right - pad - toast_w;
                y = work_area.top + pad;
                break;
            case OsdPosition::BOTTOM_RIGHT:
                x = work_area.right - pad - toast_w;
                y = work_area.bottom - pad - toast_h;
                break;
            case OsdPosition::TOP_LEFT:
                x = work_area.left + pad;
                y = work_area.top + pad;
                break;
            case OsdPosition::BOTTOM_LEFT:
                x = work_area.left + pad;
                y = work_area.bottom - pad - toast_h;
                break;
        }

        struct PositionGuard {
            bool& flag;
            explicit PositionGuard(bool& f) noexcept : flag(f) { flag = true; }
            ~PositionGuard() noexcept { flag = false; }
        } pos_guard(updating_position_);
        SetWindowPos(hwnd_, HWND_TOPMOST, x, y, toast_w, toast_h, SWP_NOACTIVATE);
    } catch (...) {
    }
}

void OsdToast::render(HDC hdc, const RECT& rc) noexcept {
    try {
        int width = rc.right - rc.left;
        int height = rc.bottom - rc.top;

        MemoryPaintDC mem_dc(hdc, width, height);

        init_gdi_resources();

        COLORREF col_text_pri = COLOR_TEXT_BRIGHT;
        COLORREF col_text_sec = COLOR_TEXT_MUTED;
        const double vblank_ref = (current_data_.hardware_vblank_ms > 0.0)
            ? current_data_.hardware_vblank_ms
            : current_data_.present_threshold_ms;
        MetricSeverity sev = classify_severity(current_data_.trigger, vblank_ref, current_data_.configured_warn_ratio);
        COLORREF col_severity = get_severity_color(sev);
        HBRUSH br_stripe = get_severity_brush(sev);
        std::wstring attr_tag = attribution_display_label(current_data_.attribution);

        UINT dpi = current_dpi_ > 0 ? current_dpi_ : 96;
        int stripe_w = scale_px(5, dpi);
        int pad_left = scale_px(16, dpi);
        int pad_right = scale_px(14, dpi);
        int r1_top = scale_px(8, dpi);
        int r1_bot = scale_px(28, dpi);
        int r2_top = scale_px(30, dpi);
        int r2_bot = scale_px(52, dpi);
        int r3_top = scale_px(54, dpi);
        int r3_bot = scale_px(74, dpi);
        int callout_w = scale_px(156, dpi);

        // Fill background (cached brush)
        FillRect(mem_dc, &rc, br_bg_);

        // 1px Border (cached pen)
        HPEN old_pen = static_cast<HPEN>(SelectObject(mem_dc, pen_border_));
        HBRUSH old_br = static_cast<HBRUSH>(SelectObject(mem_dc, GetStockObject(NULL_BRUSH)));
        Rectangle(mem_dc, 0, 0, width, height);
        SelectObject(mem_dc, old_pen);

        // Left accent stripe (cached brush)
        RECT rc_stripe = { 0, 0, stripe_w, height };
        FillRect(mem_dc, &rc_stripe, br_stripe);

        SetBkMode(mem_dc, TRANSPARENT);

        // Row 1: Process Name (Left) + Duration / Glitch Callout (Right)
        HFONT prev_font = static_cast<HFONT>(SelectObject(mem_dc, font_title_));
        SetTextColor(mem_dc, col_text_pri);

        std::wstring proc_w = utf8_to_wide(current_data_.process_name);
        RECT rc_proc = { pad_left, r1_top, (std::max)(pad_left, width - pad_right - callout_w - scale_px(8, dpi)), r1_bot };
        DrawTextW(mem_dc, proc_w.c_str(), -1, &rc_proc, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS | DT_NOPREFIX);

        // Nit 2 Fix: OSD Duration Display for Audio Glitch vs Stutter
        std::wstring callout_str;
        if (current_data_.source == TriggerSource::AUDIO_GLITCH) {
            uint32_t cnt = current_data_.glitch_count > 0 ? current_data_.glitch_count : 1;
            callout_str = i18n::tr_fmt(i18n::StrId::OsdAudioGlitchFmt, {std::to_wstring(cnt)});
        } else {
            std::wstringstream dss;
            dss << std::fixed << std::setprecision(1) << current_data_.duration_ms << L" ms";
            callout_str = dss.str() + L" " + std::wstring(i18n::tr(i18n::StrId::OsdStutterDetected));
        }

        SetTextColor(mem_dc, col_severity);
        RECT rc_callout = { width - callout_w - pad_right, r1_top, width - pad_right, r1_bot };
        DrawTextW(mem_dc, callout_str.c_str(), -1, &rc_callout, DT_RIGHT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);

        // Row 2: Culprit Driver/Module + Summary
        SelectObject(mem_dc, font_main_);
        SetTextColor(mem_dc, col_text_sec);

        std::wstring diag_w;
        if (!current_data_.culprit.empty()) {
            diag_w = utf8_to_wide(current_data_.culprit) + L": ";
        }
        diag_w += utf8_to_wide(current_data_.summary);

        RECT rc_diag = { pad_left, r2_top, width - pad_right, r2_bot };
        DrawTextW(mem_dc, diag_w.c_str(), -1, &rc_diag, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS | DT_NOPREFIX);

        // Row 3: Attribution Tag pill (Left) + Confidence (Right)
        SelectObject(mem_dc, font_sub_);
        SetTextColor(mem_dc, COLOR_TEXT_LABEL);

        int conf_w = scale_px(80, dpi);
        RECT rc_tag = { pad_left, r3_top, width - pad_right - conf_w, r3_bot };
        DrawTextW(mem_dc, attr_tag.c_str(), -1, &rc_tag, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX | DT_END_ELLIPSIS);

        if (current_data_.confidence > 0.0) {
            std::wstringstream css;
            css << std::fixed << std::setprecision(0) << std::round(current_data_.confidence * 100.0);
            std::wstring conf_str = i18n::tr_fmt(i18n::StrId::OsdConfidenceFmt, {css.str()});

            SetTextColor(mem_dc, col_text_sec);
            RECT rc_conf = { width - pad_right - conf_w, r3_top, width - pad_right, r3_bot };
            DrawTextW(mem_dc, conf_str.c_str(), -1, &rc_conf, DT_RIGHT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
        }

        // BitBlt to screen
        mem_dc.blit();

        SelectObject(mem_dc, prev_font);
        SelectObject(mem_dc, old_br);
    } catch (...) {
    }
}

} // namespace stuttometer::gui
