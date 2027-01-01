#include "gui_controller.hpp"
#include "card_renderer.hpp"
#include "osd_toast.hpp"
#include "benchmark_view.hpp"
#include "sound_cues.hpp"
#include "theme.hpp"
#include "gui_state.hpp"
#include "gui_i18n.hpp"
#include "gui_helpers.hpp"
#include "dark_controls.hpp"
#include "export_utils.hpp"
#include "settings_dialog.hpp"
#include "gui_string_utils.hpp"
#include "stuttometer/internal/display_strings.hpp"
#include "stuttometer/internal/gui_constants.hpp"
#include "stuttometer/internal/redaction_utils.hpp"
#include "stuttometer/trigger_engine.hpp"
#include "resource.h"

#include <windows.h>
#include <commctrl.h>
#include <shobjidl.h>
#include <locale.h>
#include <filesystem>

#include <vector>
#include <deque>
#include <string>
#include <sstream>
#include <iomanip>
#include <memory>
#include <algorithm>
#include <iterator>
#include <cmath>

namespace stuttometer::gui {

static HWND g_h_sev_tooltip = nullptr;
static std::wstring g_sev_tooltip_text;
static bool g_browse_dialog_open = false;

static void update_severity_filter_tooltip() {
    const ReportSeverity active_min_sev = g_settings_config.min_report_severity;

    g_sev_tooltip_text = std::wstring(i18n::tr(i18n::StrId::SevTooltipBase));

    if (g_settings_config.list_severity_filter == ReportSeverity::ALL &&
        active_min_sev > ReportSeverity::ALL) {
        const std::wstring_view gated_label = i18n::tr(
            (active_min_sev == ReportSeverity::DANGER)
                ? i18n::StrId::SevTooltipBelowSevere
                : i18n::StrId::SevTooltipBelowNoticeable);
        g_sev_tooltip_text += i18n::tr_fmt(i18n::StrId::SevTooltipNoteFmt, {gated_label});
    }
}

static bool g_session_ever_running = false;
static void latch_armed_target(const GuiConfig& cfg);

// Fixed-width geometry helper for the bottom status bar
static RECT get_status_bar_rect(int client_width, int client_height) {
    const int status_h = scale_dpi(26);
    return { 0, client_height - status_h, client_width, client_height };
}

static void invalidate_inflated_rect(HWND hwnd, const RECT& base_rc) noexcept {
    const int pad = scale_dpi(2);
    RECT rc_inv = { base_rc.left - pad, base_rc.top - pad, base_rc.right + pad, base_rc.bottom + pad };
    InvalidateRect(hwnd, &rc_inv, FALSE);
}

static void invalidate_status_pill(HWND hwnd) noexcept {
    RECT client_rc{};
    GetClientRect(hwnd, &client_rc);
    invalidate_inflated_rect(hwnd, get_status_bar_rect(client_rc.right - client_rc.left, client_rc.bottom - client_rc.top));
}

static void invalidate_telemetry_badge(HWND hwnd) noexcept {
    RECT client_rc{};
    GetClientRect(hwnd, &client_rc);
    invalidate_inflated_rect(hwnd, get_status_bar_rect(client_rc.right - client_rc.left, client_rc.bottom - client_rc.top));
}

static void invalidate_inspector_header(HWND hwnd) noexcept {
    if (!hwnd || !IsWindow(hwnd) || !g_h_edit_inspector || !IsWindow(g_h_edit_inspector)) {
        return;
    }
    RECT client_rc{};
    GetClientRect(hwnd, &client_rc);
    RECT insp_wnd_rc{};
    GetWindowRect(g_h_edit_inspector, &insp_wnd_rc);
    POINT pt_insp = { insp_wnd_rc.left, insp_wnd_rc.top };
    ScreenToClient(hwnd, &pt_insp);
    RECT rc_hdr = { 0, pt_insp.y - scale_dpi(34), client_rc.right, pt_insp.y };
    InvalidateRect(hwnd, &rc_hdr, FALSE);
}

// Side-effect-free localized status text builder driven strictly by session state flags (Catch 4).
static std::wstring build_status_text_for_state(GuiSessionState state) {
    if (g_is_target_waiting && state != GuiSessionState::STOPPING) {
        std::wstring armed_w = !g_armed_target_name.empty()
            ? utf8_to_wstring(g_armed_target_name)
            : (!g_browsed_target_process_name.empty() ? utf8_to_wstring(g_browsed_target_process_name) : L"target");
        return i18n::tr_fmt(
            g_degraded_banner_active ? i18n::StrId::StatusWaitingArmedDegradedFmt : i18n::StrId::StatusWaitingArmedFmt,
            {armed_w});
    }
    switch (state) {
        case GuiSessionState::IDLE:
            if (g_controller && g_controller->last_start_failed()) {
                return std::wstring(i18n::tr(i18n::StrId::StatusIdleStartFailed));
            }
            if (!g_stutters.empty() || g_capture_elapsed_seconds > 0) {
                return std::wstring(i18n::tr(
                    g_degraded_banner_active ? i18n::StrId::StatusIdleCompleteDegraded : i18n::StrId::StatusIdleComplete));
            }
            return std::wstring(i18n::tr(
                g_degraded_banner_active ? i18n::StrId::StatusIdleReadyDegraded : i18n::StrId::StatusIdleReady));
        case GuiSessionState::STARTING:
            return std::wstring(i18n::tr(i18n::StrId::StatusStarting));
        case GuiSessionState::RUNNING:
            return std::wstring(i18n::tr(i18n::StrId::StatusRunning));
        case GuiSessionState::DEGRADED_USER_ONLY:
            return std::wstring(i18n::tr(i18n::StrId::StatusDegradedUserOnly));
        case GuiSessionState::DEGRADED_KERNEL_ONLY:
            return std::wstring(i18n::tr(i18n::StrId::StatusDegradedKernelOnly));
        case GuiSessionState::STOPPING:
            return std::wstring(i18n::tr(i18n::StrId::StatusStopping));
    }
    return std::wstring(i18n::tr(i18n::StrId::StatusIdleReady));
}

static void refresh_status_text_for_state(GuiSessionState state) {
    g_status_text = build_status_text_for_state(state);
}

static std::wstring get_status_bar_text() {
    return build_status_text_for_state(g_current_session_state);
}

static std::wstring get_trigger_mode_text() {
    if (g_settings_config.frame_trigger_mode == FrameTriggerMode::STATIC_ONLY) {
        if (!g_settings_config.present_threshold_manual) {
            return std::wstring(i18n::tr(i18n::StrId::ModeStaticAuto));
        }
        int fps_val = static_cast<int>(std::round((g_settings_config.present_threshold_ms > 0.0) ? (1000.0 / g_settings_config.present_threshold_ms) : 60.0));
        return i18n::tr_fmt(i18n::StrId::ModeStaticFpsFmt, {std::to_wstring(fps_val)});
    }
    switch (g_settings_config.detection_preset) {
        case DetectionPreset::BALANCED:
            return std::wstring(i18n::tr(i18n::StrId::ModeDetBalanced));
        case DetectionPreset::COMPETITIVE:
            return std::wstring(i18n::tr(i18n::StrId::ModeDetCompetitive));
        case DetectionPreset::CONSERVATIVE:
            return std::wstring(i18n::tr(i18n::StrId::ModeDetConservative));
        case DetectionPreset::FORENSIC:
            return std::wstring(i18n::tr(i18n::StrId::ModeDetForensic));
        case DetectionPreset::CUSTOM:
        default:
            return std::wstring(i18n::tr(i18n::StrId::ModeDetCustom));
    }
}

static int measure_ui_bold_text_width(HWND hwnd, std::wstring_view text, int fallback_px) {
    HDC hdc = GetDC(hwnd);
    if (!hdc) return scale_dpi(fallback_px);
    HFONT old_font = static_cast<HFONT>(SelectObject(hdc, g_font_ui_bold));
    RECT rc{};
    DrawTextW(hdc, text.data(), static_cast<int>(text.size()), &rc, DT_CALCRECT | DT_SINGLELINE | DT_NOPREFIX);
    SelectObject(hdc, old_font);
    ReleaseDC(hwnd, hdc);
    return (rc.right - rc.left) + scale_dpi(4);
}

static int get_trigger_mode_text_width(HWND hwnd) {
    std::wstring text = get_trigger_mode_text();
    HDC hdc = GetDC(hwnd);
    if (!hdc) return scale_dpi(125);
    HFONT old_font = static_cast<HFONT>(SelectObject(hdc, g_font_ui_bold));
    RECT rc{};
    DrawTextW(hdc, text.c_str(), -1, &rc, DT_CALCRECT | DT_SINGLELINE | DT_NOPREFIX);
    SelectObject(hdc, old_font);
    ReleaseDC(hwnd, hdc);
    return (rc.right - rc.left) + scale_dpi(2);
}

static RECT get_trigger_mode_text_rect(HWND hwnd, int width) {
    const int margin = scale_dpi(16);
    const int act_y = scale_dpi(46) + scale_dpi(10);
    const int act_h = scale_dpi(28);
    const int mode_w = get_trigger_mode_text_width(hwnd);
    return { width - margin - mode_w, act_y, width - margin, act_y + act_h };
}

// OSD notification cooldown state
static uint64_t g_last_osd_toast_tick = 0;

static void reset_osd_aggregation_state() {
    g_last_osd_toast_tick = 0;
}

// Forward declarations
static void update_inspector(int selected_index);
static void update_clear_button_state();

static void update_fonts_for_dpi(UINT dpi) {
    create_theme_fonts(dpi);
    apply_fonts_to_main_controls();

    // Propagate to open Settings Dialog controls
    if (g_h_settings_dlg && IsWindow(g_h_settings_dlg)) {
        settings_dialog_apply_fonts(g_h_settings_dlg);
    }
}

static void sync_inspector_scrollbar(HWND hEdit) noexcept {
    if (!hEdit || !IsWindow(hEdit)) return;

    RECT rc_client{};
    GetClientRect(hEdit, &rc_client);
    const int client_h = rc_client.bottom - rc_client.top;

    int line_h = scale_dpi(13);
    HDC hdc = GetDC(hEdit);
    if (hdc) {
        HFONT hFont = reinterpret_cast<HFONT>(SendMessageW(hEdit, WM_GETFONT, 0, 0));
        HGDIOBJ old_font = hFont ? SelectObject(hdc, hFont) : nullptr;
        TEXTMETRICW tm{};
        if (GetTextMetricsW(hdc, &tm) && tm.tmHeight > 0) {
            line_h = tm.tmHeight + tm.tmExternalLeading;
        }
        if (old_font) SelectObject(hdc, old_font);
        ReleaseDC(hEdit, hdc);
    }

    const int line_count = static_cast<int>(SendMessageW(hEdit, EM_GETLINECOUNT, 0, 0));
    const int visible_lines = (line_h > 0 && client_h > 0) ? (client_h / line_h) : 1;
    ShowScrollBar(hEdit, SB_VERT, (line_count > visible_lines) ? TRUE : FALSE);
}

// Update UI Inspector with details of selected stutter report
static void update_inspector(int selected_index) {
    if (selected_index < 0 ||
        selected_index >= static_cast<int>(g_stutters.size()) ||
        !g_stutters[selected_index].report) {
        const int prev_first_line = static_cast<int>(SendMessageW(g_h_edit_inspector, EM_GETFIRSTVISIBLELINE, 0, 0));

        std::wostringstream oss;
        oss << L"\r\n  " << i18n::tr(i18n::StrId::InspectorNoSelection) << L"\r\n\r\n";
        oss << L"  " << i18n::tr(i18n::StrId::InspectorSelectHint) << L"\r\n";
        std::deque<std::wstring> logs_copy;
        {
            std::lock_guard<std::mutex> lock(g_engine_logs_mutex);
            logs_copy = g_engine_logs;
        }
        if (!logs_copy.empty()) {
            oss << L"\r\n  ------------------------------------------------------------------------------\r\n";
            oss << L"   " << i18n::tr(i18n::StrId::InspectorLogsHeader) << L"\r\n";
            oss << L"  ------------------------------------------------------------------------------\r\n";
            for (const auto& log : logs_copy) {
                oss << L"   " << log << L"\r\n";
            }
        }
        SetWindowTextW(g_h_edit_inspector, oss.str().c_str());
        sync_inspector_scrollbar(g_h_edit_inspector);
        if (prev_first_line > 0) {
            SendMessageW(g_h_edit_inspector, EM_LINESCROLL, 0, prev_first_line);
        }
        EnableWindow(g_h_btn_export_card, FALSE);
        EnableWindow(g_h_btn_copy_card, FALSE);
        return;
    }

    const auto& item = g_stutters[selected_index];
    const auto& r = *item.report;
    const bool effective_redact = g_settings_config.redact || r.redacted;
    std::vector<uint32_t> report_ids;
    if (effective_redact || r.attribution_redacted) {
        report_ids = collect_report_ids(r);
    }

    std::wostringstream oss;
    oss << L"\r\n";
    oss << L"  ==============================================================================\r\n";
    oss << L"   " << i18n::tr_fmt(i18n::StrId::InspectorBannerFmt,
                              {std::to_wstring(item.id), format_utc_to_local_datetime(r.timestamp_utc)}) << L"\r\n";
    oss << L"  ==============================================================================\r\n\r\n";

    if (effective_redact) {
        oss << L"  " << i18n::tr(i18n::StrId::InspectorLblTargetProcess) << L" [REDACTED] (PID: 0, TID: 0)\r\n";
    } else if (r.target_process.empty() && r.trigger.target_pid == 0) {
        oss << L"  " << i18n::tr(i18n::StrId::InspectorLblTargetProcess) << L" " << i18n::tr(i18n::StrId::ProcessAllSystemWide) << L"\r\n";
    } else {
        oss << L"  " << i18n::tr(i18n::StrId::InspectorLblTargetProcess) << L" " << utf8_to_wstring(r.target_process) << L" (PID: " << r.trigger.target_pid << L", TID: " << r.trigger.target_tid << L")\r\n";
    }
    if (!effective_redact && r.trigger.source == TriggerSource::AUDIO_GLITCH && r.trigger.audio_origin_pid != 0) {
        oss << L"  " << i18n::tr(i18n::StrId::InspectorLblAudioOrigin) << L" PID " << r.trigger.audio_origin_pid << L"\r\n";
    }
    oss << L"  " << i18n::tr(i18n::StrId::InspectorLblAttribution) << L" " << attribution_display_label(r.attribution);
    if (effective_redact || r.attribution_redacted) {
        oss << L" (REDACTED)\r\n";
    } else if (r.attribution_pid != 0) {
        oss << L" (" << utf8_to_wstring(r.attribution_process) << L" PID " << r.attribution_pid << L")\r\n";
    } else {
        oss << L" (" << utf8_to_wstring(r.attribution_process) << L")\r\n";
    }
    if (!r.frame_timeline.empty()) {
        oss << L"  " << i18n::tr(i18n::StrId::InspectorLblRetainedFrames) << L" " << r.frame_timeline.size() << L"\r\n";
    }
    const std::string_view src_raw = trigger_source_to_string(r.trigger.source);
    const std::wstring_view src_loc = i18n::tr_display_source(src_raw);
    const std::string_view rsn_raw = trigger_reason_to_string(r.trigger.reason);
    const std::wstring_view rsn_loc = i18n::tr_display_reason(rsn_raw);
    oss << L"  " << i18n::tr(i18n::StrId::InspectorLblTriggerCause) << L" "
        << (!src_loc.empty() ? std::wstring(src_loc) : utf8_to_wide(display::trigger_source_display(src_raw)))
        << L" (" << (!rsn_loc.empty() ? std::wstring(rsn_loc) : utf8_to_wide(display::trigger_reason_display(rsn_raw))) << L")\r\n";
    if (r.trigger.baseline_avg_ms > 0.0) {
        oss << L"  " << i18n::tr(i18n::StrId::InspectorLblBaselineDelivery) << L" " << std::fixed << std::setprecision(1) << r.trigger.baseline_fps << L" FPS ("
            << r.trigger.baseline_avg_ms << L" ms/frame, " << r.trigger.spike_ratio << L"x)\r\n";
    }
    if (r.trigger.source == TriggerSource::FRAME_PACING_JUDDER ||
        r.trigger.reason == TriggerReason::CADENCE_JUDDER) {
        oss << L"  " << i18n::tr(i18n::StrId::InspectorLblJudderSpan) << L" " << std::fixed << std::setprecision(2)
            << r.trigger.duration_ms << L" ms";
        if (r.trigger.judder_alternations > 0) {
            oss << L" (" << r.trigger.judder_alternations << L" alt";
            if (r.trigger.judder_max_swing_q100 > 0) {
                oss << L", " << r.trigger.judder_max_swing_q100 << L"%";
            }
            oss << L")";
        }
        oss << L"\r\n";
    } else if (r.trigger.source == TriggerSource::AUDIO_GLITCH) {
        const uint32_t gc = r.trigger.glitch_count > 0 ? r.trigger.glitch_count : 1;
        oss << L"  " << i18n::tr(i18n::StrId::InspectorLblAudioGlitch) << L" " << i18n::tr_fmt(i18n::StrId::GlitchCountFmt, {std::to_wstring(gc)}) << L"\r\n";
    } else {
        const double eff_thresh =
            r.present_threshold_ms + std::max(0.5, r.present_threshold_ms * 0.05);
        oss << L"  " << i18n::tr(i18n::StrId::InspectorLblStutterDuration) << L" " << std::fixed << std::setprecision(2)
            << r.trigger.duration_ms << L" ms (" << r.present_threshold_ms
            << L" ms / " << eff_thresh << L" ms)\r\n";
    }
    oss << L"  " << i18n::tr(i18n::StrId::InspectorLblCaptureWindow) << L" -" << r.window_pre_ms << L" ms / +" << r.window_post_ms << L" ms\r\n";
    const bool report_kernel_degraded = stuttometer::is_kernel_etw_degraded(r);

    oss << L"  " << i18n::tr(i18n::StrId::InspectorLblProviderTier) << L" " << utf8_to_wstring(r.provider_tier)
        << (report_kernel_degraded ? L" [DEGRADED]" : L"")
        << (effective_redact ? L" [REDACTED]" : L"") << L"\r\n";
    oss << L"  " << i18n::tr(i18n::StrId::InspectorLblEventContext) << L" " << utf8_to_wstring(event_context_class_to_string(r.event_context.classification));
    if (r.event_context.classification != EventContextClass::UNCLASSIFIED) {
        oss << L" (" << static_cast<int>(r.event_context.confidence * 100.0 + 0.5) << L"%";
        if (r.event_context.present_mode_changed) {
            oss << L", present-mode shift";
        }
        if (stuttometer::should_suppress_event_context(r.event_context)) {
            oss << L", suppressed";
        }
        oss << L")";
    }
    oss << L"\r\n\r\n";

    if (r.diagnoses.empty()) {
        oss << L"  ------------------------------------------------------------------------------\r\n";
        oss << L"   " << i18n::tr(i18n::StrId::InspectorNoAnomalies) << L"\r\n";
        oss << L"  ------------------------------------------------------------------------------\r\n";
    } else {
        oss << L"  ------------------------------------------------------------------------------\r\n";
        oss << L"   " << i18n::tr(i18n::StrId::InspectorRankedDiagnoses) << L"\r\n";
        oss << L"  ------------------------------------------------------------------------------\r\n";

        const bool redact_details = effective_redact || r.attribution_redacted;

        for (const auto& diag : r.diagnoses) {
            const std::wstring_view hyp_loc = i18n::tr_display_hypothesis(diag.hypothesis);
            const std::wstring hyp_w = !hyp_loc.empty()
                ? std::wstring(hyp_loc)
                : utf8_to_wide(display::hypothesis_display(diag.hypothesis));
            oss << L"   " << i18n::tr_fmt(i18n::StrId::InspectorRankFmt, {std::to_wstring(diag.rank), hyp_w}) << L"\r\n";
            std::wostringstream c_oss;
            c_oss << std::fixed << std::setprecision(1) << (diag.confidence * 100.0);
            oss << L"   " << i18n::tr_fmt(i18n::StrId::InspectorConfidenceFmt, {c_oss.str()}) << L"\r\n";
            const std::string diag_summary = redact_details
                ? redact_diagnosis_summary(r, diag, report_ids)
                : diag.summary;
            oss << L"   " << i18n::tr(i18n::StrId::InspectorSummaryLbl) << L" " << utf8_to_wstring(diag_summary) << L"\r\n\r\n";

            if (!diag.evidence.empty()) {
                oss << L"     " << i18n::tr_fmt(i18n::StrId::InspectorEvidenceHeaderFmt, {std::to_wstring(diag.evidence.size())}) << L"\r\n";
                for (size_t i = 0; i < diag.evidence.size(); ++i) {
                    const auto& ev = diag.evidence[i];
                    const std::string mod_name = redact_details
                        ? get_redacted_module_name(ev.driver_module, true)
                        : ev.driver_module;
                    oss << L"     [" << (i + 1) << L"] " << utf8_to_wstring(ev.event_type) << L" | " << utf8_to_wstring(mod_name);
                    if (ev.duration_us > 0) {
                        oss << L" | " << std::fixed << std::setprecision(2) << (ev.duration_us / 1000.0) << L" ms";
                    }
                    oss << L" | CPU " << static_cast<int>(ev.cpu_core);
                    oss << L" | " << std::showpos << std::fixed << std::setprecision(2) << ev.offset_from_trigger_ms << L" ms" << std::noshowpos;
                    if (!ev.extra_info.empty()) {
                        const std::string extra = redact_details
                            ? mask_sys_tokens_in_text(redact_text_with_ids(ev.extra_info, report_ids))
                            : ev.extra_info;
                        oss << L" | " << utf8_to_wstring(extra);
                    }
                    oss << L"\r\n";
                }
                oss << L"\r\n";
            }
        }
    }

    oss << L"  ------------------------------------------------------------------------------\r\n";
    oss << L"   " << i18n::tr(i18n::StrId::InspectorMetricsHeader) << L"\r\n";
    oss << L"  ------------------------------------------------------------------------------\r\n";
    oss << L"   " << i18n::tr_fmt(i18n::StrId::InspectorTotalEventsFmt, {std::to_wstring(r.total_events)}) << L"\r\n";
    auto fmt_kcount = [](bool active, uint64_t count) -> std::wstring {
        return active ? std::to_wstring(count) : std::wstring(i18n::tr(i18n::StrId::InspectorInactiveTag));
    };
    oss << L"   DPC: " << fmt_kcount(r.provider_context.kernel_dpc_active, r.event_counts.dpc)
        << L" | ISR: " << fmt_kcount(r.provider_context.kernel_dpc_active, r.event_counts.isr)
        << L" | Disk I/O: " << fmt_kcount(r.provider_context.kernel_disk_active, r.event_counts.disk)
        << L" | CSwitch: " << fmt_kcount(r.provider_context.kernel_cswitch_active, r.event_counts.cswitch) << L"\r\n";
    oss << L"   DXGI Present: " << r.event_counts.dxgi << L" | Audio: " << r.event_counts.audio << L"\r\n";
    oss << L"   Buffer Drops: " << r.dropped_events << L" | Upstream Lost: " << r.etw_events_lost << L"\r\n";
    oss << L"   Evictions: " << r.unpaired_evictions << L" | Ins Failures: " << r.insertion_failures << L"\r\n";

    SetWindowTextW(g_h_edit_inspector, oss.str().c_str());
    sync_inspector_scrollbar(g_h_edit_inspector);
    bool can_card = CardRenderer::is_initialized();
    EnableWindow(g_h_btn_export_card, can_card ? TRUE : FALSE);
    EnableWindow(g_h_btn_copy_card, can_card ? TRUE : FALSE);
}

static std::wstring localized_process_name(const StutterRecord& rec) {
    if (rec.report) {
        if (!rec.report->target_process.empty()) {
            return utf8_to_wstring(rec.report->target_process);
        }
        if (rec.report->trigger.target_pid != 0) {
            return L"PID:" + std::to_wstring(rec.report->trigger.target_pid);
        }
        if (rec.report->trigger.source == TriggerSource::AUDIO_GLITCH) {
            return std::wstring(i18n::tr(i18n::StrId::ProcSystemAudio));
        }
        if (rec.report->trigger.source == TriggerSource::DWM_GLITCH) {
            return std::wstring(i18n::tr(i18n::StrId::ProcDesktopDwm));
        }
        return std::wstring(i18n::tr(i18n::StrId::ProcSystemWide));
    }
    if (rec.process_name == "System Audio") return std::wstring(i18n::tr(i18n::StrId::ProcSystemAudio));
    if (rec.process_name == "Desktop (DWM)") return std::wstring(i18n::tr(i18n::StrId::ProcDesktopDwm));
    if (rec.process_name == "System-Wide") return std::wstring(i18n::tr(i18n::StrId::ProcSystemWide));
    return utf8_to_wstring(rec.process_name);
}

static std::wstring localized_trigger_label(const StutterRecord& rec) {
    if (rec.report) {
        const std::string_view src_raw = trigger_source_to_string(rec.report->trigger.source);
        const std::wstring_view src_loc = i18n::tr_display_source(src_raw);
        std::wstring trig = !src_loc.empty()
            ? std::wstring(src_loc)
            : utf8_to_wide(display::trigger_source_display(src_raw));
        if (rec.report->trigger.reason != TriggerReason::NONE &&
            rec.report->trigger.reason != TriggerReason::STATIC_THRESHOLD) {
            const std::string_view rsn_raw = trigger_reason_to_string(rec.report->trigger.reason);
            const std::wstring_view rsn_loc = i18n::tr_display_reason(rsn_raw);
            trig += L" (" + (!rsn_loc.empty()
                ? std::wstring(rsn_loc)
                : utf8_to_wide(display::trigger_reason_display(rsn_raw))) + L")";
        }
        if (rec.report->event_context.classification == EventContextClass::LOADING_SCREEN) {
            trig += i18n::tr(i18n::StrId::TagLoading);
        } else if (rec.report->event_context.classification == EventContextClass::STATE_TRANSITION) {
            trig += i18n::tr(i18n::StrId::TagTransition);
        }
        return trig;
    }
    return utf8_to_wstring(rec.trigger_reason);
}

static std::wstring localized_hypothesis_label(const std::string& raw_hyp) {
    const std::wstring_view loc = i18n::tr_display_hypothesis(raw_hyp);
    if (!loc.empty()) {
        return std::wstring(loc);
    }
    return utf8_to_wide(display::hypothesis_display(raw_hyp));
}

static void insert_record_into_listview(const StutterRecord& rec, int item_index) {
    LVITEMW lvi{};
    lvi.mask = LVIF_TEXT | LVIF_PARAM;
    lvi.iItem = item_index;
    lvi.iSubItem = 0;
    std::wstring id_str = std::to_wstring(rec.id);
    lvi.pszText = id_str.data();
    lvi.lParam = static_cast<LPARAM>(rec.id);

    ListView_InsertItem(g_h_list_stutters, &lvi);

    std::wstring w_time = format_utc_to_local_time(rec.timestamp);
    const bool effective_redact = g_settings_config.redact || (rec.report && rec.report->redacted);
    std::wstring w_proc = effective_redact ? L"[REDACTED]" : localized_process_name(rec);
    std::wstring w_trig = localized_trigger_label(rec);

    std::wstring w_dur;
    if (rec.report && rec.report->trigger.source == TriggerSource::AUDIO_GLITCH) {
        w_dur = i18n::tr_fmt(i18n::StrId::GlitchCountFmt, {std::to_wstring(rec.report->trigger.glitch_count)});
    } else {
        std::wostringstream oss_dur;
        oss_dur << std::fixed << std::setprecision(1) << rec.duration_ms << L" ms";
        w_dur = oss_dur.str();
    }

    std::wstring w_diag = localized_hypothesis_label(rec.top_hypothesis);
    std::wstring w_conf = std::to_wstring(static_cast<int>(rec.confidence * 100.0 + 0.5)) + L"%";

    ListView_SetItemText(g_h_list_stutters, item_index, 1, w_time.data());
    ListView_SetItemText(g_h_list_stutters, item_index, 2, w_proc.data());
    ListView_SetItemText(g_h_list_stutters, item_index, 3, w_trig.data());
    ListView_SetItemText(g_h_list_stutters, item_index, 4, w_dur.data());
    ListView_SetItemText(g_h_list_stutters, item_index, 5, w_diag.data());
    ListView_SetItemText(g_h_list_stutters, item_index, 6, w_conf.data());
}

static int get_stutter_index_from_listview(int lv_item_idx) {
    if (lv_item_idx < 0) return -1;
    LVITEMW lvi{};
    lvi.mask = LVIF_PARAM;
    lvi.iItem = lv_item_idx;
    if (ListView_GetItem(g_h_list_stutters, &lvi)) {
        uint32_t id = static_cast<uint32_t>(lvi.lParam);
        for (size_t i = 0; i < g_stutters.size(); ++i) {
            if (g_stutters[i].id == id) {
                return static_cast<int>(i);
            }
        }
    }
    return -1;
}

static void refresh_stutter_listview() {
    SendMessageW(g_h_list_stutters, WM_SETREDRAW, FALSE, 0);
    ListView_DeleteAllItems(g_h_list_stutters);

    int insert_idx = 0;
    int reselect_lv_idx = -1;
    for (size_t i = 0; i < g_stutters.size(); ++i) {
        const auto& rec = g_stutters[i];
        if (stuttometer::meets_min_severity(rec.severity, g_settings_config.list_severity_filter)) {
            insert_record_into_listview(rec, insert_idx);
            if (g_selected_stutter_index >= 0 && static_cast<size_t>(g_selected_stutter_index) == i) {
                reselect_lv_idx = insert_idx;
            }
            insert_idx++;
        }
    }

    if (reselect_lv_idx >= 0) {
        ListView_SetItemState(g_h_list_stutters, reselect_lv_idx, LVIS_SELECTED | LVIS_FOCUSED, LVIS_SELECTED | LVIS_FOCUSED);
        ListView_EnsureVisible(g_h_list_stutters, reselect_lv_idx, FALSE);
    } else {
        g_selected_stutter_index = -1;
        update_inspector(-1);
        invalidate_inspector_header(g_hwnd_main);
    }

    SendMessageW(g_h_list_stutters, WM_SETREDRAW, TRUE, 0);
    InvalidateRect(g_h_list_stutters, NULL, TRUE);
}

// Insert new report item into UI
static void handle_new_report(
    std::unique_ptr<DiagnosticReport> report,
    std::vector<EtwEventRecord> raw_window = {}
) {
    if (!report) return;

    StutterRecord rec{};
    rec.id = g_next_stutter_id++;
    rec.timestamp = report->timestamp_utc;
    if (!report->target_process.empty()) {
        rec.process_name = report->target_process;
    } else if (report->trigger.target_pid != 0) {
        rec.process_name = "PID:" + std::to_string(report->trigger.target_pid);
    } else if (report->trigger.source == TriggerSource::AUDIO_GLITCH) {
        rec.process_name = "System Audio";
    } else if (report->trigger.source == TriggerSource::DWM_GLITCH) {
        rec.process_name = "Desktop (DWM)";
    } else {
        rec.process_name = "System-Wide";
    }
    std::string trig_str = std::string(display::trigger_source_display(trigger_source_to_string(report->trigger.source)));
    if (report->trigger.reason != TriggerReason::NONE && report->trigger.reason != TriggerReason::STATIC_THRESHOLD) {
        trig_str += " (" + std::string(display::trigger_reason_display(trigger_reason_to_string(report->trigger.reason))) + ")";
    }
    if (report->event_context.classification == EventContextClass::LOADING_SCREEN) {
        trig_str += " [Loading]";
    } else if (report->event_context.classification == EventContextClass::STATE_TRANSITION) {
        trig_str += " [Transition]";
    }
    rec.trigger_reason = trig_str;
    rec.duration_ms = report->trigger.duration_ms;

    if (!report->diagnoses.empty()) {
        rec.top_hypothesis = report->diagnoses[0].hypothesis;
        rec.confidence = report->diagnoses[0].confidence;
    } else {
        rec.top_hypothesis = "none";
        rec.confidence = 0.0;
    }

    if (report->trigger.source == TriggerSource::AUDIO_GLITCH) {
        g_session_audio_count++;
    } else {
        g_session_stutter_count++;
    }

    const double vblank_ref = (report->hardware_vblank_ms > 0.0)
        ? report->hardware_vblank_ms
        : report->present_threshold_ms;
    rec.severity = stuttometer::classify_severity(report->trigger, vblank_ref, report->configured_warn_ratio);
    rec.report = std::move(report);
    rec.raw_window = std::move(raw_window);
    g_stutters.push_back(std::move(rec));

    // Retain raw event windows for up to 8 newest reports and at most 16 MiB total
    // so full-tier event storms cannot bloat GUI working set; cleared windows export
    // as raw_coverage: "none".
    constexpr size_t MAX_RETAINED_RAW_WINDOWS = 8;
    constexpr size_t MAX_RETAINED_RAW_BYTES = 16ULL * 1024ULL * 1024ULL;
    size_t retained_windows = 0;
    size_t retained_bytes = 0;
    for (auto it = g_stutters.rbegin(); it != g_stutters.rend(); ++it) {
        if (it->raw_window.empty()) {
            continue;
        }
        const size_t win_bytes = it->raw_window.size() * sizeof(EtwEventRecord);
        if (retained_windows < MAX_RETAINED_RAW_WINDOWS &&
            retained_bytes + win_bytes <= MAX_RETAINED_RAW_BYTES) {
            ++retained_windows;
            retained_bytes += win_bytes;
        } else {
            std::vector<EtwEventRecord>().swap(it->raw_window);
        }
    }

    constexpr size_t MAX_STUTTER_HISTORY = 500;
    if (g_stutters.size() > MAX_STUTTER_HISTORY) {
        uint32_t popped_id = g_stutters.front().id;

        // Delete ListView item 0 BEFORE popping g_stutters and re-query selection (A-53)
        LVITEMW lvi{};
        lvi.mask = LVIF_PARAM;
        lvi.iItem = 0;
        if (ListView_GetItem(g_h_list_stutters, &lvi) && static_cast<uint32_t>(lvi.lParam) == popped_id) {
            ListView_DeleteItem(g_h_list_stutters, 0);
        }

        g_stutters.pop_front();

        if (g_selected_stutter_index > 0) {
            --g_selected_stutter_index;
        } else if (g_selected_stutter_index == 0) {
            g_selected_stutter_index = -1;
            update_inspector(-1);
            invalidate_inspector_header(g_hwnd_main);
        }
    }

    const auto& last_rec = g_stutters.back();
    const bool passes_filter = stuttometer::meets_min_severity(last_rec.severity, g_settings_config.list_severity_filter);

    g_has_received_data = true;

    if (passes_filter) {
        int new_lv_index = ListView_GetItemCount(g_h_list_stutters);
        const int prev_lv_sel = ListView_GetNextItem(g_h_list_stutters, -1, LVNI_SELECTED);
        insert_record_into_listview(last_rec, new_lv_index);

        const bool has_multi_sel = (ListView_GetSelectedCount(g_h_list_stutters) > 1);
        const bool should_follow = !has_multi_sel &&
                                   (prev_lv_sel < 0 || prev_lv_sel == new_lv_index - 1);
        if (should_follow) {
            ListView_SetItemState(g_h_list_stutters, -1, 0, LVIS_SELECTED);
            ListView_SetItemState(g_h_list_stutters, new_lv_index, LVIS_SELECTED | LVIS_FOCUSED, LVIS_SELECTED | LVIS_FOCUSED);
            ListView_EnsureVisible(g_h_list_stutters, new_lv_index, FALSE);
            g_selected_stutter_index = static_cast<int>(g_stutters.size() - 1);
            update_inspector(g_selected_stutter_index);
            invalidate_inspector_header(g_hwnd_main);
        }
    }

    update_clear_button_state();
    update_metrics_text();

    invalidate_status_pill(g_hwnd_main);
    invalidate_telemetry_badge(g_hwnd_main);
}

static void update_clear_button_state() {
    bool is_idle = (g_current_session_state == GuiSessionState::IDLE);
    bool has_logs = false;
    {
        std::lock_guard<std::mutex> lock(g_engine_logs_mutex);
        has_logs = !g_engine_logs.empty();
    }
    bool has_data = g_has_received_data || !g_stutters.empty() || has_logs || g_degraded_banner_active;
    EnableWindow(g_h_btn_clear, (is_idle && has_data) ? TRUE : FALSE);
    BOOL has_stutters = !g_stutters.empty() ? TRUE : FALSE;
    if (g_h_btn_export) EnableWindow(g_h_btn_export, has_stutters);
    if (g_h_btn_copy) EnableWindow(g_h_btn_copy, has_stutters);
}

// Clear history with explicit ListView invalidation
static void clear_stutter_history() {
    ListView_DeleteAllItems(g_h_list_stutters);
    g_stutters.clear();
    {
        std::lock_guard<std::mutex> lock(g_engine_logs_mutex);
        g_engine_logs.clear();
    }
    g_has_received_data = false;
    g_selected_stutter_index = -1;
    g_next_stutter_id = 1;
    g_session_stutter_count = 0;
    g_session_audio_count = 0;
    g_capture_start_tick = 0;
    g_capture_elapsed_seconds = 0;
    const bool had_degraded_banner = g_degraded_banner_active;
    g_degraded_banner_active = false;
    g_degraded_banner_text.clear();
    reset_osd_aggregation_state();
    g_osd_toast.hide();
    if (g_controller) {
        g_controller->clear_degraded_state();
    }
    if (g_current_session_state == GuiSessionState::IDLE) {
        refresh_status_text_for_state(GuiSessionState::IDLE);
    }
    if (had_degraded_banner && g_hwnd_main) {
        relayout_main_window();
    }
    if (g_controller) {
        auto bench = g_controller->get_session_benchmark();
        if (bench) {
            if (g_controller->is_capturing()) {
                bench->reset();
                g_controller->notify_gui_activated();
            } else {
                bench->retarget(0);
            }
        }
    }
    update_metrics_text();
    update_inspector(-1);
    update_clear_button_state();
    InvalidateRect(g_h_list_stutters, NULL, TRUE);
    InvalidateRect(g_hwnd_main, NULL, FALSE);
}

// Populate Process Combobox
static void handle_processes_updated(std::unique_ptr<ProcessList> procs) {
    if (!procs) return;

    static std::string s_last_browsed_seen;
    bool browsed_changed = (g_browsed_target_process_name != s_last_browsed_seen);
    s_last_browsed_seen = g_browsed_target_process_name;

    if (*procs == g_cached_processes && !browsed_changed) {
        return; // List is identical, zero UI churn or listbox flicker
    }

    bool same_identities = (procs->size() == g_cached_processes.size());
    if (same_identities) {
        for (size_t i = 0; i < procs->size(); ++i) {
            if ((*procs)[i].pid != g_cached_processes[i].pid || (*procs)[i].name != g_cached_processes[i].name) {
                same_identities = false;
                break;
            }
        }
    }

    if (same_identities && !browsed_changed) {
        int cur_sel = static_cast<int>(SendMessageW(g_h_combo_process, CB_GETCURSEL, 0, 0));
        int count = static_cast<int>(SendMessageW(g_h_combo_process, CB_GETCOUNT, 0, 0));
        for (size_t i = 0; i < procs->size(); ++i) {
            const auto& p = (*procs)[i];
            if (p.window_title != g_cached_processes[i].window_title) {
                g_cached_processes[i].window_title = p.window_title;
                std::wstring item_str = p.name + (p.window_title.empty() ? L"" : L" (" + p.window_title.substr(0, 24) + L")");
                int item_idx = CB_ERR;
                for (int row = 0; row < count; ++row) {
                    if (SendMessageW(g_h_combo_process, CB_GETITEMDATA, row, 0) == static_cast<LRESULT>(i)) {
                        item_idx = row;
                        break;
                    }
                }
                if (item_idx != CB_ERR) {
                    SendMessageW(g_h_combo_process, CB_DELETESTRING, item_idx, 0);
                    SendMessageW(g_h_combo_process, CB_INSERTSTRING, item_idx, reinterpret_cast<LPARAM>(item_str.c_str()));
                    SendMessageW(g_h_combo_process, CB_SETITEMDATA, item_idx, static_cast<LPARAM>(i));
                }
            }
        }
        if (cur_sel != CB_ERR) {
            SendMessageW(g_h_combo_process, CB_SETCURSEL, static_cast<WPARAM>(cur_sel), 0);
        }
        return;
    }

    std::wstring selected_proc_name;
    int cur_sel = static_cast<int>(SendMessageW(g_h_combo_process, CB_GETCURSEL, 0, 0));
    if (cur_sel > 0) {
        LRESULT data = SendMessageW(g_h_combo_process, CB_GETITEMDATA, cur_sel, 0);
        if (data >= 0 && data < static_cast<LRESULT>(g_cached_processes.size())) {
            selected_proc_name = g_cached_processes[data].name;
        }
    }

    g_cached_processes = *procs;

    SendMessageW(g_h_combo_process, CB_RESETCONTENT, 0, 0);
    int all_idx = static_cast<int>(SendMessageW(g_h_combo_process, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(i18n::tr(i18n::StrId::ProcessAllSystemWide).data())));
    SendMessageW(g_h_combo_process, CB_SETITEMDATA, all_idx, static_cast<LPARAM>(-1));

    // Synthetic entry insertion if browsed target is set and not currently running
    int synth_idx = CB_ERR;
    if (!g_browsed_target_process_name.empty()) {
        std::wstring browsed_w = utf8_to_wstring(g_browsed_target_process_name);
        bool match_exists = false;
        for (const auto& p : g_cached_processes) {
            if (_wcsicmp(p.name.c_str(), browsed_w.c_str()) == 0) {
                match_exists = true;
                break;
            }
        }
        if (!match_exists) {
            synth_idx = static_cast<int>(SendMessageW(g_h_combo_process, CB_ADDSTRING, 0,
                                         reinterpret_cast<LPARAM>(browsed_w.c_str())));
            SendMessageW(g_h_combo_process, CB_SETITEMDATA, synth_idx, static_cast<LPARAM>(-2));
        }
    }

    std::wstring last_target_w = utf8_to_wstring(g_settings_last_target_process);
    std::wstring browsed_w = utf8_to_wstring(g_browsed_target_process_name);
    int found_idx = CB_ERR;
    for (size_t i = 0; i < g_cached_processes.size(); ++i) {
        const auto& p = g_cached_processes[i];
        std::wstring item = p.name;
        if (!p.window_title.empty()) {
            item += L" (" + p.window_title.substr(0, 24) + L")";
        }
        int item_idx = static_cast<int>(SendMessageW(g_h_combo_process, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(item.c_str())));
        SendMessageW(g_h_combo_process, CB_SETITEMDATA, item_idx, static_cast<LPARAM>(i));

        if (!browsed_w.empty() && _wcsicmp(p.name.c_str(), browsed_w.c_str()) == 0) {
            found_idx = item_idx;
        } else if (browsed_w.empty() && found_idx == CB_ERR && !selected_proc_name.empty() && _wcsicmp(p.name.c_str(), selected_proc_name.c_str()) == 0) {
            found_idx = item_idx;
        } else if (browsed_w.empty() && found_idx == CB_ERR && !last_target_w.empty() && _wcsicmp(p.name.c_str(), last_target_w.c_str()) == 0) {
            found_idx = item_idx;
        }
    }

    if (found_idx != CB_ERR) {
        SendMessageW(g_h_combo_process, CB_SETCURSEL, static_cast<WPARAM>(found_idx), 0);
        if (g_controller && g_controller->is_capturing() && !g_settings_last_target_process.empty()) {
            auto cfg = read_gui_config();
            latch_armed_target(cfg);
            g_controller->update_target_filter(cfg.target_pid, cfg.target_process_name);
        }
    } else if (synth_idx != CB_ERR) {
        SendMessageW(g_h_combo_process, CB_SETCURSEL, static_cast<WPARAM>(synth_idx), 0);
    } else {
        SendMessageW(g_h_combo_process, CB_SETCURSEL, 0, 0);
    }
    g_settings_last_target_process.clear();
    InvalidateRect(g_h_combo_process, NULL, TRUE);

    // If the dropdown list is currently dropped open, dynamically resize the listbox window
    // so no black unpainted gap or incorrect scroll height remains
    if (SendMessageW(g_h_combo_process, CB_GETDROPPEDSTATE, 0, 0)) {
        COMBOBOXINFO cbi = { sizeof(COMBOBOXINFO) };
        if (GetComboBoxInfo(g_h_combo_process, &cbi) && cbi.hwndList && IsWindow(cbi.hwndList)) {
            RECT rc_list;
            GetWindowRect(cbi.hwndList, &rc_list);
            int item_h = static_cast<int>(SendMessageW(g_h_combo_process, CB_GETITEMHEIGHT, 0, 0));
            if (item_h <= 0) item_h = scale_dpi(22);
            int total_items = static_cast<int>(SendMessageW(g_h_combo_process, CB_GETCOUNT, 0, 0));
            int max_visible = 10;
            int visible_items = (total_items > max_visible) ? max_visible : total_items;
            int new_h = visible_items * item_h + scale_dpi(2);
            SetWindowPos(cbi.hwndList, NULL, 0, 0, rc_list.right - rc_list.left, new_h,
                         SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
            InvalidateRect(cbi.hwndList, NULL, TRUE);
        }
    }
}

// Update session state
static std::wstring format_etw_banner_reason(uint32_t win32_err, bool is_elevated = true, std::string_view ac_hint = {}) {
    return i18n::format_etw_error_localized(win32_err, is_elevated, ac_hint);
}

static void sync_degraded_banner_from_controller(GuiSessionState state) {
    if (state == GuiSessionState::STARTING) {
        g_degraded_banner_active = false;
        g_degraded_banner_text.clear();
        return;
    }

    if (state == GuiSessionState::IDLE && g_controller && g_controller->last_start_failed()) {
        const uint32_t uerr = g_controller->last_user_start_error();
        const uint32_t kerr = g_controller->last_kernel_start_error();
        const uint32_t primary_err = (uerr != 0) ? uerr : kerr;
        const bool is_elev = g_controller->last_start_was_elevated();
        const std::string ac_hint = g_controller->last_anticheat_driver_hint();
        const std::wstring reason = (primary_err != 0)
            ? format_etw_banner_reason(primary_err, is_elev, ac_hint)
            : std::wstring(i18n::tr(i18n::StrId::Unknown));
        g_degraded_banner_active = true;
        g_degraded_banner_text = i18n::tr_fmt(
            i18n::StrId::BannerCaptureFailedFmt,
            {reason});
        return;
    }

    const bool show_kernel_deg =
        (g_controller && g_controller->session_degraded_kernel()) ||
        (state == GuiSessionState::DEGRADED_USER_ONLY);
    const bool show_user_deg =
        (g_controller && g_controller->session_degraded_user()) ||
        (state == GuiSessionState::DEGRADED_KERNEL_ONLY);

    const bool show_prewarm_err =
        (state == GuiSessionState::IDLE && g_controller && !g_controller->last_start_failed() && g_controller->prewarm_failed());

    if (show_prewarm_err) {
        const uint32_t uerr = g_controller->prewarm_user_error();
        const uint32_t kerr = g_controller->prewarm_kernel_error();
        const uint32_t primary_err = (uerr != 0) ? uerr : kerr;
        const bool is_elev = is_running_as_admin();
        const std::string ac_hint = g_controller->prewarm_anticheat_driver_hint();
        const std::wstring reason = (primary_err != 0)
            ? format_etw_banner_reason(primary_err, is_elev, ac_hint)
            : std::wstring(i18n::tr(i18n::StrId::Unknown));
        g_degraded_banner_active = true;
        g_degraded_banner_text = i18n::tr_fmt(
            i18n::StrId::BannerPrewarmUnavailableFmt,
            {reason});
    } else if (show_kernel_deg) {
        const uint32_t kerr = g_controller ? g_controller->last_kernel_start_error() : 0;
        const bool is_elev = g_controller ? g_controller->last_start_was_elevated() : true;
        const std::string ac_hint = g_controller ? g_controller->last_anticheat_driver_hint() : std::string{};
        g_degraded_banner_active = true;
        if (kerr != 0) {
            g_degraded_banner_text = i18n::tr_fmt(
                i18n::StrId::BannerKernelInactiveFmt,
                {format_etw_banner_reason(kerr, is_elev, ac_hint)});
        } else {
            g_degraded_banner_text = std::wstring(i18n::tr(i18n::StrId::LogKernelDegraded));
        }
    } else if (show_user_deg) {
        const uint32_t uerr = g_controller ? g_controller->last_user_start_error() : 0;
        const bool is_elev = g_controller ? g_controller->last_start_was_elevated() : true;
        const std::string ac_hint = g_controller ? g_controller->last_anticheat_driver_hint() : std::string{};
        g_degraded_banner_active = true;
        if (uerr != 0) {
            g_degraded_banner_text = i18n::tr_fmt(
                i18n::StrId::BannerUserInactiveFmt,
                {format_etw_banner_reason(uerr, is_elev, ac_hint)});
        } else {
            g_degraded_banner_text = std::wstring(i18n::tr(i18n::StrId::LogUserDegraded));
        }
    } else {
        g_degraded_banner_active = false;
        g_degraded_banner_text.clear();
    }
}

static void update_session_ui_state(GuiSessionState state) {
    GuiSessionState prev_state = g_current_session_state;
    g_current_session_state = state;

    const bool startup_failed = (state == GuiSessionState::IDLE &&
                                 prev_state == GuiSessionState::STARTING &&
                                 !g_session_ever_running);

    if (state == GuiSessionState::STARTING) {
        g_session_ever_running = false;
    } else if (state == GuiSessionState::RUNNING ||
               state == GuiSessionState::DEGRADED_USER_ONLY ||
               state == GuiSessionState::DEGRADED_KERNEL_ONLY) {
        g_session_ever_running = true;
    }

    // Play non-blocking synthesized audible confirmation cue if sound cues are enabled
    if (g_sound_cues_enabled) {
        if ((state == GuiSessionState::RUNNING || state == GuiSessionState::DEGRADED_USER_ONLY || state == GuiSessionState::DEGRADED_KERNEL_ONLY) &&
            (prev_state == GuiSessionState::IDLE || prev_state == GuiSessionState::STARTING)) {
            play_capture_sound(true);
        } else if (state == GuiSessionState::IDLE && prev_state != GuiSessionState::IDLE && !startup_failed) {
            play_capture_sound(false);
        }
    }

    if (state == GuiSessionState::STARTING) {
        // Always reset per-capture counters when entering STARTING (including rapid Stop -> Start).
        g_capture_start_tick = GetTickCount64();
        g_capture_elapsed_seconds = 0;
        g_session_stutter_count = 0;
        g_session_audio_count = 0;
        g_session_ever_running = false;
        reset_osd_aggregation_state();
        update_metrics_text();
    } else if (state == GuiSessionState::RUNNING || state == GuiSessionState::DEGRADED_USER_ONLY || state == GuiSessionState::DEGRADED_KERNEL_ONLY) {
        if (g_capture_start_tick == 0) {
            g_capture_start_tick = GetTickCount64();
            g_capture_elapsed_seconds = 0;
            g_session_stutter_count = 0;
            g_session_audio_count = 0;
            reset_osd_aggregation_state();
            update_metrics_text();
        }
    } else if (state == GuiSessionState::IDLE || state == GuiSessionState::STOPPING) {
        if (!startup_failed) {
            // If capture was manually stopped while actively attached, latch playtime
            if (g_target_attach_tick != 0) {
                g_capture_elapsed_seconds = (GetTickCount64() - g_target_attach_tick) / 1000;
                g_target_attach_tick = 0;
            } else if (g_capture_start_tick != 0 && g_capture_elapsed_seconds == 0 && g_armed_target_name.empty()) {
                // System-wide ("All Processes") manual stop: latch from session start
                g_capture_elapsed_seconds = (GetTickCount64() - g_capture_start_tick) / 1000;
            }
        } else {
            g_target_attach_tick = 0;
            g_capture_elapsed_seconds = 0;
        }
        g_capture_start_tick = 0;
        reset_osd_aggregation_state();
        g_osd_toast.hide();
        update_metrics_text();
    }

    if (g_h_btn_session_summary) {
        EnableWindow(g_h_btn_session_summary, TRUE);
    }

    if (state == GuiSessionState::IDLE) {
        g_is_target_waiting = false;
        g_target_attach_tick = 0;
        g_armed_target_name.clear();
        g_session_ever_running = false;
    }

    const bool prev_banner_active = g_degraded_banner_active;
    sync_degraded_banner_from_controller(state);

    switch (state) {
        case GuiSessionState::IDLE:
            EnableWindow(g_h_btn_start, TRUE);
            EnableWindow(g_h_btn_stop, FALSE);
            EnableWindow(g_h_btn_settings, TRUE);
            EnableWindow(g_h_combo_process, TRUE);
            EnableWindow(g_h_btn_browse_target, TRUE);
            break;

        case GuiSessionState::STARTING:
            EnableWindow(g_h_btn_start, FALSE);
            EnableWindow(g_h_btn_stop, FALSE);
            EnableWindow(g_h_btn_settings, FALSE);
            EnableWindow(g_h_combo_process, FALSE);
            EnableWindow(g_h_btn_browse_target, FALSE);
            break;

        case GuiSessionState::RUNNING:
        case GuiSessionState::DEGRADED_USER_ONLY:
        case GuiSessionState::DEGRADED_KERNEL_ONLY:
            EnableWindow(g_h_btn_start, FALSE);
            EnableWindow(g_h_btn_stop, TRUE);
            EnableWindow(g_h_btn_settings, FALSE);
            EnableWindow(g_h_combo_process, FALSE);
            EnableWindow(g_h_btn_browse_target, FALSE);
            break;

        case GuiSessionState::STOPPING:
            EnableWindow(g_h_btn_start, FALSE);
            EnableWindow(g_h_btn_stop, FALSE);
            EnableWindow(g_h_btn_settings, FALSE);
            EnableWindow(g_h_combo_process, FALSE);
            EnableWindow(g_h_btn_browse_target, FALSE);
            break;
    }

    refresh_status_text_for_state(state);

    if (prev_banner_active != g_degraded_banner_active && g_hwnd_main) {
        relayout_main_window();
    }

    update_clear_button_state();
    if (g_h_list_stutters && ListView_GetItemCount(g_h_list_stutters) == 0) {
        InvalidateRect(g_h_list_stutters, NULL, TRUE);
    }
    InvalidateRect(g_hwnd_main, NULL, FALSE);
}

static void latch_armed_target(const GuiConfig& cfg) {
    g_armed_target_name = cfg.target_process_name;
    g_is_target_waiting = (cfg.target_pid == 0 && !cfg.target_process_name.empty());
    g_target_attach_tick = (cfg.target_pid != 0) ? GetTickCount64() : 0;
}

// Auto-fit ListView Column Widths
static void auto_fit_listview_columns(HWND hList, int list_width) {
    if (!hList || list_width <= 0) return;

    const int col_id_w     = scale_dpi(42);
    const int col_time_w   = scale_dpi(105);
    const int col_proc_w   = scale_dpi(145);
    const int col_trig_w   = scale_dpi(175);
    const int col_dur_w    = scale_dpi(105);
    const int col_conf_w   = scale_dpi(90);

    int total_fixed = col_id_w + col_time_w + col_proc_w + col_trig_w + col_dur_w + col_conf_w;
    UINT list_dpi = GetDpiForWindow(hList);
    if (list_dpi == 0) list_dpi = g_current_dpi ? g_current_dpi : 96;
    int scrollbar_w = GetSystemMetricsForDpi(SM_CXVSCROLL, list_dpi);
    int col_diag_w = std::max(scale_dpi(200), list_width - total_fixed - scrollbar_w - scale_dpi(4));

    ListView_SetColumnWidth(hList, 0, col_id_w);
    ListView_SetColumnWidth(hList, 1, col_time_w);
    ListView_SetColumnWidth(hList, 2, col_proc_w);
    ListView_SetColumnWidth(hList, 3, col_trig_w);
    ListView_SetColumnWidth(hList, 4, col_dur_w);
    ListView_SetColumnWidth(hList, 5, col_diag_w);
    ListView_SetColumnWidth(hList, 6, col_conf_w);
}

// Layout child controls with strict DPI scaling and dynamic sizing
static void layout_controls(HWND hwnd, int width, int height) {
    int min_w = scale_dpi(1000);
    int min_h = scale_dpi(640);
    if (width < min_w) width = min_w;
    if (height < min_h) height = min_h;

    const int margin = scale_dpi(16);

    // 1. Row 1: Target & Secondary Windows (Y: 0, Height: 46)
    const int hdr_h = scale_dpi(46);
    const int ctrl_h = scale_dpi(26);
    const int ctrl_y = (hdr_h - ctrl_h) / 2;

    int x = margin;
    const int lbl_target_w = (std::max)(scale_dpi(46), measure_ui_bold_text_width(hwnd, i18n::tr(i18n::StrId::LblTargetProcess), 46));
    const int combo_proc_w = scale_dpi(210);
    const int btn_browse_w = scale_dpi(70);

    MoveWindow(g_h_lbl_target, x, ctrl_y, lbl_target_w, ctrl_h, TRUE);
    x += lbl_target_w + scale_dpi(8);
    MoveWindow(g_h_combo_process, x, ctrl_y + scale_dpi(1), combo_proc_w, scale_dpi(250), TRUE);
    x += combo_proc_w + scale_dpi(6);
    MoveWindow(g_h_btn_browse_target, x, ctrl_y + scale_dpi(1), btn_browse_w, scale_dpi(24), TRUE);

    const int btn_set_w = scale_dpi(96);
    const int btn_hdr_h = scale_dpi(28);
    const int btn_hdr_y = (hdr_h - btn_hdr_h) / 2;
    const int btn_set_x = width - margin - btn_set_w;
    MoveWindow(g_h_btn_settings, btn_set_x, btn_hdr_y, btn_set_w, btn_hdr_h, TRUE);

    const int btn_sum_w = scale_dpi(135);
    const int btn_sum_x = btn_set_x - scale_dpi(8) - btn_sum_w;
    MoveWindow(g_h_btn_session_summary, btn_sum_x, btn_hdr_y, btn_sum_w, btn_hdr_h, TRUE);

    // 2. Row 2: Capture Actions (left) & Filter + Detection Readout (right)
    const int act_y = hdr_h + scale_dpi(10);
    const int act_h = scale_dpi(28);
    int bx = margin;
    const int btn_w = scale_dpi(76);
    const int btn_gap = scale_dpi(8);

    MoveWindow(g_h_btn_start, bx, act_y, btn_w, act_h, TRUE);
    bx += btn_w + btn_gap;
    MoveWindow(g_h_btn_stop, bx, act_y, btn_w, act_h, TRUE);
    bx += btn_w + btn_gap;
    MoveWindow(g_h_btn_clear, bx, act_y, btn_w, act_h, TRUE);

    const int mode_w = get_trigger_mode_text_width(hwnd);
    const int combo_filter_w = scale_dpi(160);
    const int lbl_sev_w = (std::max)(scale_dpi(40), measure_ui_bold_text_width(hwnd, i18n::tr(i18n::StrId::LblSeverityFilter), 40));
    const int sev_combo_x = width - margin - mode_w - scale_dpi(14) - combo_filter_w;
    const int sev_lbl_x = sev_combo_x - scale_dpi(6) - lbl_sev_w;
    MoveWindow(g_h_lbl_sev_filter, sev_lbl_x, act_y + scale_dpi(1), lbl_sev_w, ctrl_h, TRUE);
    MoveWindow(g_h_combo_sev_filter, sev_combo_x, act_y + scale_dpi(2), combo_filter_w, scale_dpi(150), TRUE);

    // 3. Optional Degraded Banner + Stutter Events Table (Full-Bleed) & Diagnostic Inspector
    const int status_bar_h = scale_dpi(26);
    const int degraded_bar_h = g_degraded_banner_active ? scale_dpi(28) : 0;
    const int content_top = act_y + act_h + scale_dpi(10) + degraded_bar_h;
    const int content_bottom = height - status_bar_h;
    const int total_avail = content_bottom - content_top;

    const int min_table_h = scale_dpi(110);
    const int min_insp_h = scale_dpi(150);

    int list_h = (total_avail * 44) / 100;
    if (list_h < min_table_h) list_h = min_table_h;

    MoveWindow(g_h_list_stutters, 0, content_top, width, list_h, TRUE);
    auto_fit_listview_columns(g_h_list_stutters, width);

    // Inspector Section (Full-Bleed Header + Body)
    int insp_y = content_top + list_h;
    int insp_h = content_bottom - insp_y;
    if (insp_h < min_insp_h) insp_h = min_insp_h;

    const int insp_hdr_h = scale_dpi(34);
    const int btn_quick_w = scale_dpi(96);
    const int btn_quick_h = scale_dpi(24);
    const int btn_quick_y = insp_y + (insp_hdr_h - btn_quick_h) / 2;
    const int btn_pair_gap = scale_dpi(4);
    const int group_gap = scale_dpi(10);

    int btn_exp_card_x = width - margin - btn_quick_w;
    int btn_cpy_card_x = btn_exp_card_x - btn_pair_gap - btn_quick_w;
    int btn_exp_json_x = btn_cpy_card_x - group_gap - btn_quick_w;
    int btn_cpy_json_x = btn_exp_json_x - btn_pair_gap - btn_quick_w;

    MoveWindow(g_h_btn_export_card, btn_exp_card_x, btn_quick_y, btn_quick_w, btn_quick_h, TRUE);
    MoveWindow(g_h_btn_copy_card, btn_cpy_card_x, btn_quick_y, btn_quick_w, btn_quick_h, TRUE);
    MoveWindow(g_h_btn_export, btn_exp_json_x, btn_quick_y, btn_quick_w, btn_quick_h, TRUE);
    MoveWindow(g_h_btn_copy, btn_cpy_json_x, btn_quick_y, btn_quick_w, btn_quick_h, TRUE);

    MoveWindow(g_h_edit_inspector, 0, insp_y + insp_hdr_h, width, insp_h - insp_hdr_h, TRUE);
    sync_inspector_scrollbar(g_h_edit_inspector);
}

// Window Procedure
LRESULT CALLBACK MainWindowProc(HWND hwnd, UINT uMsg, WPARAM wParam, LPARAM lParam) {
    switch (uMsg) {
        // INTENTIONAL DESIGN DECISION: Fixed Window Dimensions
        // The GUI uses a carefully crafted, high-density dashboard layout. Window resizing is 
        // deliberately locked to the exact DPI- and UI-scale-adjusted base size (1020x660 @ 96 DPI, 1.0x)
        // using ptMinTrackSize and ptMaxTrackSize to prevent layout distortion and maintain pixel-perfect aesthetics.
        case WM_GETMINMAXINFO: {
            LPMINMAXINFO mmi = (LPMINMAXINFO)lParam;
            UINT dpi = GetDpiForWindow(hwnd);
            if (dpi == 0) dpi = 96;
            int base_w = scale_px(MAIN_BASE_CLIENT_W, dpi);
            int base_h = scale_px(MAIN_BASE_CLIENT_H, dpi);
            RECT rc = { 0, 0, base_w, base_h };
            DWORD dwStyle = (DWORD)GetWindowLongPtrW(hwnd, GWL_STYLE);
            DWORD dwExStyle = (DWORD)GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
            AdjustWindowRectExForDpi(&rc, dwStyle, FALSE, dwExStyle, dpi);
            int win_w = rc.right - rc.left;
            int win_h = rc.bottom - rc.top;
            mmi->ptMinTrackSize.x = win_w;
            mmi->ptMinTrackSize.y = win_h;
            mmi->ptMaxTrackSize.x = win_w;
            mmi->ptMaxTrackSize.y = win_h;
            return 0;
        }

        case WM_LBUTTONDOWN: {
            if (GetFocus() != hwnd) {
                SetFocus(hwnd);
            }
            break;
        }

        case WM_ERASEBKGND:
            return 1; // Double buffering handled cleanly in WM_PAINT

        case WM_CREATE: {
            g_hwnd_main = hwnd;
            apply_window_dark_titlebar(hwnd);
            apply_control_dark_theme(hwnd);

            // Initialize GDI Theme Cache
            g_theme.init();

            // Initialize DPI and Fonts
            UINT init_dpi = GetDpiForWindow(hwnd);
            if (init_dpi == 0) init_dpi = 96;
            update_fonts_for_dpi(init_dpi);

            g_controller = std::make_unique<GuiController>(hwnd);

            // Header Settings Button
            g_h_btn_settings = CreateWindowExW(0, L"BUTTON", i18n::tr(i18n::StrId::BtnSettings).data(), WS_CHILD | WS_VISIBLE | BS_OWNERDRAW, 0, 0, 0, 0, hwnd, (HMENU)(INT_PTR)IDC_BTN_SETTINGS, NULL, NULL);
            SetPropW(g_h_btn_settings, L"BtnStyle", reinterpret_cast<HANDLE>(BtnStyle::SecondarySlate));
            SendMessageW(g_h_btn_settings, WM_SETFONT, (WPARAM)g_font_ui_bold, TRUE);
            SetPropW(g_h_btn_settings, L"OnHeader", reinterpret_cast<HANDLE>(1));
            SetWindowSubclass(g_h_btn_settings, DarkButtonSubclassProc, IDC_BTN_SETTINGS, 0);

            // Header Session Summary Button
            g_h_btn_session_summary = CreateWindowExW(0, L"BUTTON", i18n::tr(i18n::StrId::BtnBenchmark).data(), WS_CHILD | WS_VISIBLE | BS_OWNERDRAW, 0, 0, 0, 0, hwnd, (HMENU)(INT_PTR)IDC_BTN_SESSION_SUMMARY, NULL, NULL);
            SetPropW(g_h_btn_session_summary, L"BtnStyle", reinterpret_cast<HANDLE>(BtnStyle::SecondarySlate));
            SetPropW(g_h_btn_session_summary, L"OnHeader", reinterpret_cast<HANDLE>(1));
            SendMessageW(g_h_btn_session_summary, WM_SETFONT, (WPARAM)g_font_ui_bold, TRUE);
            SetWindowSubclass(g_h_btn_session_summary, DarkButtonSubclassProc, IDC_BTN_SESSION_SUMMARY, 0);

            // Configuration Controls
            g_h_lbl_target = CreateWindowExW(0, L"STATIC", i18n::tr(i18n::StrId::LblTargetProcess).data(), WS_CHILD | WS_VISIBLE | SS_CENTERIMAGE, 0, 0, 0, 0, hwnd, NULL, NULL, NULL);
            SendMessageW(g_h_lbl_target, WM_SETFONT, (WPARAM)g_font_ui_bold, TRUE);
            apply_control_dark_theme(g_h_lbl_target);

            g_h_combo_process = CreateWindowExW(0, L"COMBOBOX", L"", WS_CHILD | WS_VISIBLE | CBS_DROPDOWNLIST | WS_VSCROLL, 0, 0, scale_dpi(185), scale_dpi(250), hwnd, (HMENU)(INT_PTR)IDC_COMBO_PROCESS, NULL, NULL);
            SetPropW(g_h_combo_process, L"OnHeader", reinterpret_cast<HANDLE>(1));
            SendMessageW(g_h_combo_process, WM_SETFONT, (WPARAM)g_font_ui, TRUE);
            SendMessageW(g_h_combo_process, CB_SETITEMHEIGHT, (WPARAM)-1, (LPARAM)scale_dpi(20));
            SendMessageW(g_h_combo_process, CB_SETITEMHEIGHT, (WPARAM)0, (LPARAM)scale_dpi(22));
            SendMessageW(g_h_combo_process, CB_SETMINVISIBLE, 10, 0);
            apply_control_dark_theme(g_h_combo_process);
            SetWindowSubclass(g_h_combo_process, DarkComboSubclassProc, 0, 0);

            // Browse Target Button
            g_h_btn_browse_target = CreateWindowExW(0, L"BUTTON", i18n::tr(i18n::StrId::Browse).data(), WS_CHILD | WS_VISIBLE | BS_OWNERDRAW, 0, 0, 0, 0, hwnd, (HMENU)(INT_PTR)IDC_BTN_BROWSE_TARGET, NULL, NULL);
            SetPropW(g_h_btn_browse_target, L"BtnStyle", reinterpret_cast<HANDLE>(BtnStyle::SecondarySlate));
            SetPropW(g_h_btn_browse_target, L"OnHeader", reinterpret_cast<HANDLE>(1));
            SendMessageW(g_h_btn_browse_target, WM_SETFONT, (WPARAM)g_font_ui_bold, TRUE);
            SetWindowSubclass(g_h_btn_browse_target, DarkButtonSubclassProc, IDC_BTN_BROWSE_TARGET, 0);

            // Action Buttons
            g_h_btn_start = CreateWindowExW(0, L"BUTTON", i18n::tr(i18n::StrId::BtnStart).data(), WS_CHILD | WS_VISIBLE | BS_OWNERDRAW, 0, 0, 0, 0, hwnd, (HMENU)(INT_PTR)IDC_BTN_START, NULL, NULL);
            SetPropW(g_h_btn_start, L"BtnStyle", reinterpret_cast<HANDLE>(BtnStyle::PrimaryEmerald));

            g_h_btn_stop = CreateWindowExW(0, L"BUTTON", i18n::tr(i18n::StrId::BtnStop).data(), WS_CHILD | WS_VISIBLE | BS_OWNERDRAW, 0, 0, 0, 0, hwnd, (HMENU)(INT_PTR)IDC_BTN_STOP, NULL, NULL);
            SetPropW(g_h_btn_stop, L"BtnStyle", reinterpret_cast<HANDLE>(BtnStyle::DangerRed));
            EnableWindow(g_h_btn_stop, FALSE);

            g_h_btn_clear = CreateWindowExW(0, L"BUTTON", i18n::tr(i18n::StrId::BtnClear).data(), WS_CHILD | WS_VISIBLE | BS_OWNERDRAW, 0, 0, 0, 0, hwnd, (HMENU)(INT_PTR)IDC_BTN_CLEAR, NULL, NULL);
            SetPropW(g_h_btn_clear, L"BtnStyle", reinterpret_cast<HANDLE>(BtnStyle::SecondarySlate));
            EnableWindow(g_h_btn_clear, FALSE);

            // Severity Filter Combobox (Positioned on Configuration Card)
            g_h_lbl_sev_filter = CreateWindowExW(0, L"STATIC", i18n::tr(i18n::StrId::LblSeverityFilter).data(), WS_CHILD | WS_VISIBLE | SS_CENTERIMAGE, 0, 0, 0, 0, hwnd, NULL, NULL, NULL);
            SendMessageW(g_h_lbl_sev_filter, WM_SETFONT, (WPARAM)g_font_ui_bold, TRUE);
            apply_control_dark_theme(g_h_lbl_sev_filter);

            g_h_combo_sev_filter = CreateWindowExW(0, L"COMBOBOX", L"", WS_CHILD | WS_VISIBLE | CBS_DROPDOWNLIST | WS_VSCROLL, 0, 0, scale_dpi(160), scale_dpi(150), hwnd, (HMENU)(INT_PTR)IDC_COMBO_SEVERITY_FILTER, NULL, NULL);
            SendMessageW(g_h_combo_sev_filter, WM_SETFONT, (WPARAM)g_font_ui, TRUE);
            SendMessageW(g_h_combo_sev_filter, CB_SETITEMHEIGHT, (WPARAM)-1, (LPARAM)scale_dpi(20));
            SendMessageW(g_h_combo_sev_filter, CB_SETITEMHEIGHT, (WPARAM)0, (LPARAM)scale_dpi(22));
            SendMessageW(g_h_combo_sev_filter, CB_ADDSTRING, 0, (LPARAM)i18n::tr(i18n::StrId::FilterAll).data());
            SendMessageW(g_h_combo_sev_filter, CB_ADDSTRING, 0, (LPARAM)i18n::tr(i18n::StrId::FilterWarningDanger).data());
            SendMessageW(g_h_combo_sev_filter, CB_ADDSTRING, 0, (LPARAM)i18n::tr(i18n::StrId::FilterDangerOnly).data());
            int sev_idx = 1;
            if (g_settings_config.list_severity_filter == ReportSeverity::ALL) sev_idx = 0;
            else if (g_settings_config.list_severity_filter == ReportSeverity::DANGER) sev_idx = 2;
            SendMessageW(g_h_combo_sev_filter, CB_SETCURSEL, sev_idx, 0);
            apply_control_dark_theme(g_h_combo_sev_filter);
            SetWindowSubclass(g_h_combo_sev_filter, DarkComboSubclassProc, IDC_COMBO_SEVERITY_FILTER, 0);

            g_h_sev_tooltip = CreateWindowExW(
                WS_EX_TOPMOST, TOOLTIPS_CLASSW, NULL,
                WS_POPUP | TTS_NOPREFIX | TTS_ALWAYSTIP,
                CW_USEDEFAULT, CW_USEDEFAULT, CW_USEDEFAULT, CW_USEDEFAULT,
                hwnd, NULL, reinterpret_cast<HINSTANCE>(GetWindowLongPtrW(hwnd, GWLP_HINSTANCE)), NULL);
            if (g_h_sev_tooltip) {
                SendMessageW(g_h_sev_tooltip, TTM_SETMAXTIPWIDTH, 0, static_cast<LPARAM>(scale_dpi(360)));
                TOOLINFOW ti{};
                ti.cbSize = sizeof(ti);
                ti.uFlags = TTF_SUBCLASS | TTF_IDISHWND;
                ti.hwnd = hwnd;
                ti.uId = reinterpret_cast<UINT_PTR>(g_h_combo_sev_filter);
                ti.lpszText = LPSTR_TEXTCALLBACKW;
                SendMessageW(g_h_sev_tooltip, TTM_ADDTOOLW, 0, reinterpret_cast<LPARAM>(&ti));
            }

            // Inspector Header Action Buttons
            g_h_btn_copy_card = CreateWindowExW(0, L"BUTTON", i18n::tr(i18n::StrId::BtnCopyCard).data(), WS_CHILD | WS_VISIBLE | BS_OWNERDRAW, 0, 0, 0, 0, hwnd, (HMENU)(INT_PTR)IDC_BTN_COPY_CARD, NULL, NULL);
            SetPropW(g_h_btn_copy_card, L"BtnStyle", reinterpret_cast<HANDLE>(BtnStyle::QuickAction));
            SetPropW(g_h_btn_copy_card, L"OnHeader", reinterpret_cast<HANDLE>(1));
            EnableWindow(g_h_btn_copy_card, FALSE);

            g_h_btn_export_card = CreateWindowExW(0, L"BUTTON", i18n::tr(i18n::StrId::BtnExportCard).data(), WS_CHILD | WS_VISIBLE | BS_OWNERDRAW, 0, 0, 0, 0, hwnd, (HMENU)(INT_PTR)IDC_BTN_EXPORT_CARD, NULL, NULL);
            SetPropW(g_h_btn_export_card, L"BtnStyle", reinterpret_cast<HANDLE>(BtnStyle::QuickAction));
            SetPropW(g_h_btn_export_card, L"OnHeader", reinterpret_cast<HANDLE>(1));
            EnableWindow(g_h_btn_export_card, FALSE);

            g_h_btn_copy = CreateWindowExW(0, L"BUTTON", i18n::tr(i18n::StrId::BtnCopyJson).data(), WS_CHILD | WS_VISIBLE | BS_OWNERDRAW, 0, 0, 0, 0, hwnd, (HMENU)(INT_PTR)IDC_BTN_COPY_JSON, NULL, NULL);
            SetPropW(g_h_btn_copy, L"BtnStyle", reinterpret_cast<HANDLE>(BtnStyle::QuickAction));
            SetPropW(g_h_btn_copy, L"OnHeader", reinterpret_cast<HANDLE>(1));
            EnableWindow(g_h_btn_copy, FALSE);

            g_h_btn_export = CreateWindowExW(0, L"BUTTON", i18n::tr(i18n::StrId::BtnExportJson).data(), WS_CHILD | WS_VISIBLE | BS_OWNERDRAW, 0, 0, 0, 0, hwnd, (HMENU)(INT_PTR)IDC_BTN_EXPORT_JSON, NULL, NULL);
            SetPropW(g_h_btn_export, L"BtnStyle", reinterpret_cast<HANDLE>(BtnStyle::QuickAction));
            SetPropW(g_h_btn_export, L"OnHeader", reinterpret_cast<HANDLE>(1));
            EnableWindow(g_h_btn_export, FALSE);

            SetWindowSubclass(g_h_btn_start, DarkButtonSubclassProc, IDC_BTN_START, 0);
            SetWindowSubclass(g_h_btn_stop, DarkButtonSubclassProc, IDC_BTN_STOP, 0);
            SetWindowSubclass(g_h_btn_clear, DarkButtonSubclassProc, IDC_BTN_CLEAR, 0);
            SetWindowSubclass(g_h_btn_copy_card, DarkButtonSubclassProc, IDC_BTN_COPY_CARD, 0);
            SetWindowSubclass(g_h_btn_export_card, DarkButtonSubclassProc, IDC_BTN_EXPORT_CARD, 0);
            SetWindowSubclass(g_h_btn_copy, DarkButtonSubclassProc, IDC_BTN_COPY_JSON, 0);
            SetWindowSubclass(g_h_btn_export, DarkButtonSubclassProc, IDC_BTN_EXPORT_JSON, 0);

            HINSTANCE hInst = (HINSTANCE)GetWindowLongPtrW(hwnd, GWLP_HINSTANCE);
            if (!g_osd_toast.create(hInst)) {
                OutputDebugStringA("[STUTTOMETER] Warning: Failed to create OsdToast window.\n");
            }

            // Stutter Events ListView (LVS_EX_DOUBLEBUFFER: High throughput, flicker-free)
            g_h_list_stutters = CreateWindowExW(0, WC_LISTVIEWW, L"", WS_CHILD | WS_VISIBLE | LVS_REPORT | LVS_SHOWSELALWAYS | WS_VSCROLL, 0, 0, 0, 0, hwnd, (HMENU)(INT_PTR)IDC_LIST_STUTTERS, NULL, NULL);
            SendMessageW(g_h_list_stutters, WM_SETFONT, (WPARAM)g_font_ui, TRUE);
            apply_control_dark_theme(g_h_list_stutters);
            SetWindowSubclass(g_h_list_stutters, ListViewSubclassProc, IDC_LIST_STUTTERS, 0);

            ListView_SetBkColor(g_h_list_stutters, COLOR_LIST_BG);
            ListView_SetTextBkColor(g_h_list_stutters, COLOR_LIST_BG);
            ListView_SetTextColor(g_h_list_stutters, COLOR_TEXT_PRI);
            ListView_SetExtendedListViewStyle(g_h_list_stutters, LVS_EX_FULLROWSELECT | LVS_EX_DOUBLEBUFFER);

            g_h_list_header = ListView_GetHeader(g_h_list_stutters);
            if (g_h_list_header) {
                apply_control_dark_theme(g_h_list_header);
                SetWindowSubclass(g_h_list_header, HeaderSubclassProc, 0, 0);
            }

            struct ColumnDef {
                int fmt;
                int width_px;
                std::wstring_view title;
            };
            ColumnDef cols[] = {
                { LVCFMT_CENTER, scale_dpi(42),  L"#" },
                { LVCFMT_LEFT,   scale_dpi(105), i18n::tr(i18n::StrId::ColTime) },
                { LVCFMT_LEFT,   scale_dpi(145), i18n::tr(i18n::StrId::ColProcess) },
                { LVCFMT_LEFT,   scale_dpi(175), i18n::tr(i18n::StrId::ColReason) },
                { LVCFMT_LEFT,   scale_dpi(105), i18n::tr(i18n::StrId::ColDuration) },
                { LVCFMT_LEFT,   scale_dpi(280), i18n::tr(i18n::StrId::ColHypothesis) },
                { LVCFMT_LEFT,   scale_dpi(90),  i18n::tr(i18n::StrId::ColConfidence) }
            };

            for (size_t i = 0; i < std::size(cols); ++i) {
                std::wstring title_buf(cols[i].title);
                LVCOLUMNW col{};
                col.mask = LVCF_TEXT | LVCF_WIDTH | LVCF_SUBITEM | LVCF_FMT;
                col.fmt = cols[i].fmt;
                col.cx = cols[i].width_px;
                col.pszText = title_buf.data();
                ListView_InsertColumn(g_h_list_stutters, static_cast<int>(i), &col);
            }

            // Inspector Multi-line Viewer (Clean High-Contrast Monospace Dark Pane)
            g_h_edit_inspector = CreateWindowExW(0, L"EDIT", L"", WS_CHILD | WS_VISIBLE | ES_MULTILINE | ES_READONLY | ES_AUTOVSCROLL | WS_VSCROLL, 0, 0, 0, 0, hwnd, (HMENU)(INT_PTR)IDC_EDIT_INSPECTOR, NULL, NULL);
            SendMessageW(g_h_edit_inspector, WM_SETFONT, (WPARAM)g_font_mono, TRUE);
            SendMessageW(g_h_edit_inspector, EM_SETMARGINS, EC_LEFTMARGIN | EC_RIGHTMARGIN, MAKELPARAM(scale_dpi(10), scale_dpi(10)));
            apply_control_dark_theme(g_h_edit_inspector);
            SetWindowSubclass(g_h_edit_inspector, ReportInspectorSubclassProc, IDC_EDIT_INSPECTOR, 0);

            // Persistent user configuration was loaded in wWinMain prior to window sizing
            update_severity_filter_tooltip();
            update_metrics_text();

            // Register Hotkey with loaded configuration
            UnregisterHotKey(hwnd, ID_HOTKEY_TOGGLE_CAPTURE);
            if (!RegisterHotKey(hwnd, ID_HOTKEY_TOGGLE_CAPTURE, g_hotkey_mods | MOD_NOREPEAT, g_hotkey_vk)) {
                append_engine_log(L"[WARN] Hotkey " + format_hotkey_display(g_hotkey_mods, g_hotkey_vk) + L" is in use by another application.");
            }

            RECT init_rc{};
            GetClientRect(hwnd, &init_rc);
            layout_controls(hwnd, init_rc.right, init_rc.bottom);

            update_inspector(-1);
            g_controller->apply_prewarm_policy_async(
                g_settings_config.prewarm_etw_sessions,
                !stuttometer::is_minimal_provider_tier(g_settings_config.provider_tier));
            g_controller->enumerate_graphical_processes_async();
            return 0;
        }

        case WM_SIZE: {
            int width = LOWORD(lParam);
            int height = HIWORD(lParam);
            layout_controls(hwnd, width, height);
            InvalidateRect(hwnd, NULL, FALSE);
            return 0;
        }

        case WM_DRAWITEM: {
            LPDRAWITEMSTRUCT pdis = reinterpret_cast<LPDRAWITEMSTRUCT>(lParam);
            if (pdis->CtlType == ODT_BUTTON) {
                draw_custom_button(pdis);
                return TRUE;
            }
            break;
        }

        case WM_PAINT: {
            PAINTSTRUCT ps;
            HDC hdc = BeginPaint(hwnd, &ps);

            RECT client_rc;
            GetClientRect(hwnd, &client_rc);
            int width = client_rc.right;
            int height = client_rc.bottom;

            MemoryPaintDC mem_dc(hdc, width, height);
            HBRUSH old_br = static_cast<HBRUSH>(GetCurrentObject(mem_dc, OBJ_BRUSH));
            HFONT old_font = static_cast<HFONT>(GetCurrentObject(mem_dc, OBJ_FONT));
            HPEN old_pen = static_cast<HPEN>(GetCurrentObject(mem_dc, OBJ_PEN));

            RECT dummy{};

            // 1. Fill Main Canvas Background
            FillRect(mem_dc, &client_rc, g_theme.br_bg);

            // 2. Top Header Strip (Y: 0 to 48)
            // 1. Row 1: Unified Header/Config Band (Y: 0, Height: 46)
            const int hdr_h = scale_dpi(46);
            RECT header_rc = { 0, 0, width, hdr_h };
            if (IntersectRect(&dummy, &header_rc, &ps.rcPaint)) {
                FillRect(mem_dc, &header_rc, g_theme.br_header);

                SelectObject(mem_dc, g_theme.pen_header_border);
                MoveToEx(mem_dc, 0, hdr_h - 1, NULL);
                LineTo(mem_dc, width, hdr_h - 1);
            }

            // Row 2 right: Plain-text Detection Preset Readout (on COLOR_BG)
            RECT text_mode_rc = get_trigger_mode_text_rect(hwnd, width);
            if (IntersectRect(&dummy, &text_mode_rc, &ps.rcPaint)) {
                std::wstring mode_status_text = get_trigger_mode_text();
                SetBkMode(mem_dc, TRANSPARENT);
                SelectObject(mem_dc, g_font_ui_bold);
                SetTextColor(mem_dc, COLOR_TEXT_MUTED);
                DrawTextW(mem_dc, mode_status_text.c_str(), -1, &text_mode_rc, DT_RIGHT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS | DT_NOPREFIX);
            }

            // Optional Degraded Mode Warning Strip above Stutter ListView
            if (g_degraded_banner_active && !g_degraded_banner_text.empty()) {
                const int bar_top = scale_dpi(46) + scale_dpi(10) + scale_dpi(28) + scale_dpi(10);
                const int bar_h = scale_dpi(28);
                RECT warn_rc = { 0, bar_top, width, bar_top + bar_h };
                if (IntersectRect(&dummy, &warn_rc, &ps.rcPaint)) {
                    FillRect(mem_dc, &warn_rc, g_theme.br_warn_banner);
                    RECT accent_rc = { 0, bar_top, scale_dpi(4), bar_top + bar_h };
                    FillRect(mem_dc, &accent_rc, g_theme.br_warn_accent);

                    SelectObject(mem_dc, g_theme.pen_warn_banner);
                    MoveToEx(mem_dc, 0, bar_top, NULL);
                    LineTo(mem_dc, width, bar_top);
                    MoveToEx(mem_dc, 0, bar_top + bar_h - 1, NULL);
                    LineTo(mem_dc, width, bar_top + bar_h - 1);

                    SetBkMode(mem_dc, TRANSPARENT);
                    SelectObject(mem_dc, g_font_ui_bold);
                    SetTextColor(mem_dc, COLOR_ACCENT_AMB);
                    RECT icon_rc = { scale_dpi(12), bar_top, scale_dpi(34), bar_top + bar_h };
                    DrawTextW(mem_dc, L"[!]", -1, &icon_rc, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);

                    SelectObject(mem_dc, g_font_ui);
                    SetTextColor(mem_dc, COLOR_TEXT_BRIGHT);
                    RECT msg_rc = { scale_dpi(36), bar_top, width - scale_dpi(12), bar_top + bar_h };
                    DrawTextW(mem_dc, g_degraded_banner_text.c_str(), -1, &msg_rc, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS | DT_NOPREFIX);
                }
            }

            // 2. Diagnostic Report Inspector Header Band (Full-Bleed, Title Case)
            RECT inspector_rect;
            GetWindowRect(g_h_edit_inspector, &inspector_rect);
            POINT pt_insp = { inspector_rect.left, inspector_rect.top };
            ScreenToClient(hwnd, &pt_insp);

            int insp_hdr_top = pt_insp.y - scale_dpi(34);
            RECT insp_hdr_rc = { 0, insp_hdr_top, width, pt_insp.y };

            if (IntersectRect(&dummy, &insp_hdr_rc, &ps.rcPaint)) {
                FillRect(mem_dc, &insp_hdr_rc, g_theme.br_header);

                SelectObject(mem_dc, g_theme.pen_header_border);
                MoveToEx(mem_dc, 0, insp_hdr_top, NULL);
                LineTo(mem_dc, width, insp_hdr_top);
                MoveToEx(mem_dc, 0, pt_insp.y - 1, NULL);
                LineTo(mem_dc, width, pt_insp.y - 1);

                SetBkMode(mem_dc, TRANSPARENT);
                SelectObject(mem_dc, g_font_ui_bold);

                std::wstring insp_label(i18n::tr(i18n::StrId::InspectorHeaderTitle));
                if (g_selected_stutter_index >= 0 && g_selected_stutter_index < static_cast<int>(g_stutters.size())) {
                    const auto& hdr_rec = g_stutters[g_selected_stutter_index];
                    const bool hdr_redacted = g_settings_config.redact || (hdr_rec.report && hdr_rec.report->redacted);
                    const std::wstring hdr_proc = hdr_redacted ? L"Process_REDACTED" : localized_process_name(hdr_rec);
                    insp_label = i18n::tr_fmt(i18n::StrId::InspectorEventTitleFmt, {std::to_wstring(hdr_rec.id), hdr_proc});
                }

                // Calculate action buttons start boundary matching layout_controls (4 buttons x 96px + gaps)
                const int quick_total_w = scale_dpi(16) + 4 * scale_dpi(96) + 2 * scale_dpi(4) + scale_dpi(10);
                int quick_start_x = width - quick_total_w;
                int first_badge_left = quick_start_x;

                if (g_selected_stutter_index >= 0 && g_selected_stutter_index < static_cast<int>(g_stutters.size())) {
                    const auto& rec = g_stutters[g_selected_stutter_index];
                    const AttributionTag rec_attr = rec.report ? rec.report->attribution : AttributionTag::UNKNOWN;
                    std::wstring tag_text = attribution_display_label(rec_attr);
                    COLORREF tag_color = get_attribution_color(rec_attr);

                    wchar_t conf_num[32]{};
                    swprintf_s(conf_num, L"%.1f", rec.confidence * 100.0);
                    std::wstring conf_text = i18n::tr_fmt(i18n::StrId::InspectorConfBadgeFmt, {conf_num});
                    COLORREF conf_color = COLOR_TEXT_LABEL;

                    std::wstring frames_text = i18n::tr_fmt(
                        i18n::StrId::InspectorFramesBadgeFmt,
                        {std::to_wstring(rec.report ? rec.report->frame_timeline.size() : 0)});

                    RECT rc_calc{};
                    DrawTextW(mem_dc, tag_text.c_str(), -1, &rc_calc, DT_CALCRECT | DT_SINGLELINE);
                    int w_tag = (rc_calc.right - rc_calc.left) + scale_dpi(16);

                    rc_calc = {0, 0, 0, 0};
                    DrawTextW(mem_dc, conf_text.c_str(), -1, &rc_calc, DT_CALCRECT | DT_SINGLELINE);
                    int w_conf = (rc_calc.right - rc_calc.left) + scale_dpi(16);

                    rc_calc = {0, 0, 0, 0};
                    DrawTextW(mem_dc, frames_text.c_str(), -1, &rc_calc, DT_CALCRECT | DT_SINGLELINE);
                    int w_frames = (rc_calc.right - rc_calc.left) + scale_dpi(16);

                    int badge_h = scale_dpi(22);
                    int badge_y = insp_hdr_top + (scale_dpi(34) - badge_h) / 2;
                    int gap_b = scale_dpi(6);
                    int total_b_w = w_tag + gap_b + w_conf + gap_b + w_frames;

                    first_badge_left = quick_start_x - scale_dpi(14) - total_b_w;

                    int cur_bx = first_badge_left;
                    RECT b_frames_rc = { cur_bx, badge_y, cur_bx + w_frames, badge_y + badge_h };
                    SelectObject(mem_dc, g_theme.br_badge);
                    SelectObject(mem_dc, g_theme.pen_badge_border);
                    RoundRect(mem_dc, b_frames_rc.left, b_frames_rc.top, b_frames_rc.right, b_frames_rc.bottom, scale_dpi(4), scale_dpi(4));
                    SetTextColor(mem_dc, COLOR_TEXT_MUTED);
                    DrawTextW(mem_dc, frames_text.c_str(), -1, &b_frames_rc, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
                    cur_bx += w_frames + gap_b;

                    RECT b_conf_rc = { cur_bx, badge_y, cur_bx + w_conf, badge_y + badge_h };
                    RoundRect(mem_dc, b_conf_rc.left, b_conf_rc.top, b_conf_rc.right, b_conf_rc.bottom, scale_dpi(4), scale_dpi(4));
                    SetTextColor(mem_dc, conf_color);
                    DrawTextW(mem_dc, conf_text.c_str(), -1, &b_conf_rc, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
                    cur_bx += w_conf + gap_b;

                    RECT b_tag_rc = { cur_bx, badge_y, cur_bx + w_tag, badge_y + badge_h };
                    RoundRect(mem_dc, b_tag_rc.left, b_tag_rc.top, b_tag_rc.right, b_tag_rc.bottom, scale_dpi(4), scale_dpi(4));
                    SetTextColor(mem_dc, tag_color);
                    DrawTextW(mem_dc, tag_text.c_str(), -1, &b_tag_rc, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
                }

                const int insp_text_right = (std::max<int>)(scale_dpi(16), first_badge_left - scale_dpi(10));
                RECT insp_hdr_text_rc = { scale_dpi(16), insp_hdr_top, insp_text_right, pt_insp.y };
                SetTextColor(mem_dc, COLOR_TEXT_LABEL);
                DrawTextW(mem_dc, insp_label.c_str(), -1, &insp_hdr_text_rc, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS | DT_NOPREFIX);
            }

            // 3. Bottom Status Bar (1-word status dot on left, live telemetry on right)
            RECT status_bar_rc = get_status_bar_rect(width, height);
            if (IntersectRect(&dummy, &status_bar_rc, &ps.rcPaint)) {
                FillRect(mem_dc, &status_bar_rc, g_theme.br_input);

                SelectObject(mem_dc, g_theme.pen_header_border);
                MoveToEx(mem_dc, 0, status_bar_rc.top, NULL);
                LineTo(mem_dc, width, status_bar_rc.top);

                SetBkMode(mem_dc, TRANSPARENT);

                COLORREF dot_color = COLOR_TEXT_MUTED;
                if (g_is_target_waiting) {
                    dot_color = RGB(245, 158, 11);
                } else if (g_current_session_state == GuiSessionState::RUNNING) {
                    dot_color = COLOR_ACCENT_EMERALD;
                } else if (g_degraded_banner_active ||
                           g_current_session_state == GuiSessionState::DEGRADED_USER_ONLY ||
                           g_current_session_state == GuiSessionState::DEGRADED_KERNEL_ONLY ||
                           g_current_session_state == GuiSessionState::STARTING ||
                           g_current_session_state == GuiSessionState::STOPPING) {
                    dot_color = COLOR_ACCENT_AMB;
                }

                const int dot_x = scale_dpi(16);
                const int dot_w = scale_dpi(12);
                SelectObject(mem_dc, g_font_ui_bold);
                SetTextColor(mem_dc, dot_color);
                RECT dot_rc = { dot_x, status_bar_rc.top, dot_x + dot_w, status_bar_rc.bottom };
                DrawTextW(mem_dc, L"\u25CF", -1, &dot_rc, DT_LEFT | DT_VCENTER | DT_SINGLELINE);

                std::wstring status_bar_text = get_status_bar_text();
                SetTextColor(mem_dc, COLOR_TEXT_LABEL);
                RECT st_rc = { dot_x + dot_w + scale_dpi(4), status_bar_rc.top, width / 2, status_bar_rc.bottom };
                DrawTextW(mem_dc, status_bar_text.c_str(), -1, &st_rc, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS | DT_NOPREFIX);

                SelectObject(mem_dc, g_font_ui);
                SetTextColor(mem_dc, COLOR_TEXT_MUTED);
                RECT metrics_rc = { width / 2, status_bar_rc.top, width - scale_dpi(16), status_bar_rc.bottom };
                DrawTextW(mem_dc, g_metrics_text.c_str(), -1, &metrics_rc, DT_RIGHT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS | DT_NOPREFIX);
            }

            SelectObject(mem_dc, old_pen);
            SelectObject(mem_dc, old_font);
            SelectObject(mem_dc, old_br);

            mem_dc.blit();

            EndPaint(hwnd, &ps);
            return 0;
        }

        case WM_ACTIVATEAPP: {
            if (g_controller) {
                if (wParam /* activating */) {
                    if (g_controller->is_capturing()) {
                        g_controller->notify_gui_activated();
                    } else {
                        static auto last_scan = std::chrono::steady_clock::now();
                        auto now = std::chrono::steady_clock::now();
                        if (std::chrono::duration_cast<std::chrono::milliseconds>(now - last_scan).count() > 1500) {
                            last_scan = now;
                            g_controller->enumerate_graphical_processes_async();
                        }
                    }
                } else if (g_controller->is_capturing()) {
                    g_controller->notify_gui_deactivated();
                }
            }
            break;
        }

        case WM_COMMAND: {
            int wmId = LOWORD(wParam);
            int wmEvent = HIWORD(wParam);

            if ((HWND)lParam == g_h_combo_process && wmEvent == CBN_SELCHANGE) {
                InvalidateRect((HWND)lParam, NULL, TRUE);
            }

            switch (wmId) {
                case IDC_BTN_SESSION_SUMMARY: {
                    if (g_controller) {
                        ShowBenchmarkView(
                            hwnd,
                            g_controller->get_session_benchmark(),
                            g_settings_config.redact,
                            []() {
                                return g_controller && g_controller->is_capturing();
                            },
                            []() {
                                clear_stutter_history();
                            });
                        if (!IsWindow(hwnd)) return 0;
                    }
                    break;
                }

                case IDC_BTN_SETTINGS: {
                    if (g_controller && g_controller->is_busy()) break;
                    const bool prev_prewarm = g_settings_config.prewarm_etw_sessions;
                    const std::string prev_tier = g_settings_config.provider_tier;
                    ShowSettingsDialog(hwnd);
                    if (!IsWindow(hwnd)) return 0;
                    if (g_controller &&
                        (prev_prewarm != g_settings_config.prewarm_etw_sessions ||
                         prev_tier != g_settings_config.provider_tier)) {
                        g_controller->apply_prewarm_policy_async(
                            g_settings_config.prewarm_etw_sessions,
                            !stuttometer::is_minimal_provider_tier(g_settings_config.provider_tier));
                    }
                    update_severity_filter_tooltip();
                    if (g_h_sev_tooltip) {
                        SendMessageW(g_h_sev_tooltip, TTM_SETMAXTIPWIDTH, 0, static_cast<LPARAM>(scale_dpi(360)));
                    }
                    refresh_stutter_listview();
                    update_inspector(g_selected_stutter_index);
                    InvalidateRect(hwnd, nullptr, FALSE);
                    break;
                }

                case IDC_BTN_START: {
                    auto cfg = read_gui_config();
                    if (g_controller->start_session_async(cfg)) {
                        latch_armed_target(cfg);
                    } else {
                        MessageBoxW(hwnd, i18n::tr(i18n::StrId::MsgCaptureAlreadyActive).data(), i18n::tr(i18n::StrId::MsgCaptureNoticeTitle).data(), MB_OK | MB_ICONINFORMATION);
                    }
                    break;
                }

                case IDC_BTN_STOP: {
                    g_controller->stop_session_async();
                    break;
                }

                case IDC_BTN_CLEAR: {
                    clear_stutter_history();
                    break;
                }

                case IDC_BTN_EXPORT_JSON: {
                    export_session_bundle(hwnd);
                    break;
                }

                case IDC_BTN_COPY_JSON: {
                    copy_session_bundle(hwnd);
                    break;
                }

                case IDC_BTN_EXPORT_CARD: {
                    export_selected_report_card(hwnd);
                    break;
                }

                case IDC_BTN_COPY_CARD: {
                    copy_selected_report_card(hwnd);
                    break;
                }

                case IDC_BTN_BROWSE_TARGET: {
                    IFileOpenDialog* pDlg = nullptr;
                    HRESULT hr = CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER,
                                                  IID_PPV_ARGS(&pDlg));
                    if (SUCCEEDED(hr)) {
                        DWORD opts = 0;
                        if (SUCCEEDED(pDlg->GetOptions(&opts))) {
                            pDlg->SetOptions(opts | FOS_FILEMUSTEXIST | FOS_FORCEFILESYSTEM | FOS_PATHMUSTEXIST);
                        }
                        COMDLG_FILTERSPEC filters[] = {
                            { i18n::tr(i18n::StrId::BrowseExeFilter).data(), L"*.exe" },
                            { i18n::tr(i18n::StrId::BrowseAllFilter).data(), L"*.*" }
                        };
                        pDlg->SetFileTypes(ARRAYSIZE(filters), filters);
                        pDlg->SetTitle(i18n::tr(i18n::StrId::BrowseTargetTitle).data());

                        struct BrowseDialogGuard {
                            bool& flag;
                            explicit BrowseDialogGuard(bool& f) noexcept : flag(f) { flag = true; }
                            ~BrowseDialogGuard() noexcept { flag = false; }
                        } browse_guard(g_browse_dialog_open);
                        if (SUCCEEDED(pDlg->Show(hwnd))) {
                            if (!IsWindow(hwnd)) {
                                pDlg->Release();
                                return 0;
                            }
                            IShellItem* pItem = nullptr;
                            if (SUCCEEDED(pDlg->GetResult(&pItem))) {
                                PWSTR pszPath = nullptr;
                                if (SUCCEEDED(pItem->GetDisplayName(SIGDN_FILESYSPATH, &pszPath))) {
                                    std::filesystem::path p(pszPath);
                                    g_browsed_target_process_name = utf16_to_utf8(p.filename().wstring());
                                    CoTaskMemFree(pszPath);

                                    // Persist immediately on explicit browse action so the armed target survives
                                    // even if the user exits before starting or changing other settings.
                                    save_user_settings();

                                    // Re-run process enumeration so the combo picks up the browsed target
                                    // (either matching an already-running instance or inserting the synthetic entry).
                                    if (g_controller && !g_controller->is_capturing()) {
                                        g_controller->enumerate_graphical_processes_async();
                                    }

                                    // Synchronously update combo selection immediately so the user sees it selected
                                    if (g_h_combo_process && IsWindow(g_h_combo_process)) {
                                        std::wstring browsed_w = utf8_to_wstring(g_browsed_target_process_name);
                                        int match_idx = CB_ERR;
                                        int count = static_cast<int>(SendMessageW(g_h_combo_process, CB_GETCOUNT, 0, 0));
                                        for (int i = 0; i < count; ++i) {
                                            LPARAM data = SendMessageW(g_h_combo_process, CB_GETITEMDATA, i, 0);
                                            if (data >= 0 && data < static_cast<LPARAM>(g_cached_processes.size())) {
                                                if (_wcsicmp(g_cached_processes[data].name.c_str(), browsed_w.c_str()) == 0) {
                                                    match_idx = i;
                                                    break;
                                                }
                                            } else if (data == -2) {
                                                // Existing synthetic entry
                                                SendMessageW(g_h_combo_process, CB_DELETESTRING, i, 0);
                                                --count;
                                                --i;
                                            }
                                        }
                                        if (match_idx != CB_ERR) {
                                            SendMessageW(g_h_combo_process, CB_SETCURSEL, match_idx, 0);
                                        } else {
                                            // Insert synthetic entry right after "All Processes" (index 1)
                                            int ins_idx = static_cast<int>(SendMessageW(g_h_combo_process, CB_INSERTSTRING, 1,
                                                reinterpret_cast<LPARAM>(browsed_w.c_str())));
                                            SendMessageW(g_h_combo_process, CB_SETITEMDATA, ins_idx, static_cast<LPARAM>(-2));
                                            SendMessageW(g_h_combo_process, CB_SETCURSEL, ins_idx, 0);
                                        }
                                        InvalidateRect(g_h_combo_process, NULL, TRUE);
                                    }

                                    auto cfg = read_gui_config();
                                    if (g_controller) {
                                        g_controller->update_target_filter(cfg.target_pid, cfg.target_process_name);
                                    }
                                }
                                pItem->Release();
                            }
                        }
                        pDlg->Release();
                    }
                    break;
                }

                case IDC_COMBO_PROCESS: {
                    if (wmEvent == CBN_SELCHANGE) {
                        int sel = static_cast<int>(SendMessageW(g_h_combo_process, CB_GETCURSEL, 0, 0));
                        LPARAM data = (sel != CB_ERR)
                            ? SendMessageW(g_h_combo_process, CB_GETITEMDATA, sel, 0)
                            : -1;

                        // Synthetic item selection (-2): target didn't change (still armed for browsed target).
                        // If already waiting, don't restart watcher unnecessarily.
                        if (data != -2) {
                            // User picked a real process or All Processes: clear browsed target
                            // and synchronously remove any orphaned synthetic (-2) combo entry
                            clear_browsed_target();
                            int count = static_cast<int>(SendMessageW(g_h_combo_process, CB_GETCOUNT, 0, 0));
                            for (int i = count - 1; i >= 0; --i) {
                                if (SendMessageW(g_h_combo_process, CB_GETITEMDATA, i, 0) == -2) {
                                    SendMessageW(g_h_combo_process, CB_DELETESTRING, i, 0);
                                }
                            }
                            if (g_controller && !g_controller->is_capturing()) {
                                g_controller->enumerate_graphical_processes_async();
                            }
                        }

                        auto cfg = read_gui_config();
                        g_controller->update_target_filter(cfg.target_pid, cfg.target_process_name);
                    } else if (wmEvent == CBN_DROPDOWN) {
                        apply_combo_popup_border(g_h_combo_process, COLOR_TEXT_LABEL);
                        if (g_controller && !g_controller->is_capturing()) {
                            g_controller->enumerate_graphical_processes_async();
                        }
                    }
                    break;
                }

                case IDC_COMBO_SEVERITY_FILTER: {
                    if (wmEvent == CBN_SELCHANGE) {
                        int sel = static_cast<int>(SendMessageW(g_h_combo_sev_filter, CB_GETCURSEL, 0, 0));
                        if (sel == 0) g_settings_config.list_severity_filter = ReportSeverity::ALL;
                        else if (sel == 2) g_settings_config.list_severity_filter = ReportSeverity::DANGER;
                        else g_settings_config.list_severity_filter = ReportSeverity::WARNING;
                        refresh_stutter_listview();
                        update_severity_filter_tooltip();
                    } else if (wmEvent == CBN_DROPDOWN) {
                        apply_combo_popup_border(g_h_combo_sev_filter, COLOR_TEXT_LABEL);
                    }
                    break;
                }
            }
            return 0;
        }

        case WM_NOTIFY: {
            LPNMHDR pnm = reinterpret_cast<LPNMHDR>(lParam);
            if (pnm->code == TTN_GETDISPINFOW && g_h_sev_tooltip != nullptr && pnm->hwndFrom == g_h_sev_tooltip) {
                auto* pdi = reinterpret_cast<LPNMTTDISPINFOW>(lParam);
                pdi->lpszText = const_cast<LPWSTR>(g_sev_tooltip_text.c_str());
                pdi->hinst = nullptr;
                return 0;
            }
            if (pnm->idFrom == IDC_LIST_STUTTERS) {
                if (pnm->code == LVN_ITEMCHANGED) {
                    LPNMLISTVIEW pnmlv = reinterpret_cast<LPNMLISTVIEW>(lParam);
                    if (pnmlv->uChanged & LVIF_STATE) {
                        int next_selected = g_selected_stutter_index;
                        if (pnmlv->uNewState & LVIS_SELECTED) {
                            int lv_item = pnmlv->iItem;
                            if (lv_item < 0) {
                                lv_item = ListView_GetNextItem(g_h_list_stutters, -1, LVNI_FOCUSED | LVNI_SELECTED);
                                if (lv_item < 0) {
                                    lv_item = ListView_GetNextItem(g_h_list_stutters, -1, LVNI_SELECTED);
                                }
                            }
                            next_selected = (lv_item >= 0) ? get_stutter_index_from_listview(lv_item) : -1;
                        } else if (pnmlv->uOldState & LVIS_SELECTED) {
                            if (ListView_GetSelectedCount(g_h_list_stutters) == 0) {
                                next_selected = -1;
                            } else {
                                int deselected_idx = (pnmlv->iItem >= 0) ? get_stutter_index_from_listview(pnmlv->iItem) : -1;
                                if (pnmlv->iItem < 0 || deselected_idx == g_selected_stutter_index) {
                                    int fallback_lv = ListView_GetNextItem(g_h_list_stutters, -1, LVNI_FOCUSED | LVNI_SELECTED);
                                    if (fallback_lv < 0) {
                                        fallback_lv = ListView_GetNextItem(g_h_list_stutters, -1, LVNI_SELECTED);
                                    }
                                    next_selected = (fallback_lv >= 0) ? get_stutter_index_from_listview(fallback_lv) : -1;
                                }
                            }
                        }

                        if (next_selected != g_selected_stutter_index) {
                            g_selected_stutter_index = next_selected;
                            update_inspector(g_selected_stutter_index);
                            invalidate_inspector_header(hwnd);
                        }
                    }
                } else if (pnm->code == LVN_KEYDOWN) {
                    LPNMLVKEYDOWN pnmkd = reinterpret_cast<LPNMLVKEYDOWN>(lParam);
                    if (pnmkd->wVKey == 'C' && (GetKeyState(VK_CONTROL) & 0x8000) != 0) {
                        copy_selected_report_json(hwnd);
                    }
                } else if (pnm->code == NM_CUSTOMDRAW) {
                    LPNMLVCUSTOMDRAW pCustomDraw = reinterpret_cast<LPNMLVCUSTOMDRAW>(lParam);
                    switch (pCustomDraw->nmcd.dwDrawStage) {
                        case CDDS_PREPAINT:
                            return CDRF_NOTIFYITEMDRAW;

                        case CDDS_ITEMPREPAINT:
                            // Attribution stripe removed - no POSTPAINT notification requested.
                            return CDRF_NOTIFYSUBITEMDRAW;

                        case CDDS_SUBITEM | CDDS_ITEMPREPAINT: {
                            int item_idx = static_cast<int>(pCustomDraw->nmcd.dwItemSpec);
                            int sub_idx  = pCustomDraw->iSubItem;
                            bool is_selected = (ListView_GetItemState(g_h_list_stutters, item_idx, LVIS_SELECTED) & LVIS_SELECTED) != 0;

                            if (is_selected) {
                                pCustomDraw->clrTextBk = COLOR_LIST_SEL;
                                pCustomDraw->clrText = RGB(255, 255, 255);
                            } else {
                                pCustomDraw->clrTextBk = (item_idx % 2 == 0) ? COLOR_LIST_BG : COLOR_LIST_ROW_ALT;
                                pCustomDraw->clrText = COLOR_TEXT_BRIGHT;

                                int stutter_idx = get_stutter_index_from_listview(item_idx);
                                if (stutter_idx >= 0 && stutter_idx < static_cast<int>(g_stutters.size())) {
                                    const auto& rec = g_stutters[stutter_idx];
                                    if (sub_idx == 4) { // Duration is the only retained semantic accent
                                        pCustomDraw->clrText = get_severity_color(rec.severity);
                                    }
                                    // Confidence column (sub_idx == 6) intentionally neutral.
                                }
                            }
                            return CDRF_DODEFAULT;
                        }
                    }
                }
            }
            break;
        }

        case WM_TIMER: {
            if (wParam == reinterpret_cast<UINT_PTR>(g_h_btn_copy)) {
                KillTimer(hwnd, wParam);
                SetWindowTextW(g_h_btn_copy, i18n::tr(i18n::StrId::BtnCopyJson).data());
                InvalidateRect(g_h_btn_copy, NULL, TRUE);
                return 0;
            } else if (wParam == reinterpret_cast<UINT_PTR>(g_h_btn_copy_card)) {
                KillTimer(hwnd, wParam);
                SetWindowTextW(g_h_btn_copy_card, i18n::tr(i18n::StrId::BtnCopyCard).data());
                InvalidateRect(g_h_btn_copy_card, NULL, TRUE);
                return 0;
            } else if (wParam == reinterpret_cast<UINT_PTR>(g_h_btn_export)) {
                KillTimer(hwnd, wParam);
                SetWindowTextW(g_h_btn_export, i18n::tr(i18n::StrId::BtnExportJson).data());
                InvalidateRect(g_h_btn_export, NULL, TRUE);
                return 0;
            } else if (wParam == reinterpret_cast<UINT_PTR>(g_h_btn_export_card)) {
                KillTimer(hwnd, wParam);
                SetWindowTextW(g_h_btn_export_card, i18n::tr(i18n::StrId::BtnExportCard).data());
                InvalidateRect(g_h_btn_export_card, NULL, TRUE);
                return 0;
            }
            break;
        }

        case WM_DPICHANGED: {
            UINT new_dpi = LOWORD(wParam);
            const RECT* prcNewWindow = reinterpret_cast<const RECT*>(lParam);

            RECT work_area{};
            HMONITOR hMon = MonitorFromRect(prcNewWindow, MONITOR_DEFAULTTONEAREST);
            MONITORINFO mi{};
            mi.cbSize = sizeof(mi);
            if (hMon && GetMonitorInfoW(hMon, &mi)) {
                work_area = mi.rcWork;
            } else {
                SystemParametersInfoW(SPI_GETWORKAREA, 0, &work_area, 0);
            }

            apply_effective_ui_scale(g_settings_config.ui_scale, new_dpi, work_area, MAIN_WINDOW_STYLE);
            update_fonts_for_dpi(new_dpi);
            g_osd_toast.hide();

            RECT rc_outer = { 0, 0, scale_px(MAIN_BASE_CLIENT_W, new_dpi), scale_px(MAIN_BASE_CLIENT_H, new_dpi) };
            DWORD dwStyle = static_cast<DWORD>(GetWindowLongPtrW(hwnd, GWL_STYLE));
            DWORD dwExStyle = static_cast<DWORD>(GetWindowLongPtrW(hwnd, GWL_EXSTYLE));
            AdjustWindowRectExForDpi(&rc_outer, dwStyle, FALSE, dwExStyle, new_dpi);
            int win_w = rc_outer.right - rc_outer.left;
            int win_h = rc_outer.bottom - rc_outer.top;

            int pos_x = prcNewWindow->left;
            int pos_y = prcNewWindow->top;
            if (work_area.right > work_area.left && work_area.bottom > work_area.top) {
                if (pos_x + win_w > work_area.right)  pos_x = work_area.right - win_w;
                if (pos_y + win_h > work_area.bottom) pos_y = work_area.bottom - win_h;
                if (pos_x < work_area.left) pos_x = work_area.left;
                if (pos_y < work_area.top)  pos_y = work_area.top;
            }

            SetWindowPos(hwnd, NULL, pos_x, pos_y, win_w, win_h, SWP_NOZORDER | SWP_NOACTIVATE);
            RECT client_rc;
            GetClientRect(hwnd, &client_rc);
            layout_controls(hwnd, client_rc.right - client_rc.left, client_rc.bottom - client_rc.top);
            InvalidateRect(hwnd, NULL, TRUE);
            return 0;
        }

        case WM_HOTKEY: {
            if (g_browse_dialog_open) {
                return 0; // Ignore hotkey while Browse file dialog is open
            }
            if (g_h_settings_dlg != nullptr && IsWindow(g_h_settings_dlg)) {
                return 0; // Ignore hotkey while modal settings dialog is active (intentionally kept active during live Benchmark view)
            }
            if (wParam == ID_HOTKEY_TOGGLE_CAPTURE && g_controller) {
                auto cur_state = g_controller->current_state();
                if (cur_state == GuiSessionState::IDLE) {
                    auto cfg = read_gui_config();
                    if (g_controller->start_session_async(cfg)) {
                        latch_armed_target(cfg);
                    }
                } else if (g_controller->is_capturing()) {
                    g_controller->stop_session_async();
                }
            }
            return 0;
        }

        // Custom Stuttometer Notifications
        case WM_STUTTO_STATE_CHANGE: {
            // Dispatch sequentially using wParam so rapid Stop -> Start coalescing never skips STARTING.
            const auto state = static_cast<GuiSessionState>(wParam);
            update_session_ui_state(state);
            return 0;
        }

        case WM_STUTTO_LANGUAGE_CHANGED: {
            UINT main_dpi = GetDpiForWindow(hwnd);
            if (main_dpi == 0) main_dpi = 96;
            create_theme_fonts(main_dpi);
            apply_fonts_to_main_controls();

            if (g_h_lbl_target) SetWindowTextW(g_h_lbl_target, i18n::tr(i18n::StrId::LblTargetProcess).data());
            if (g_h_lbl_sev_filter) SetWindowTextW(g_h_lbl_sev_filter, i18n::tr(i18n::StrId::LblSeverityFilter).data());
            if (g_h_btn_settings) SetWindowTextW(g_h_btn_settings, i18n::tr(i18n::StrId::BtnSettings).data());
            if (g_h_btn_session_summary) SetWindowTextW(g_h_btn_session_summary, i18n::tr(i18n::StrId::BtnBenchmark).data());
            if (g_h_btn_browse_target) SetWindowTextW(g_h_btn_browse_target, i18n::tr(i18n::StrId::Browse).data());
            if (g_h_btn_start) SetWindowTextW(g_h_btn_start, i18n::tr(i18n::StrId::BtnStart).data());
            if (g_h_btn_stop) SetWindowTextW(g_h_btn_stop, i18n::tr(i18n::StrId::BtnStop).data());
            if (g_h_btn_clear) SetWindowTextW(g_h_btn_clear, i18n::tr(i18n::StrId::BtnClear).data());
            if (g_h_btn_export) { KillTimer(hwnd, reinterpret_cast<UINT_PTR>(g_h_btn_export)); SetWindowTextW(g_h_btn_export, i18n::tr(i18n::StrId::BtnExportJson).data()); }
            if (g_h_btn_copy) { KillTimer(hwnd, reinterpret_cast<UINT_PTR>(g_h_btn_copy)); SetWindowTextW(g_h_btn_copy, i18n::tr(i18n::StrId::BtnCopyJson).data()); }
            if (g_h_btn_copy_card) { KillTimer(hwnd, reinterpret_cast<UINT_PTR>(g_h_btn_copy_card)); SetWindowTextW(g_h_btn_copy_card, i18n::tr(i18n::StrId::BtnCopyCard).data()); }
            if (g_h_btn_export_card) { KillTimer(hwnd, reinterpret_cast<UINT_PTR>(g_h_btn_export_card)); SetWindowTextW(g_h_btn_export_card, i18n::tr(i18n::StrId::BtnExportCard).data()); }

            if (g_h_combo_sev_filter) {
                const int cur_sev = static_cast<int>(SendMessageW(g_h_combo_sev_filter, CB_GETCURSEL, 0, 0));
                SendMessageW(g_h_combo_sev_filter, CB_RESETCONTENT, 0, 0);
                SendMessageW(g_h_combo_sev_filter, CB_ADDSTRING, 0, (LPARAM)i18n::tr(i18n::StrId::FilterAll).data());
                SendMessageW(g_h_combo_sev_filter, CB_ADDSTRING, 0, (LPARAM)i18n::tr(i18n::StrId::FilterWarningDanger).data());
                SendMessageW(g_h_combo_sev_filter, CB_ADDSTRING, 0, (LPARAM)i18n::tr(i18n::StrId::FilterDangerOnly).data());
                SendMessageW(g_h_combo_sev_filter, CB_SETCURSEL, (cur_sev >= 0 && cur_sev <= 2) ? cur_sev : 1, 0);
            }

            if (g_h_combo_process) {
                const int cur_proc = static_cast<int>(SendMessageW(g_h_combo_process, CB_GETCURSEL, 0, 0));
                if (SendMessageW(g_h_combo_process, CB_GETCOUNT, 0, 0) > 0) {
                    const LPARAM item0_data = SendMessageW(g_h_combo_process, CB_GETITEMDATA, 0, 0);
                    SendMessageW(g_h_combo_process, CB_DELETESTRING, 0, 0);
                    const int idx = static_cast<int>(SendMessageW(
                        g_h_combo_process, CB_INSERTSTRING, 0,
                        (LPARAM)i18n::tr(i18n::StrId::ProcessAllSystemWide).data()));
                    if (idx >= 0) {
                        SendMessageW(g_h_combo_process, CB_SETITEMDATA, idx, item0_data);
                    }
                    if (cur_proc == 0) {
                        SendMessageW(g_h_combo_process, CB_SETCURSEL, 0, 0);
                    }
                }
            }

            if (g_h_list_stutters) {
                const std::wstring_view col_titles[] = {
                    L"#",
                    i18n::tr(i18n::StrId::ColTime),
                    i18n::tr(i18n::StrId::ColProcess),
                    i18n::tr(i18n::StrId::ColReason),
                    i18n::tr(i18n::StrId::ColDuration),
                    i18n::tr(i18n::StrId::ColHypothesis),
                    i18n::tr(i18n::StrId::ColConfidence)
                };
                for (int ci = 0; ci < 7; ++ci) {
                    std::wstring title(col_titles[ci]);
                    LVCOLUMNW col{};
                    col.mask = LVCF_TEXT;
                    col.pszText = title.data();
                    ListView_SetColumn(g_h_list_stutters, ci, &col);
                }
                const int item_count = ListView_GetItemCount(g_h_list_stutters);
                for (int i = 0; i < item_count; ++i) {
                    LVITEMW lvi{};
                    lvi.mask = LVIF_PARAM;
                    lvi.iItem = i;
                    if (!ListView_GetItem(g_h_list_stutters, &lvi)) continue;
                    const uint32_t id = static_cast<uint32_t>(lvi.lParam);
                    for (const auto& rec : g_stutters) {
                        if (rec.id == id) {
                            const bool effective_redact = g_settings_config.redact || (rec.report && rec.report->redacted);
                            std::wstring w_proc = effective_redact ? L"[REDACTED]" : localized_process_name(rec);
                            std::wstring w_trig = localized_trigger_label(rec);
                            std::wstring w_dur;
                            if (rec.report && rec.report->trigger.source == TriggerSource::AUDIO_GLITCH) {
                                w_dur = i18n::tr_fmt(i18n::StrId::GlitchCountFmt, {std::to_wstring(rec.report->trigger.glitch_count)});
                            } else {
                                std::wostringstream oss_dur;
                                oss_dur << std::fixed << std::setprecision(1) << rec.duration_ms << L" ms";
                                w_dur = oss_dur.str();
                            }
                            std::wstring w_diag = localized_hypothesis_label(rec.top_hypothesis);
                            ListView_SetItemText(g_h_list_stutters, i, 2, w_proc.data());
                            ListView_SetItemText(g_h_list_stutters, i, 3, w_trig.data());
                            ListView_SetItemText(g_h_list_stutters, i, 4, w_dur.data());
                            ListView_SetItemText(g_h_list_stutters, i, 5, w_diag.data());
                            break;
                        }
                    }
                }
            }

            update_metrics_text();
            update_severity_filter_tooltip();
            sync_degraded_banner_from_controller(g_current_session_state);
            refresh_status_text_for_state(g_current_session_state);
            update_inspector(g_selected_stutter_index);
            relayout_main_window();
            RedrawWindow(hwnd, nullptr, nullptr, RDW_INVALIDATE | RDW_ERASE | RDW_ALLCHILDREN | RDW_UPDATENOW);
            return 0;
        }

        case WM_STUTTO_PREWARM_STATUS: {
            const bool prev_banner = g_degraded_banner_active;
            sync_degraded_banner_from_controller(g_current_session_state);
            if (prev_banner != g_degraded_banner_active || g_degraded_banner_active) {
                relayout_main_window();
                InvalidateRect(hwnd, nullptr, FALSE);
            }
            return 0;
        }

        case WM_POWERBROADCAST: {
            if ((wParam == PBT_APMRESUMESUSPEND || wParam == PBT_APMRESUMEAUTOMATIC) &&
                g_controller && !g_controller->is_busy() && g_settings_config.prewarm_etw_sessions) {
                g_controller->apply_prewarm_policy_async(
                    true, !stuttometer::is_minimal_provider_tier(g_settings_config.provider_tier));
            }
            return DefWindowProcW(hwnd, uMsg, wParam, lParam);
        }

        case WM_STUTTO_TRIGGER: {
            std::unique_ptr<TriggerGuiPayload> payload(reinterpret_cast<TriggerGuiPayload*>(lParam));
            if (payload) {
                auto report = std::make_unique<DiagnosticReport>(std::move(payload->report));
                if (g_settings_config.enable_osd &&
                    !stuttometer::should_suppress_event_context(report->event_context)) {
                    const double vblank_ref = (report->hardware_vblank_ms > 0.0)
                        ? report->hardware_vblank_ms
                        : report->present_threshold_ms;
                    const auto sev = stuttometer::classify_severity(report->trigger, vblank_ref, report->configured_warn_ratio);
                    if (stuttometer::meets_min_severity(sev, g_settings_config.min_osd_severity)) {
                        const uint64_t now_tick = GetTickCount64();
                        const uint64_t cooldown_ms = static_cast<uint64_t>(std::max(100.0, g_settings_config.cooldown_ms));
                        if (g_last_osd_toast_tick == 0 || (now_tick - g_last_osd_toast_tick) >= cooldown_ms) {
                            g_last_osd_toast_tick = now_tick;
                            g_osd_toast.show(*report, g_settings_config.osd_duration_ms, g_settings_config.osd_position);
                        }
                    }
                }
                handle_new_report(std::move(report), std::move(payload->raw_window));
            }
            return 0;
        }

        case WM_STUTTO_METRICS: {
            std::unique_ptr<GuiMetrics> metrics(reinterpret_cast<GuiMetrics*>(lParam));
            if (metrics) {
                if (metrics->total_events_recorded > 0) {
                    g_has_received_data = true;
                }

                update_metrics_text();
                update_clear_button_state();

                // Invalidate the telemetry badge region with inflation
                invalidate_telemetry_badge(hwnd);
            }
            return 0;
        }

        case WM_STUTTO_PROCESSES_UPDATED: {
            std::unique_ptr<ProcessList> procs(reinterpret_cast<ProcessList*>(lParam));
            handle_processes_updated(std::move(procs));
            return 0;
        }

        case WM_STUTTO_LOG: {
            std::unique_ptr<std::string> log_line(reinterpret_cast<std::string*>(lParam));
            if (log_line && !log_line->empty()) {
                g_has_received_data = true;
                append_engine_log(utf8_to_wstring(*log_line));
                if (g_selected_stutter_index < 0) {
                    update_inspector(-1);
                }
                update_clear_button_state();
            }
            return 0;
        }

        case WM_STUTTO_TARGET_ATTACHED: {
            if (!g_controller || !g_controller->is_capturing()) return 0;
            g_is_target_waiting = false;
            g_target_attach_tick = GetTickCount64();
            reset_osd_aggregation_state();
            update_session_ui_state(g_controller->current_state());
            update_metrics_text();

            invalidate_status_pill(hwnd);
            invalidate_telemetry_badge(hwnd);
            return 0;
        }

        case WM_STUTTO_TARGET_DETACHED: {
            if (!g_controller || !g_controller->is_capturing()) return 0;
            // Latch active gameplay duration from attach tick if attached
            if (g_target_attach_tick > 0) {
                g_capture_elapsed_seconds = (GetTickCount64() - g_target_attach_tick) / 1000;
                g_target_attach_tick = 0;
            }
            // Zero g_capture_start_tick so subsequent STOPPING/IDLE transitions do not
            // overwrite active gameplay time with total session time (including pre-launch wait).
            g_capture_start_tick = 0;
            g_is_target_waiting = false;
            reset_osd_aggregation_state();
            g_osd_toast.hide();
            update_metrics_text();

            // Auto-finish the capture session on target exit
            g_controller->stop_session_async();
            return 0;
        }

        // High-Contrast Control Coloring Handlers
        case WM_CTLCOLORSTATIC: {
            HDC hdcStatic = (HDC)wParam;
            HWND hCtl = (HWND)lParam;
            if (hCtl == g_h_edit_inspector) {
                SetBkColor(hdcStatic, COLOR_INPUT_BG);
                SetTextColor(hdcStatic, COLOR_TEXT_PRI);
                return (LRESULT)g_theme.br_input;
            }
            if (hCtl == g_h_lbl_target) {
                SetBkColor(hdcStatic, COLOR_HEADER_BG);
                SetTextColor(hdcStatic, COLOR_TEXT_LABEL);
                return (LRESULT)g_theme.br_header;
            }
            if (hCtl == g_h_lbl_sev_filter) {
                SetBkColor(hdcStatic, COLOR_BG);
                SetTextColor(hdcStatic, COLOR_TEXT_LABEL);
                return (LRESULT)g_theme.br_bg;
            }
            SetBkColor(hdcStatic, COLOR_BG);
            SetTextColor(hdcStatic, COLOR_TEXT_PRI);
            return (LRESULT)g_theme.br_bg;
        }

        case WM_CTLCOLOREDIT: {
            HDC hdcEdit = (HDC)wParam;
            HWND hCtl = (HWND)lParam;
            if (hCtl == g_h_edit_inspector) {
                SetBkColor(hdcEdit, COLOR_INPUT_BG);
                SetTextColor(hdcEdit, COLOR_TEXT_PRI);
                return (LRESULT)g_theme.br_input;
            }
            SetBkColor(hdcEdit, COLOR_INPUT_BG);
            SetTextColor(hdcEdit, COLOR_TEXT_PRI);
            return (LRESULT)g_theme.br_input;
        }

        case WM_CTLCOLORLISTBOX: {
            HDC hdcListBox = (HDC)wParam;
            SetBkColor(hdcListBox, COLOR_INPUT_BG);
            SetTextColor(hdcListBox, COLOR_TEXT_PRI);
            return (LRESULT)g_theme.br_input;
        }

        case WM_QUERYENDSESSION: {
            save_user_settings();
            return TRUE;
        }

        case WM_ENDSESSION: {
            if (wParam == TRUE) {
                if (g_controller) {
                    g_controller->shutdown();
                }
            }
            return 0;
        }

        case WM_CLOSE: {
            save_user_settings();
            ShowWindow(hwnd, SW_HIDE);
            DestroyWindow(hwnd);
            return 0;
        }

        case WM_DESTROY: {
            UnregisterHotKey(hwnd, ID_HOTKEY_TOGGLE_CAPTURE);

            g_osd_toast.destroy();
            stop_capture_sound();

            if (g_controller) {
                g_controller->shutdown();
            }

            MSG msg;
            while (PeekMessageW(&msg, hwnd, WM_STUTTO_STATE_CHANGE, WM_STUTTO_LANGUAGE_CHANGED, PM_REMOVE)) {
                if (msg.message == WM_STUTTO_TRIGGER && msg.lParam) {
                    delete reinterpret_cast<TriggerGuiPayload*>(msg.lParam);
                } else if (msg.message == WM_STUTTO_METRICS && msg.lParam) {
                    delete reinterpret_cast<GuiMetrics*>(msg.lParam);
                } else if (msg.message == WM_STUTTO_PROCESSES_UPDATED && msg.lParam) {
                    delete reinterpret_cast<ProcessList*>(msg.lParam);
                } else if (msg.message == WM_STUTTO_LOG && msg.lParam) {
                    delete reinterpret_cast<std::string*>(msg.lParam);
                }
            }

            g_controller.reset();
            g_stutters.clear();
            {
                std::lock_guard<std::mutex> lock(g_engine_logs_mutex);
                g_engine_logs.clear();
            }

            PostQuitMessage(0);
            return 0;
        }

        case WM_NCDESTROY: {
            // Clear global window handles after all child windows are destroyed
            g_hwnd_main = nullptr;
            g_h_settings_dlg = nullptr;
            g_h_sev_tooltip = nullptr;
            g_h_lbl_target = nullptr;
            g_h_combo_process = nullptr;
            g_h_btn_browse_target = nullptr;
            g_h_lbl_sev_filter = nullptr;
            g_h_combo_sev_filter = nullptr;
            g_h_btn_start = nullptr;
            g_h_btn_stop = nullptr;
            g_h_btn_settings = nullptr;
            g_h_btn_session_summary = nullptr;
            g_h_btn_clear = nullptr;
            g_h_btn_export = nullptr;
            g_h_btn_copy = nullptr;
            g_h_btn_export_card = nullptr;
            g_h_btn_copy_card = nullptr;
            g_h_list_stutters = nullptr;
            g_h_edit_inspector = nullptr;
            g_h_list_header = nullptr;

            // Destroy cached GDI objects & fonts after all child windows are destroyed
            g_theme.destroy();
            destroy_theme_fonts();
            break;
        }
    }
    return DefWindowProcW(hwnd, uMsg, wParam, lParam);
}

void relayout_main_window() {
    if (g_hwnd_main && IsWindow(g_hwnd_main)) {
        RECT rc;
        GetClientRect(g_hwnd_main, &rc);
        layout_controls(g_hwnd_main, rc.right - rc.left, rc.bottom - rc.top);
    }
}

} // namespace stuttometer::gui

// Win32 Application Entry Point
int WINAPI wWinMain(HINSTANCE hInstance, HINSTANCE /*hPrevInstance*/, PWSTR /*pCmdLine*/, int nCmdShow) {
    _wsetlocale(LC_ALL, L"C");  // Pin C locale before any wfmt/vswprintf_s call
    HRESULT hr_com = CoInitializeEx(NULL, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    if (!stuttometer::gui::CardRenderer::initialize()) {
        OutputDebugStringA("[Stuttometer] Warning: CardRenderer::initialize() failed. Visual cards disabled.\n");
    }

    INITCOMMONCONTROLSEX icex{};
    icex.dwSize = sizeof(icex);
    icex.dwICC = ICC_LISTVIEW_CLASSES | ICC_STANDARD_CLASSES | ICC_PROGRESS_CLASS | ICC_BAR_CLASSES | ICC_HOTKEY_CLASS;
    InitCommonControlsEx(&icex);

    stuttometer::gui::init_process_dark_mode();

    // Load user settings before initial window sizing so persisted ui_scale and ui_language apply on first paint
    stuttometer::gui::load_user_settings();
    stuttometer::gui::i18n::apply_config_language(stuttometer::gui::g_settings_config.ui_language);

    UINT init_dpi = GetDpiForSystem();
    if (init_dpi == 0) {
        init_dpi = 96;
        HDC screen = GetDC(NULL);
        if (screen) {
            init_dpi = GetDeviceCaps(screen, LOGPIXELSY);
            ReleaseDC(NULL, screen);
        }
    }

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(WNDCLASSEXW);
    wc.style = CS_HREDRAW | CS_VREDRAW;
    wc.lpfnWndProc = stuttometer::gui::MainWindowProc;
    wc.hInstance = hInstance;
    wc.hCursor = LoadCursor(NULL, IDC_ARROW);
    wc.hbrBackground = NULL; // Handled in WM_PAINT to eliminate flicker
    wc.lpszClassName = L"StuttometerMainWindowClass";

    HICON hIconBig = (HICON)LoadImageW(hInstance, MAKEINTRESOURCEW(IDI_APP_ICON), IMAGE_ICON,
        GetSystemMetricsForDpi(SM_CXICON, init_dpi), GetSystemMetricsForDpi(SM_CYICON, init_dpi), LR_DEFAULTCOLOR);
    HICON hIconSmall = (HICON)LoadImageW(hInstance, MAKEINTRESOURCEW(IDI_APP_ICON), IMAGE_ICON,
        GetSystemMetricsForDpi(SM_CXSMICON, init_dpi), GetSystemMetricsForDpi(SM_CYSMICON, init_dpi), LR_DEFAULTCOLOR);
    if (!hIconBig) hIconBig = LoadIconW(hInstance, MAKEINTRESOURCEW(IDI_APP_ICON));
    if (!hIconSmall) hIconSmall = hIconBig;

    wc.hIcon = hIconBig ? hIconBig : LoadIcon(NULL, IDI_APPLICATION);
    wc.hIconSm = hIconSmall ? hIconSmall : wc.hIcon;

    if (!RegisterClassExW(&wc)) {
        MessageBoxW(NULL, L"Failed to register window class.", L"Error", MB_OK | MB_ICONERROR);
        stuttometer::gui::stop_capture_sound();
    stuttometer::gui::CardRenderer::shutdown();
        if (SUCCEEDED(hr_com)) CoUninitialize();
        return 1;
    }

    // Query work area before sizing so ui_scale can be clamped to fit the screen
    RECT work_area{};
    SystemParametersInfoW(SPI_GETWORKAREA, 0, &work_area, 0);
    stuttometer::gui::apply_effective_ui_scale(
        stuttometer::gui::g_settings_config.ui_scale,
        init_dpi,
        work_area,
        stuttometer::gui::MAIN_WINDOW_STYLE);

    int base_w = stuttometer::gui::scale_px(stuttometer::gui::MAIN_BASE_CLIENT_W, init_dpi);
    int base_h = stuttometer::gui::scale_px(stuttometer::gui::MAIN_BASE_CLIENT_H, init_dpi);

    RECT rc = { 0, 0, base_w, base_h };
    // INTENTIONAL DESIGN DECISION:
    // Fixed window style (no WS_THICKFRAME / WS_MAXIMIZEBOX) guarantees a locked, clean dashboard window.
    DWORD dwStyle = stuttometer::gui::MAIN_WINDOW_STYLE;
    AdjustWindowRectExForDpi(&rc, dwStyle, FALSE, 0, init_dpi);

    int win_w = rc.right - rc.left;
    int win_h = rc.bottom - rc.top;

    // Center window on screen work area (accounting for Windows taskbar)
    int screen_w = work_area.right - work_area.left;
    int screen_h = work_area.bottom - work_area.top;
    int pos_x = work_area.left + (screen_w > win_w ? (screen_w - win_w) / 2 : 0);
    int pos_y = work_area.top + (screen_h > win_h ? (screen_h - win_h) / 2 : 0);

    HWND hwnd = CreateWindowExW(
        0,
        L"StuttometerMainWindowClass",
        L"Stuttometer - Real-Time ETW Stutter & Glitch Diagnostic Utility",
        dwStyle,
        pos_x, pos_y,
        win_w, win_h,
        NULL, NULL, hInstance, NULL
    );

    if (!hwnd) {
        MessageBoxW(NULL, L"Failed to create main application window.", L"Error", MB_OK | MB_ICONERROR);
        stuttometer::gui::stop_capture_sound();
    stuttometer::gui::CardRenderer::shutdown();
        if (SUCCEEDED(hr_com)) CoUninitialize();
        return 1;
    }

    if (hIconBig) SendMessageW(hwnd, WM_SETICON, ICON_BIG, (LPARAM)hIconBig);
    if (hIconSmall) SendMessageW(hwnd, WM_SETICON, ICON_SMALL, (LPARAM)hIconSmall);
    stuttometer::gui::apply_window_dark_titlebar(hwnd);

    ShowWindow(hwnd, nCmdShow);
    UpdateWindow(hwnd);

    MSG msg;
    while (GetMessageW(&msg, NULL, 0, 0)) {
        if (!hwnd || !IsDialogMessageW(hwnd, &msg)) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
    }

    if (hIconBig) DestroyIcon(hIconBig);
    if (hIconSmall && hIconSmall != hIconBig) DestroyIcon(hIconSmall);

    stuttometer::gui::stop_capture_sound();
    stuttometer::gui::CardRenderer::shutdown();
    if (SUCCEEDED(hr_com)) CoUninitialize();

    return static_cast<int>(msg.wParam);
}
