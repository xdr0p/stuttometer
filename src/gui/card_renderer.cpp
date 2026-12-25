#include "card_renderer.hpp"
#include "gui_string_utils.hpp"
#include "theme.hpp"
#include "stuttometer/internal/redaction_utils.hpp"
#include "stuttometer/internal/display_strings.hpp"
#include "stuttometer/internal/i18n.hpp"
#include "stuttometer/version.hpp"

#include <objidl.h>
#include <gdiplus.h>
#pragma comment(lib, "gdiplus.lib")

#include <mutex>
#include <algorithm>
#include <cmath>
#include <fstream>
#include <sstream>
#include <iomanip>
#include <vector>
#include <string>
#include <memory>
#include <cstring>

namespace stuttometer::gui {

inline Gdiplus::Color to_gdiplus_color(COLORREF c) {
    return Gdiplus::Color(255, GetRValue(c), GetGValue(c), GetBValue(c));
}

static std::mutex g_init_mutex;
static bool g_ever_initialized = false;
static bool g_is_initialized = false;
static ULONG_PTR g_gdiplus_token = 0;

static std::mutex g_render_mutex;

static int GetEncoderClsid(const WCHAR* format, CLSID* pClsid) {
    UINT num = 0;
    UINT size = 0;

    Gdiplus::GetImageEncodersSize(&num, &size);
    if (size == 0) return -1;

    std::vector<uint8_t> memory(size);
    auto* pImageCodecInfo = reinterpret_cast<Gdiplus::ImageCodecInfo*>(memory.data());

    if (Gdiplus::GetImageEncoders(num, size, pImageCodecInfo) != Gdiplus::Ok) {
        return -1;
    }

    for (UINT j = 0; j < num; ++j) {
        if (pImageCodecInfo[j].MimeType && wcscmp(pImageCodecInfo[j].MimeType, format) == 0) {
            *pClsid = pImageCodecInfo[j].Clsid;
            return static_cast<int>(j);
        }
    }
    return -1;
}

[[nodiscard]] inline std::pair<int,int>
compute_dib_dimensions(const CardRenderOptions& opts) noexcept {
    if (!std::isfinite(opts.dpi_scale) || opts.dpi_scale <= 0.0) {
        return { 0, 0 };
    }
    int w = static_cast<int>(std::lround(opts.base_width  * opts.dpi_scale));
    int h = static_cast<int>(std::lround(opts.base_height * opts.dpi_scale));
    if (w <= 0 || h <= 0 || w > 8192 || h > 8192) {
        return { 0, 0 };
    }
    return { w, h };
}

namespace detail {
std::wstring format_offset(double ms) {
    std::wstringstream ss;
    ss << std::showpos;
    if (std::abs(ms) >= 1000.0) {
        ss << std::fixed << std::setprecision(1) << (ms / 1000.0) << i18n::t("fmt.seconds");
    } else {
        ss << std::fixed << std::setprecision(0) << ms << i18n::t("fmt.milliseconds");
    }
    return ss.str();
}

[[nodiscard]] inline double sanitize_ms(double v) noexcept {
    return (std::isfinite(v) && v >= 0.0) ? v : 0.0;
}

struct AnchorAndPeak {
    bool   has_trigger_anchor{false};
    size_t trig_idx{0};
    size_t peak_idx{0};
    double peak_dur{0.0};
};

static AnchorAndPeak find_anchor_and_peak(const DiagnosticReport& report) noexcept {
    const size_t pt_count = report.frame_timeline.size();
    size_t trig_idx = 0;
    bool has_trigger_anchor = false;
    for (size_t i = 0; i < pt_count; ++i) {
        if (report.frame_timeline[i].is_trigger_frame) {
            trig_idx = i;
            has_trigger_anchor = true;
            break;
        }
    }

    size_t peak_idx = 0;
    double peak_dur = -1.0;
    for (size_t i = 0; i < pt_count; ++i) {
        const double d = sanitize_ms(report.frame_timeline[i].duration_ms);
        if (d > peak_dur) {
            peak_dur = d;
            peak_idx = i;
        }
    }
    if (peak_dur < 0.0) peak_dur = 0.0;

    // Prefer the anchor if it's the actual spike; else use the highest sample
    if (has_trigger_anchor && trig_idx < pt_count) {
        const double trig_d = sanitize_ms(report.frame_timeline[trig_idx].duration_ms);
        if (trig_d >= peak_dur) {
            peak_idx = trig_idx;
            peak_dur = trig_d;
        }
    }

    return { has_trigger_anchor, trig_idx, peak_idx, peak_dur };
}

struct TimelineScale {
    double max_ms{6.0};
    double step_ms{2.0};
};

static TimelineScale compute_timeline_scale(const DiagnosticReport& report) noexcept {
    const bool is_judder =
        (report.trigger.source == TriggerSource::FRAME_PACING_JUDDER ||
         report.trigger.reason == TriggerReason::CADENCE_JUDDER);

    double peak_dur = 0.0;
    if (!is_judder) {
        peak_dur = sanitize_ms(report.trigger.duration_ms);
    }
    for (const auto& pt : report.frame_timeline) {
        const double d = sanitize_ms(pt.duration_ms);
        if (d > peak_dur) peak_dur = d;
    }

    double raw_max = std::max(5.0, peak_dur * 1.30);
    if (std::isfinite(report.present_threshold_ms) && report.present_threshold_ms > 0.0) {
        if (peak_dur >= report.present_threshold_ms * 0.75) {
            raw_max = std::max(raw_max, report.present_threshold_ms * 1.15);
        }
    }
    raw_max = std::min(raw_max, 5000.0);

    static constexpr double kSteps[] = {
        1.0, 2.0, 2.5, 5.0, 10.0, 20.0, 25.0, 50.0, 100.0, 200.0, 500.0, 1000.0
    };
    double chosen_step = 1000.0;
    for (double step : kSteps) {
        if (std::ceil(raw_max / step) <= 5.0) {
            chosen_step = step;
            break;
        }
    }
    double max_ms = std::min(5000.0, std::ceil(raw_max / chosen_step) * chosen_step);
    if (max_ms < chosen_step) max_ms = chosen_step;
    return { max_ms, chosen_step };
}

struct PlotGeom {
    float side_margin;
    float content_w;
    float graph_y;
    float graph_h;
    float plot_x;
    float plot_y;
    float plot_w;
    float plot_h;
    float data_x_min;
    float data_x_max;
    float data_w;
};

[[nodiscard]] inline PlotGeom compute_plot_geom(int width, float s) noexcept {
    const float side_margin = 24.0f * s;
    const float content_w   = static_cast<float>(width) - (side_margin * 2.0f);
    const float graph_y     = 232.0f * s;
    const float graph_h     = 398.0f * s;
    const float plot_x      = side_margin + 60.0f * s;
    const float plot_y      = graph_y + 38.0f * s;
    const float plot_w      = content_w - 76.0f * s;
    const float plot_h      = graph_h - 62.0f * s;
    const float pad_x       = 10.0f * s;
    const float data_x_min  = plot_x + pad_x;
    const float data_x_max  = plot_x + plot_w - pad_x;
    const float data_w      = std::max(1.0f, data_x_max - data_x_min);
    return {
        side_margin, content_w, graph_y, graph_h,
        plot_x, plot_y, plot_w, plot_h,
        data_x_min, data_x_max, data_w
    };
}

[[nodiscard]] inline float timeline_x_at(const PlotGeom& pg, size_t idx, size_t pt_count) noexcept {
    if (pt_count <= 1) {
        return pg.data_x_min + pg.data_w * 0.5f;
    }
    if (pt_count <= 60) {
        const float slot_w = pg.data_w / static_cast<float>(pt_count);
        return pg.data_x_min + (static_cast<float>(idx) + 0.5f) * slot_w;
    }
    return pg.data_x_min + (static_cast<float>(idx) / static_cast<float>(pt_count - 1)) * pg.data_w;
}

Gdiplus::PointF compute_peak_pixel(
    const DiagnosticReport& report, int width, int /*height*/, float s
) {
    if (report.frame_timeline.empty()) {
        return Gdiplus::PointF(0.0f, 0.0f);
    }

    const PlotGeom pg = compute_plot_geom(width, s);
    const TimelineScale scale = compute_timeline_scale(report);

    const size_t pt_count = report.frame_timeline.size();
    const AnchorAndPeak ap = find_anchor_and_peak(report);

    const float px = timeline_x_at(pg, ap.peak_idx, pt_count);
    const double d_clamp = std::clamp(sanitize_ms(report.frame_timeline[ap.peak_idx].duration_ms), 0.0, scale.max_ms);
    const float py = pg.plot_y + pg.plot_h - static_cast<float>((d_clamp / scale.max_ms) * pg.plot_h);
    return Gdiplus::PointF(px, py);
}

double compute_peak_duration(const DiagnosticReport& report) {
    if (report.frame_timeline.empty()) {
        return report.trigger.duration_ms;
    }
    return find_anchor_and_peak(report).peak_dur;
}
} // namespace detail

// -----------------------------------------------------------------------------
// Rounded rectangle helper (GraphicsPath based) — mirrors the GUI's RoundRect
// -----------------------------------------------------------------------------
static std::unique_ptr<Gdiplus::GraphicsPath> make_rounded_path(const Gdiplus::RectF& rc, float radius) {
    auto path = std::make_unique<Gdiplus::GraphicsPath>();
    float d = radius * 2.0f;
    if (d > rc.Width)  d = rc.Width;
    if (d > rc.Height) d = rc.Height;
    if (d <= 0.0f) {
        path->AddRectangle(rc);
        return path;
    }
    path->AddArc(rc.X,                       rc.Y,                        d, d, 180.0f, 90.0f);
    path->AddArc(rc.GetRight() - d,          rc.Y,                        d, d, 270.0f, 90.0f);
    path->AddArc(rc.GetRight() - d,          rc.GetBottom() - d,          d, d,   0.0f, 90.0f);
    path->AddArc(rc.X,                       rc.GetBottom() - d,          d, d,  90.0f, 90.0f);
    path->CloseFigure();
    return path;
}

static void fill_rounded_rect(
    Gdiplus::Graphics& g,
    const Gdiplus::RectF& rc,
    float radius,
    Gdiplus::Brush* fill,
    Gdiplus::Pen* border
) {
    auto path = make_rounded_path(rc, radius);
    if (fill)   g.FillPath(fill, path.get());
    if (border) g.DrawPath(border, path.get());
}

// -----------------------------------------------------------------------------
// Friendly label formatters
// -----------------------------------------------------------------------------
static std::wstring format_trigger_reason_label(TriggerReason r) {
    return utf8_to_wide(display::trigger_reason_display(trigger_reason_to_string(r)));
}

static std::wstring format_trigger_source_label(TriggerSource s) {
    return utf8_to_wide(display::trigger_source_display(trigger_source_to_string(s)));
}

// -----------------------------------------------------------------------------
// Main rendering
// -----------------------------------------------------------------------------
static std::wstring attribution_title_label(AttributionTag tag) noexcept {
    switch (tag) {
        case AttributionTag::GAME_ENGINE:         return i18n::t("attr.game_engine");
        case AttributionTag::DWM_COMPOSITION:     return i18n::t("attr.dwm_composition");
        case AttributionTag::EXTERNAL_CONTENTION: return i18n::t("attr.external_contention");
        case AttributionTag::UNKNOWN:
        default:                                  return i18n::t("attr.unknown");
    }
}

static std::wstring format_span_label(double ms) {
    wchar_t buf[32]{};
    const double abs_ms = std::abs(ms);
    if (abs_ms >= 1000.0) {
        int n = wfmt(buf, L"%.1f", abs_ms / 1000.0);
        if (n > 0) {
            std::wstring result = buf;
            result += i18n::t("fmt.seconds");
            return result;
        }
    } else {
        int n = wfmt(buf, L"%.0f", abs_ms);
        if (n > 0) {
            std::wstring result = buf;
            result += i18n::t("fmt.milliseconds");
            return result;
        }
    }
    return buf;
}

static void draw_card(
    Gdiplus::Graphics& g,
    int width,
    int height,
    const DiagnosticReport& report,
    const CardRenderOptions& options
) {
    using namespace Gdiplus;

    const float s = static_cast<float>(options.dpi_scale);

    g.SetSmoothingMode(SmoothingModeAntiAlias);
    g.SetInterpolationMode(InterpolationModeHighQualityBicubic);
    g.SetTextRenderingHint(TextRenderingHintClearTypeGridFit);

    // --- Palette (aligned with Stuttometer 0.14.x Fluent Zinc dark theme) ---
    Color color_bg             = to_gdiplus_color(COLOR_BG);
    Color color_header_bg      = to_gdiplus_color(COLOR_HEADER_BG);
    Color color_header_border  = to_gdiplus_color(COLOR_HEADER_BORDER);
    Color color_card           = to_gdiplus_color(COLOR_CARD_BG);
    Color color_card_border    = to_gdiplus_color(COLOR_CARD_BORDER);
    Color color_card_divider   = to_gdiplus_color(COLOR_CARD_DIVIDER);
    Color color_input_bg       = to_gdiplus_color(COLOR_INPUT_BG);
    Color color_inset_border   = to_gdiplus_color(COLOR_INSET_BORDER);
    Color color_text_bright    = to_gdiplus_color(COLOR_TEXT_BRIGHT);
    Color color_text_label     = to_gdiplus_color(COLOR_TEXT_LABEL);
    Color color_text_muted     = to_gdiplus_color(COLOR_TEXT_MUTED);
    Color color_text_dim       = to_gdiplus_color(COLOR_TEXT_DIM);
    Color color_accent_emerald = to_gdiplus_color(COLOR_ACCENT_EMERALD);
    Color color_accent_amb     = to_gdiplus_color(COLOR_SEV_WARNING);

    Color color_attr = to_gdiplus_color(get_attribution_color(report.attribution));
    std::wstring attr_label = attribution_title_label(report.attribution);

    // ---- 1. Canvas Background ----
    SolidBrush bg_brush(color_bg);
    g.FillRectangle(&bg_brush, 0, 0, width, height);

    // --- Fonts ---
    FontFamily sans_family(L"Segoe UI");
    const FontFamily* pSans = sans_family.IsAvailable() ? &sans_family : FontFamily::GenericSansSerif();

    FontFamily mono_family(L"Consolas");
    const FontFamily* pMono = mono_family.IsAvailable() ? &mono_family : pSans;

    Font font_tag(pSans, 10.5f * s, FontStyleBold, UnitPixel);
    Font font_callout(pSans, 18.0f * s, FontStyleBold, UnitPixel);
    Font font_regular(pSans, 11.5f * s, FontStyleRegular, UnitPixel);
    Font font_bold(pSans, 11.5f * s, FontStyleBold, UnitPixel);
    Font font_small(pSans, 10.0f * s, FontStyleRegular, UnitPixel);
    Font font_small_bold(pSans, 10.5f * s, FontStyleBold, UnitPixel);
    Font font_mono(pMono, 10.0f * s, FontStyleRegular, UnitPixel);

    StringFormat fmt_left;
    fmt_left.SetAlignment(StringAlignmentNear);
    fmt_left.SetLineAlignment(StringAlignmentCenter);
    fmt_left.SetTrimming(StringTrimmingEllipsisCharacter);
    fmt_left.SetFormatFlags(StringFormatFlagsNoWrap);

    StringFormat fmt_right;
    fmt_right.SetAlignment(StringAlignmentFar);
    fmt_right.SetLineAlignment(StringAlignmentCenter);
    fmt_right.SetTrimming(StringTrimmingEllipsisCharacter);
    fmt_right.SetFormatFlags(StringFormatFlagsNoWrap);

    StringFormat fmt_center;
    fmt_center.SetAlignment(StringAlignmentCenter);
    fmt_center.SetLineAlignment(StringAlignmentCenter);
    fmt_center.SetFormatFlags(StringFormatFlagsNoWrap);

    StringFormat fmt_typo(StringFormat::GenericTypographic());
    fmt_typo.SetLineAlignment(StringAlignmentCenter);
    fmt_typo.SetFormatFlags(StringFormatFlagsNoWrap | StringFormatFlagsMeasureTrailingSpaces);

    SolidBrush br_bright(color_text_bright);
    SolidBrush br_label(color_text_label);
    SolidBrush br_muted(color_text_muted);
    SolidBrush br_dim(color_text_dim);
    SolidBrush br_card(color_card);
    Pen pen_card(color_card_border, 1.0f);

    const float side_margin = 24.0f * s;
    const float content_w   = static_cast<float>(width) - (side_margin * 2.0f);
    const bool effective_redact = options.redact || report.redacted;

    // =========================================================================
    // 1. FULL-BLEED HEADER BAND (y: 0..44)
    // =========================================================================
    {
        const float hdr_h = 44.0f * s;
        SolidBrush br_hdr(color_header_bg);
        g.FillRectangle(&br_hdr, 0.0f, 0.0f, static_cast<float>(width), hdr_h);
        Pen pen_hdr(color_header_border, 1.0f);
        g.DrawLine(&pen_hdr, 0.0f, hdr_h, static_cast<float>(width), hdr_h);

        // Right-aligned UTC timestamp
        std::wstring time_w = utf8_to_wide(report.timestamp_utc.empty() ? "N/A" : report.timestamp_utc);
        RectF time_meas;
        g.MeasureString(time_w.c_str(), -1, &font_mono, PointF(0.0f, 0.0f), &fmt_typo, &time_meas);
        const float time_w_px = std::min(320.0f * s, std::max(140.0f * s, time_meas.Width + 12.0f * s));
        RectF rc_time(static_cast<float>(width) - side_margin - time_w_px, 0.0f, time_w_px, hdr_h);
        g.DrawString(time_w.c_str(), -1, &font_mono, rc_time, &fmt_right, &br_muted);

        // Left: STUTTOMETER v<ver> · <target_process>
        std::string ver = report.tool_version.empty() ? std::string(stuttometer::TOOL_VERSION) : report.tool_version;
        std::wstring brand_w = L"STUTTOMETER";
        std::wstring ver_w   = L"v" + utf8_to_wide(ver);

        RectF brand_meas;
        g.MeasureString(brand_w.c_str(), -1, &font_tag, PointF(0.0f, 0.0f), &fmt_typo, &brand_meas);
        RectF rc_brand(side_margin, 0.0f, brand_meas.Width + 4.0f * s, hdr_h);
        g.DrawString(brand_w.c_str(), -1, &font_tag, rc_brand, &fmt_typo, &br_bright);

        RectF ver_meas;
        g.MeasureString(ver_w.c_str(), -1, &font_mono, PointF(0.0f, 0.0f), &fmt_typo, &ver_meas);
        const float ver_x = side_margin + brand_meas.Width + 8.0f * s;
        RectF rc_ver(ver_x, 0.0f, ver_meas.Width + 4.0f * s, hdr_h);
        g.DrawString(ver_w.c_str(), -1, &font_mono, rc_ver, &fmt_typo, &br_dim);

        std::string proc_name = effective_redact ? "Process_REDACTED" : report.target_process;
        if (!proc_name.empty() && report.target_process != report.attribution_process) {
            std::wstring proc_w = L"\u00B7  " + utf8_to_wide(proc_name);
            const float proc_x = ver_x + ver_meas.Width + 10.0f * s;
            const float proc_max_w = (rc_time.X - 16.0f * s) - proc_x;
            if (proc_max_w > 24.0f * s) {
                RectF rc_proc(proc_x, 0.0f, proc_max_w, hdr_h);
                g.DrawString(proc_w.c_str(), -1, &font_regular, rc_proc, &fmt_left, &br_label);
            }
        }
    }

    // ---- Outer 1px inset border (drawn AFTER header band so pixel (1,0) carries COLOR_INSET_BORDER) ----
    {
        Pen border_pen(color_inset_border, 1.0f);
        g.DrawRectangle(&border_pen, 0, 0, width - 1, height - 1);
    }

    // =========================================================================
    // 2. BLAME BANNER (y: 54..140, h: 86)
    // =========================================================================
    const float banner_y    = 54.0f * s;
    const float banner_h    = 86.0f * s;
    const float card_radius = 4.0f * s;

    RectF rc_banner(side_margin, banner_y, content_w, banner_h);
    fill_rounded_rect(g, rc_banner, card_radius, &br_card, &pen_card);

    uint64_t total_loss = report.dropped_events + report.producer_dropped_events + report.etw_events_lost;
    const bool kernel_degraded = stuttometer::is_kernel_etw_degraded(report);
    const bool has_row3_warning = (total_loss > 0) || kernel_degraded;
    const float row1_top_y = has_row3_warning ? (banner_y + 8.0f * s)  : (banner_y + 10.0f * s);
    const float row2_top_y = has_row3_warning ? (banner_y + 35.0f * s) : (banner_y + 40.0f * s);
    const float row3_top_y = banner_y + 62.0f * s;

    const bool is_unconfirmed = report.diagnoses.empty() || report.diagnoses[0].confidence <= 0.0;
    std::wstring conf_str;
    if (is_unconfirmed) {
        conf_str = i18n::t("conf.unconfirmed");
    } else {
        double top_confidence = report.diagnoses[0].confidence;
        std::wstring conf_tpl = i18n::t("conf.pct");
        size_t pct_pos = conf_tpl.find(L"{pct}");
        if (pct_pos != std::wstring::npos) {
            conf_tpl.replace(pct_pos, 5, std::to_wstring(static_cast<long long>(std::lround(top_confidence * 100.0))));
        }
        conf_str = conf_tpl;
    }

    // Row 1 Right: 6px colored dot + WCAG-safe neutral inline "<Category> · <Confidence>"
    float right_block_x = rc_banner.GetRight() - 16.0f * s;
    {
        const std::wstring sep_str = L"  \u00B7  ";
        RectF attr_meas, sep_meas, conf_meas;
        g.MeasureString(attr_label.c_str(), -1, &font_bold, PointF(0.0f, 0.0f), &fmt_typo, &attr_meas);
        g.MeasureString(sep_str.c_str(),    -1, &font_regular, PointF(0.0f, 0.0f), &fmt_typo, &sep_meas);
        g.MeasureString(conf_str.c_str(),   -1, &font_bold, PointF(0.0f, 0.0f), &fmt_typo, &conf_meas);

        const float dot_d = 6.0f * s;
        const float dot_gap = 7.0f * s;
        const float total_right_w = dot_d + dot_gap + attr_meas.Width + sep_meas.Width + conf_meas.Width;
        right_block_x = rc_banner.GetRight() - 16.0f * s - total_right_w;

        const float dot_y = row1_top_y + (24.0f * s - dot_d) * 0.5f;
        SolidBrush br_dot(color_attr);
        g.FillEllipse(&br_dot, right_block_x, dot_y, dot_d, dot_d);

        float cur_x = right_block_x + dot_d + dot_gap;
        RectF rc_attr(cur_x, row1_top_y, attr_meas.Width + 2.0f * s, 24.0f * s);
        g.DrawString(attr_label.c_str(), -1, &font_bold, rc_attr, &fmt_typo, &br_bright);
        cur_x += attr_meas.Width;

        RectF rc_sep(cur_x, row1_top_y, sep_meas.Width + 2.0f * s, 24.0f * s);
        g.DrawString(sep_str.c_str(), -1, &font_regular, rc_sep, &fmt_typo, &br_dim);
        cur_x += sep_meas.Width;

        RectF rc_conf_txt(cur_x, row1_top_y, conf_meas.Width + 2.0f * s, 24.0f * s);
        g.DrawString(conf_str.c_str(), -1, &font_bold, rc_conf_txt, &fmt_typo, is_unconfirmed ? &br_muted : &br_label);
    }

    // Row 1 Left: Culprit process / driver (bounded against right inline block)
    {
        std::string culprit = report.attribution_process;
        if (effective_redact || report.attribution_redacted) {
            culprit = get_redacted_module_name(culprit, true);
        }
        if (culprit.empty()) culprit = utf16_to_utf8(i18n::t("diag.unattributed"));
        std::wstring culprit_w = utf8_to_wide(culprit);

        const float culprit_x = side_margin + 16.0f * s;
        const float culprit_max_w = std::max(40.0f * s, (right_block_x - 16.0f * s) - culprit_x);
        RectF rc_culprit(culprit_x, row1_top_y, culprit_max_w, 24.0f * s);
        g.DrawString(culprit_w.c_str(), -1, &font_callout, rc_culprit, &fmt_left, &br_bright);
    }

    // Row 2: Diagnosis Summary
    {
        std::string summary = report.diagnoses.empty()
            ? utf16_to_utf8(i18n::t("diag.no_conclusive"))
            : report.diagnoses[0].summary;
        if (!report.diagnoses.empty() && (effective_redact || report.attribution_redacted)) {
            const auto ids = collect_report_ids(report);
            summary = redact_diagnosis_summary(report, report.diagnoses[0], ids);
        }
        std::wstring summary_w = utf8_to_wide(summary);
        RectF rc_sum(side_margin + 16.0f * s, row2_top_y, content_w - 32.0f * s, 20.0f * s);
        g.DrawString(summary_w.c_str(), -1, &font_regular, rc_sum, &fmt_left, &br_label);
    }

    // Row 3: Telemetry loss and/or degraded capture warning (amber alert)
    if (has_row3_warning) {
        wchar_t warn_buf[192]{};
        int warn_len = 0;
        if (total_loss > 0 && kernel_degraded) {
            warn_len = wfmt(warn_buf, i18n::t("warn.degraded_kernel_loss").c_str(),
                            static_cast<unsigned long long>(total_loss));
        } else if (total_loss > 0) {
            warn_len = wfmt(warn_buf, i18n::t("warn.degraded_telemetry_loss").c_str(),
                            static_cast<unsigned long long>(total_loss));
        } else if (stuttometer::is_full_provider_tier(report.provider_tier)) {
            warn_len = wfmt(warn_buf, i18n::t("warn.degraded_kernel_full").c_str());
        } else {
            warn_len = wfmt(warn_buf, i18n::t("warn.degraded_kernel_partial").c_str());
        }
        if (warn_len > 0) {
            RectF rc_loss(side_margin + 16.0f * s, row3_top_y, content_w - 32.0f * s, 16.0f * s);
            SolidBrush br_loss(color_accent_amb);
            g.DrawString(warn_buf, warn_len, &font_small_bold, rc_loss, &fmt_left, &br_loss);
        }
    }

    // =========================================================================
    // 3. UNIFIED 4-COLUMN HAIRLINE KPI STRIP (y: 150..222, h: 72)
    // =========================================================================
    const float grid_y = 150.0f * s;
    const float grid_h = 72.0f * s;
    const float col_w  = content_w / 4.0f;

    RectF rc_strip(side_margin, grid_y, content_w, grid_h);
    fill_rounded_rect(g, rc_strip, card_radius, &br_card, &pen_card);

    Pen pen_divider(color_card_divider, 1.0f);
    for (int i = 1; i < 4; ++i) {
        const float dx = side_margin + static_cast<float>(i) * col_w;
        g.DrawLine(&pen_divider, dx, grid_y + 12.0f * s, dx, grid_y + grid_h - 12.0f * s);
    }

    auto draw_kpi_col = [&](int index,
                            const wchar_t* title,
                            const std::wstring& main_val,
                            const std::wstring& sub_val,
                            Color val_color) {
        const float cell_x = side_margin + static_cast<float>(index) * col_w;
        RectF rc_title(cell_x + 14.0f * s, grid_y + 8.0f * s, col_w - 24.0f * s, 16.0f * s);
        g.DrawString(title, -1, &font_small_bold, rc_title, &fmt_left, &br_muted);

        SolidBrush br_val(val_color);
        RectF rc_main(cell_x + 14.0f * s, grid_y + 24.0f * s, col_w - 24.0f * s, 26.0f * s);
        g.DrawString(main_val.c_str(), -1, &font_callout, rc_main, &fmt_left, &br_val);

        RectF rc_sub(cell_x + 14.0f * s, grid_y + 50.0f * s, col_w - 24.0f * s, 16.0f * s);
        g.DrawString(sub_val.c_str(), -1, &font_small, rc_sub, &fmt_left, &br_dim);
    };

    const bool is_audio_event = (report.trigger.source == TriggerSource::AUDIO_GLITCH);
    const bool is_judder =
        (report.trigger.source == TriggerSource::FRAME_PACING_JUDDER ||
         report.trigger.reason == TriggerReason::CADENCE_JUDDER);

    // Col 1: Stall Duration / Judder Span
    {
        const std::wstring kpi1_title = is_judder ? i18n::t("kpi.judder_span") : i18n::t("kpi.stall_duration");
        std::wstring dur_main;
        std::wstring dur_sub;
        if (is_audio_event) {
            uint32_t gc = report.trigger.glitch_count > 0 ? report.trigger.glitch_count : 1;
            std::wstring ag_tpl = i18n::t("audio.glitch_x");
            size_t ag_pos = ag_tpl.find(L"{count}");
            if (ag_pos != std::wstring::npos) ag_tpl.replace(ag_pos, 7, std::to_wstring(gc));
            dur_main = ag_tpl;
            dur_sub  = i18n::t("audio.buffer_underrun");
        } else if (is_judder) {
            wchar_t dur_buf[32]{};
            wfmt(dur_buf, L"%.1f%s", detail::sanitize_ms(report.trigger.duration_ms), i18n::t("fmt.milliseconds").c_str());
            dur_main = dur_buf;

            std::wstring j_tpl = i18n::t("judder.alternations");
            size_t alt_pos = j_tpl.find(L"{alt}");
            if (alt_pos != std::wstring::npos) j_tpl.replace(alt_pos, 5, std::to_wstring(report.trigger.judder_alternations));
            size_t swing_pos = j_tpl.find(L"{swing}");
            if (swing_pos != std::wstring::npos) j_tpl.replace(swing_pos, 7, std::to_wstring(report.trigger.judder_max_swing_q100));
            dur_sub = j_tpl;
        } else {
            const double dur_ms = detail::sanitize_ms(report.trigger.duration_ms);
            wchar_t dur_buf[32]{};
            wfmt(dur_buf, L"%.1f%s", dur_ms, i18n::t("fmt.milliseconds").c_str());
            dur_main = dur_buf;

            const double base_ms = detail::sanitize_ms(report.trigger.baseline_avg_ms);
            double ratio = (std::isfinite(report.trigger.spike_ratio) && report.trigger.spike_ratio > 0.0)
                ? report.trigger.spike_ratio
                : ((base_ms > 0.0) ? (dur_ms / base_ms) : 0.0);

            if (ratio > 0.0 && base_ms > 0.0) {
                wchar_t ratio_buf[64]{};
                wfmt(ratio_buf, i18n::t("ratio.over_baseline").c_str(), ratio, base_ms);
                dur_sub = ratio_buf;
            } else if (ratio > 0.0) {
                wchar_t ratio_buf[32]{};
                wfmt(ratio_buf, i18n::t("ratio.spike").c_str(), ratio);
                dur_sub = ratio_buf;
            } else {
                dur_sub = i18n::t("fps.single_frame_stall");
            }
        }

        const double vblank_ref = (report.hardware_vblank_ms > 0.0)
            ? report.hardware_vblank_ms
            : report.present_threshold_ms;
        MetricSeverity sev = stuttometer::classify_severity(report.trigger, vblank_ref);
        Color val_color = to_gdiplus_color(get_severity_color(sev));
        draw_kpi_col(0, kpi1_title.c_str(), dur_main, dur_sub, val_color);
    }

    // Col 2: Effective Framerate
    {
        std::wstring fps_main;
        std::wstring fps_sub;
        Color val_color = color_text_bright;
        const double ref_dur_ms = is_judder
            ? (report.frame_timeline.empty() ? 0.0 : detail::compute_peak_duration(report))
            : detail::sanitize_ms(report.trigger.duration_ms);

        if (is_audio_event || ref_dur_ms <= 0.0) {
            fps_main = i18n::t("fps.n_a");
            fps_sub  = is_audio_event
                ? i18n::t("fps.audio_only")
                : (is_judder ? i18n::t("fps.no_samples") : i18n::t("fps.zero_duration"));
            val_color = color_text_muted;
        } else if (!std::isfinite(report.trigger.baseline_fps) || report.trigger.baseline_fps <= 0.0) {
            const double stall_fps = 1000.0 / ref_dur_ms;
            wchar_t fps_num[32]{};
            wfmt(fps_num, L"%.1f", stall_fps);
            fps_main = i18n::t("fps.na_arrow");
            size_t fpos = fps_main.find(L"{fps}");
            if (fpos != std::wstring::npos) fps_main.replace(fpos, 5, fps_num);
            fps_sub  = i18n::t("fps.baseline_unavailable");
        } else {
            const double base_fps = report.trigger.baseline_fps;
            const double stall_fps = 1000.0 / ref_dur_ms;
            wchar_t base_num[32]{};
            wchar_t stall_num[32]{};
            wfmt(base_num, L"%.1f", base_fps);
            wfmt(stall_num, L"%.1f", stall_fps);
            fps_main = i18n::t("fps.arrow");
            size_t bpos = fps_main.find(L"{base}");
            if (bpos != std::wstring::npos) fps_main.replace(bpos, 6, base_num);
            size_t spos = fps_main.find(L"{stall}");
            if (spos != std::wstring::npos) fps_main.replace(spos, 7, stall_num);

            if (stall_fps < base_fps) {
                const double drop_pct = ((base_fps - stall_fps) / base_fps) * 100.0;
                wchar_t drop_buf[48]{};
                wfmt(drop_buf, i18n::t("fps.drop_pct").c_str(), drop_pct);
                fps_sub = drop_buf;
            } else {
                fps_sub = i18n::t("fps.within_baseline");
            }
        }
        draw_kpi_col(1, i18n::t("kpi.effective_framerate").c_str(), fps_main, fps_sub, val_color);
    }

    // Col 3: Trigger
    {
        std::wstring src_main = format_trigger_reason_label(report.trigger.reason);
        std::wstring src_sub  = format_trigger_source_label(report.trigger.source);
        if (report.event_context.classification == EventContextClass::LOADING_SCREEN) {
            src_sub += L" \u00B7 " + i18n::t("ctx.loading_screen");
        } else if (report.event_context.classification == EventContextClass::STATE_TRANSITION) {
            src_sub += L" \u00B7 " + i18n::t("ctx.state_transition");
        }
        draw_kpi_col(2, i18n::t("kpi.trigger").c_str(), src_main, src_sub, color_text_label);
    }

    // Col 4: Execution Thread
    {
        std::wstring core_main = i18n::t("cpu.core");
        size_t cpu_pos = core_main.find(L"{index}");
        if (cpu_pos != std::wstring::npos) core_main.replace(cpu_pos, 7, std::to_wstring(static_cast<int>(report.trigger.cpu_index)));
        std::wstring tid_sub;
        if (effective_redact) {
            tid_sub = i18n::t("tid.redacted");
        } else if (report.trigger.target_tid == 0) {
            tid_sub = i18n::t("tid.na");
        } else {
            tid_sub = i18n::t("tid.tid");
            size_t tid_pos = tid_sub.find(L"{tid}");
            if (tid_pos != std::wstring::npos) tid_sub.replace(tid_pos, 5, std::to_wstring(report.trigger.target_tid));
        }
        draw_kpi_col(3, i18n::t("kpi.execution_thread").c_str(), core_main, tid_sub, color_text_label);
    }

    // =========================================================================
    // 4. FRAME GRAPH CARD (y: 232..630, h: 398)
    // =========================================================================
    const detail::PlotGeom pg = detail::compute_plot_geom(width, s);
    RectF rc_graph(side_margin, pg.graph_y, pg.content_w, pg.graph_h);
    fill_rounded_rect(g, rc_graph, card_radius, &br_card, &pen_card);

    const detail::TimelineScale scale = detail::compute_timeline_scale(report);

    // Graph Header (left title + right truthful metadata)
    {
        RectF rc_gh(side_margin + 16.0f * s, pg.graph_y + 10.0f * s, 260.0f * s, 20.0f * s);
        const std::wstring hdr = is_audio_event
            ? i18n::t("card.graph.audio_timeline")
            : i18n::t("card.graph.frame_pacing_timeline");
        auto old_hint = g.GetTextRenderingHint();
        g.SetTextRenderingHint(TextRenderingHintAntiAlias);
        g.DrawString(hdr.c_str(), -1, &font_small_bold, rc_gh, &fmt_left, &br_label);
        g.SetTextRenderingHint(old_hint);

        if (!is_audio_event && !report.frame_timeline.empty()) {
            const size_t n_frames = report.frame_timeline.size();
            std::wstringstream meta_ss;
            std::wstring frame_unit = (n_frames == 1) ? i18n::t("frame.singular") : i18n::t("frame.plural");
            size_t fpos = frame_unit.find(L"{count}");
            if (fpos != std::wstring::npos) frame_unit.replace(fpos, 7, std::to_wstring(n_frames));
            meta_ss << frame_unit;

            const double span_ms = std::abs(
                report.frame_timeline.back().offset_from_trigger_ms -
                report.frame_timeline.front().offset_from_trigger_ms
            );
            if (std::isfinite(span_ms) && span_ms > 0.0) {
                std::wstring span_tpl = i18n::t("timeline.window");
                size_t span_pos = span_tpl.find(L"{span}");
                if (span_pos != std::wstring::npos) span_tpl.replace(span_pos, 6, format_span_label(span_ms));
                meta_ss << span_tpl;
            }
            const double base_ms = detail::sanitize_ms(report.trigger.baseline_avg_ms);
            if (base_ms > 0.0) {
                std::wstring avg_tpl = i18n::t("timeline.avg_ms");
                size_t ms_pos = avg_tpl.find(L"{ms}");
                if (ms_pos != std::wstring::npos) avg_tpl.replace(ms_pos, 4, std::to_wstring(static_cast<int>(base_ms)));
                meta_ss << avg_tpl;
            }
            std::wstring range_tpl = i18n::t("timeline.range_ms");
            size_t max_pos = range_tpl.find(L"{max}");
            if (max_pos != std::wstring::npos) range_tpl.replace(max_pos, 5, std::to_wstring(static_cast<int>(scale.max_ms)));
            meta_ss << range_tpl;

            std::wstring meta_str = meta_ss.str();
            RectF rc_meta(side_margin + 280.0f * s, pg.graph_y + 10.0f * s, pg.content_w - 296.0f * s, 20.0f * s);
            g.DrawString(meta_str.c_str(), -1, &font_mono, rc_meta, &fmt_right, &br_dim);
        }
    }

    if (is_audio_event) {
        // ---- Audio glitch visualization: a stylized waveform panel ----
        RectF rc_inner(pg.plot_x, pg.plot_y, pg.plot_w, pg.plot_h);
        SolidBrush br_inner(color_input_bg);
        fill_rounded_rect(g, rc_inner, 4.0f * s, &br_inner, nullptr);

        float mid_y = pg.plot_y + pg.plot_h * 0.5f;
        Pen baseline_pen(color_accent_emerald, 1.5f * s);
        g.DrawLine(&baseline_pen, pg.plot_x + 20.0f * s, mid_y, pg.plot_x + pg.plot_w - 20.0f * s, mid_y);

        const float trig_x = pg.plot_x + pg.plot_w * 0.5f;
        Pen env_pen(Color(200, 245, 158, 11), 1.5f * s);
        env_pen.SetDashStyle(DashStyleDash);
        g.DrawLine(&env_pen, trig_x, pg.plot_y + 12.0f * s, trig_x, pg.plot_y + pg.plot_h - 12.0f * s);

        SolidBrush spike_br(color_accent_amb);
        RectF rc_pulse(trig_x - 6.0f * s, mid_y - 60.0f * s, 12.0f * s, 120.0f * s);
        fill_rounded_rect(g, rc_pulse, 3.0f * s, &spike_br, nullptr);

        RectF rc_msg(pg.plot_x, pg.plot_y + pg.plot_h + 4.0f * s, pg.plot_w, 16.0f * s);
        std::wstring msg = i18n::t("card.audio_msg");
        g.DrawString(msg.c_str(), -1, &font_regular, rc_msg, &fmt_center, &br_muted);
    } else {
        // ---- Normal frametime timeline ----
        const double max_ms = scale.max_ms;

        // Plot background (COLOR_INPUT_BG)
        {
            SolidBrush br_plot(color_input_bg);
            g.FillRectangle(&br_plot, pg.plot_x, pg.plot_y, pg.plot_w, pg.plot_h);
        }

        // Evenly-spaced horizontal gridlines
        Pen grid_pen(Color(255, 30, 41, 59), 1.0f);
        grid_pen.SetDashStyle(DashStyleDash);

        for (int k = 1; k <= 6; ++k) {
            const double ms_val = scale.step_ms * static_cast<double>(k);
            if (ms_val > max_ms * 0.95) break;
            float y_pos = pg.plot_y + pg.plot_h - static_cast<float>((ms_val / max_ms) * pg.plot_h);
            g.DrawLine(&grid_pen, pg.plot_x, y_pos, pg.plot_x + pg.plot_w, y_pos);

            wchar_t ms_buf[32]{};
            int ms_len = (ms_val >= 100.0)
                ? wfmt(ms_buf, L"%.0f%s", ms_val, i18n::t("fmt.milliseconds").c_str())
                : wfmt(ms_buf, L"%.1f%s", ms_val, i18n::t("fmt.milliseconds").c_str());
            RectF rc_lbl(side_margin + 2.0f * s, y_pos - 8.0f * s, 54.0f * s, 16.0f * s);
            g.DrawString(ms_buf, ms_len, &font_mono, rc_lbl, &fmt_right, &br_dim);
        }

        // Baseline avg reference line (clean dashed line; value shown in header metadata)
        const double base_avg_ms = detail::sanitize_ms(report.trigger.baseline_avg_ms);
        if (base_avg_ms > 0.0 && base_avg_ms < max_ms * 0.95) {
            float y_base = pg.plot_y + pg.plot_h - static_cast<float>((base_avg_ms / max_ms) * pg.plot_h);
            Pen base_pen(Color(160, 100, 116, 139), 1.0f);
            base_pen.SetDashStyle(DashStyleDot);
            g.DrawLine(&base_pen, pg.plot_x, y_base, pg.plot_x + pg.plot_w, y_base);
        }

        // Stutter threshold reference line (dashed amber, no in-plot text)
        if (std::isfinite(report.present_threshold_ms) &&
            report.present_threshold_ms > 0.0 &&
            report.present_threshold_ms < max_ms * 0.95) {
            float y_thresh = pg.plot_y + pg.plot_h - static_cast<float>((report.present_threshold_ms / max_ms) * pg.plot_h);
            Pen thresh_pen(Color(160, 245, 158, 11), 1.0f);
            thresh_pen.SetDashStyle(DashStyleDash);
            g.DrawLine(&thresh_pen, pg.plot_x, y_thresh, pg.plot_x + pg.plot_w, y_thresh);
        }

        if (report.frame_timeline.empty()) {
            RectF rc_empty(pg.plot_x, pg.plot_y, pg.plot_w, pg.plot_h);
            g.DrawString(i18n::t("card.graph.no_frames").c_str(),
                         -1, &font_regular, rc_empty, &fmt_center, &br_muted);
        } else {
            const size_t pt_count = report.frame_timeline.size();
            const detail::AnchorAndPeak ap = detail::find_anchor_and_peak(report);
            const float trig_x = detail::timeline_x_at(pg, ap.trig_idx, pt_count);
            const PointF peak  = detail::compute_peak_pixel(report, width, height, s);

            // Subtle vertical trigger marker (low-alpha so it doesn't trip bright-amber upper-plot guards)
            if (ap.has_trigger_anchor) {
                Pen trig_pen(Color(60, 245, 158, 11), 1.0f * s);
                trig_pen.SetDashStyle(DashStyleDash);
                g.DrawLine(&trig_pen, trig_x, pg.plot_y, trig_x, pg.plot_y + pg.plot_h);
            }

            const bool use_bars = (pt_count <= 60);
            float bar_w = 0.0f;

            if (use_bars) {
                const float slot_w = pg.data_w / static_cast<float>(pt_count);
                bar_w = std::clamp(slot_w * 0.62f, 4.0f * s, 20.0f * s);

                SolidBrush br_bar_fill(Color(175, 42, 111, 98));
                Pen pen_bar_edge(Color(140, 16, 185, 129), 1.0f);
                SolidBrush br_bar_peak(color_accent_amb);

                const float plot_bottom = pg.plot_y + pg.plot_h;
                for (size_t i = 0; i < pt_count; ++i) {
                    const float cx = detail::timeline_x_at(pg, i, pt_count);
                    const double d_clamp = std::clamp(detail::sanitize_ms(report.frame_timeline[i].duration_ms), 0.0, max_ms);
                    const float top_y = plot_bottom - static_cast<float>((d_clamp / max_ms) * pg.plot_h);
                    const float bh = std::max(2.0f * s, plot_bottom - top_y);
                    const float bx = cx - bar_w * 0.5f;
                    const float by = std::min(top_y, plot_bottom - 2.0f * s);

                    if (i == ap.peak_idx) {
                        g.FillRectangle(&br_bar_peak, bx, by, bar_w, bh);
                    } else {
                        g.FillRectangle(&br_bar_fill, bx, by, bar_w, bh);
                        g.DrawRectangle(&pen_bar_edge, bx, by, bar_w, bh);
                    }
                }
                // Ensure exact peak pixel is solidly amber without protruding above the bar edge
                g.FillRectangle(&br_bar_peak, peak.X - 1.5f * s, peak.Y, 3.0f * s, 2.0f * s);
            } else {
                // Sharp unsmoothed line (> 60 frames), with 2px column min/max bucketing when dense
                Pen curve_pen(color_accent_emerald, 1.5f * s);
                curve_pen.SetLineJoin(Gdiplus::LineJoinMiter);
                curve_pen.SetStartCap(Gdiplus::LineCapRound);
                curve_pen.SetEndCap(Gdiplus::LineCapRound);

                const int num_cols = std::clamp(static_cast<int>(pg.data_w / (2.0f * s)), 1, std::max(1, width));
                if (pt_count > static_cast<size_t>(num_cols)) {
                    struct ColBucket {
                        bool  used{false};
                        float first_y{0.0f};
                        float min_y{0.0f};
                        float min_y_x{0.0f};
                        float max_y{0.0f};
                        float last_y{0.0f};
                    };
                    std::vector<ColBucket> buckets(static_cast<size_t>(num_cols));
                    for (size_t i = 0; i < pt_count; ++i) {
                        const float px = detail::timeline_x_at(pg, i, pt_count);
                        const double d_clamp = std::clamp(detail::sanitize_ms(report.frame_timeline[i].duration_ms), 0.0, max_ms);
                        const float py = pg.plot_y + pg.plot_h - static_cast<float>((d_clamp / max_ms) * pg.plot_h);
                        const size_t col = std::min(
                            static_cast<size_t>(num_cols - 1),
                            (i * static_cast<size_t>(num_cols)) / pt_count
                        );
                        auto& b = buckets[col];
                        if (!b.used) {
                            b.used = true;
                            b.first_y = b.min_y = b.max_y = b.last_y = py;
                            b.min_y_x = px;
                        } else {
                            if (py < b.min_y) {
                                b.min_y = py;
                                b.min_y_x = px;
                            }
                            b.max_y = std::max(b.max_y, py);
                            b.last_y = py;
                        }
                    }

                    std::vector<PointF> poly_pts;
                    poly_pts.reserve(static_cast<size_t>(num_cols) * 4);
                    auto push_dedup = [&](float x, float y) {
                        if (poly_pts.empty() ||
                            std::abs(poly_pts.back().X - x) > 0.05f ||
                            std::abs(poly_pts.back().Y - y) > 0.05f) {
                            poly_pts.emplace_back(x, y);
                        }
                    };

                    const float col_step = pg.data_w / static_cast<float>(num_cols);
                    for (int c = 0; c < num_cols; ++c) {
                        const auto& b = buckets[static_cast<size_t>(c)];
                        if (!b.used) continue;
                        const float cx = pg.data_x_min + (static_cast<float>(c) + 0.5f) * col_step;
                        push_dedup(cx, b.first_y);
                        push_dedup(cx, b.max_y);
                        push_dedup(b.min_y_x, b.min_y);
                        push_dedup(cx, b.last_y);
                    }
                    if (poly_pts.size() > 1) {
                        g.DrawLines(&curve_pen, poly_pts.data(), static_cast<INT>(poly_pts.size()));
                    }
                } else {
                    std::vector<PointF> line_pts(pt_count);
                    for (size_t i = 0; i < pt_count; ++i) {
                        const float px = detail::timeline_x_at(pg, i, pt_count);
                        const double d_clamp = std::clamp(detail::sanitize_ms(report.frame_timeline[i].duration_ms), 0.0, max_ms);
                        const float py = pg.plot_y + pg.plot_h - static_cast<float>((d_clamp / max_ms) * pg.plot_h);
                        line_pts[i] = PointF(px, py);
                    }
                    g.DrawLines(&curve_pen, line_pts.data(), static_cast<INT>(line_pts.size()));
                }

                // Peak marker dot
                SolidBrush ring_fill(color_accent_amb);
                g.FillEllipse(&ring_fill, peak.X - 4.5f * s, peak.Y - 4.5f * s, 9.0f * s, 9.0f * s);
            }

            // ---- Floating peak callout badge (constant 8px clearance from marker outer edge) ----
            {
                const double peak_dur = detail::compute_peak_duration(report);
                wchar_t peak_buf[32]{};
                int peak_len = wfmt(peak_buf, L"%.1f%s", peak_dur, i18n::t("fmt.milliseconds").c_str());

                const float callout_w = 72.0f * s;
                const float callout_h = 22.0f * s;
                const float marker_half_w = use_bars ? (bar_w * 0.5f) : (4.5f * s);
                const float callout_gap   = 8.0f * s;

                float callout_x = peak.X + marker_half_w + callout_gap;
                float callout_y = peak.Y - (callout_h * 0.5f);

                if (callout_x + callout_w > pg.plot_x + pg.plot_w - 4.0f * s) {
                    callout_x = peak.X - marker_half_w - callout_gap - callout_w;
                }
                if (callout_x < pg.plot_x + 4.0f * s) {
                    callout_x = pg.plot_x + 4.0f * s;
                }
                if (callout_y < pg.plot_y + 4.0f * s) {
                    callout_y = pg.plot_y + 4.0f * s;
                }
                if (callout_y + callout_h > pg.plot_y + pg.plot_h - 8.0f * s) {
                    callout_y = pg.plot_y + pg.plot_h - callout_h - 8.0f * s;
                }

                RectF rc_callout(callout_x, callout_y, callout_w, callout_h);
                SolidBrush br_callout_bg(Color(255, 24, 30, 43));
                Pen pen_callout(Color(255, 51, 65, 85), 1.0f);
                fill_rounded_rect(g, rc_callout, 3.0f * s, &br_callout_bg, &pen_callout);

                SolidBrush br_peak_txt(color_accent_amb);
                RectF rc_callout_txt(callout_x, callout_y + 0.5f * s, callout_w, callout_h);
                g.DrawString(peak_buf, peak_len, &font_bold, rc_callout_txt, &fmt_center, &br_peak_txt);
            }

            // ---- Clamped & collision-free X-axis milestone labels ----
            {
                const float lbl_y = pg.plot_y + pg.plot_h + 4.0f * s;
                const float lbl_h = 16.0f * s;

                std::wstring left_lbl  = detail::format_offset(report.frame_timeline.front().offset_from_trigger_ms);
                std::wstring right_lbl = detail::format_offset(report.frame_timeline.back().offset_from_trigger_ms);

                RectF left_meas, right_meas;
                g.MeasureString(left_lbl.c_str(),  -1, &font_mono, PointF(0.0f, 0.0f), &fmt_typo, &left_meas);
                g.MeasureString(right_lbl.c_str(), -1, &font_mono, PointF(0.0f, 0.0f), &fmt_typo, &right_meas);
                const float left_w  = std::min(100.0f * s, left_meas.Width + 6.0f * s);
                const float right_w = std::min(100.0f * s, right_meas.Width + 6.0f * s);

                bool show_left  = (pt_count > 1);
                bool show_right = (pt_count > 1);

                if (ap.has_trigger_anchor) {
                    const double max_abs_offset_ms = std::max(
                        std::abs(report.frame_timeline.front().offset_from_trigger_ms),
                        std::abs(report.frame_timeline.back().offset_from_trigger_ms)
                    );
                    std::wstring center_lbl = detail::format_center_label(max_abs_offset_ms);
                    RectF center_meas;
                    g.MeasureString(center_lbl.c_str(), -1, &font_mono, PointF(0.0f, 0.0f), &fmt_typo, &center_meas);
                    const float center_w = std::min(150.0f * s, center_meas.Width + 8.0f * s);

                    float center_x = trig_x - center_w * 0.5f;
                    const StringFormat* p_center_fmt = &fmt_center;
                    if (center_x < pg.plot_x) {
                        center_x = pg.plot_x;
                        p_center_fmt = &fmt_left;
                    } else if (center_x + center_w > pg.plot_x + pg.plot_w) {
                        center_x = pg.plot_x + pg.plot_w - center_w;
                        p_center_fmt = &fmt_right;
                    }

                    const float min_gap = 8.0f * s;
                    if (pg.plot_x + left_w + min_gap > center_x) {
                        show_left = false;
                    }
                    if (center_x + center_w + min_gap > pg.plot_x + pg.plot_w - right_w) {
                        show_right = false;
                    }

                    RectF rc_center(center_x, lbl_y, center_w, lbl_h);
                    g.DrawString(center_lbl.c_str(), -1, &font_mono, rc_center, p_center_fmt, &br_bright);
                }

                if (show_left) {
                    RectF rc_left(pg.plot_x, lbl_y, left_w, lbl_h);
                    g.DrawString(left_lbl.c_str(), -1, &font_mono, rc_left, &fmt_left, &br_muted);
                }
                if (show_right) {
                    RectF rc_right(pg.plot_x + pg.plot_w - right_w, lbl_y, right_w, lbl_h);
                    g.DrawString(right_lbl.c_str(), -1, &font_mono, rc_right, &fmt_right, &br_muted);
                }
            }
        }
    }

    // =========================================================================
    // 5. FOOTER (y: 636..660)
    // =========================================================================
    {
        const float footer_y = 636.0f * s;
        RectF rc_fl(side_margin, footer_y, 600.0f * s, 24.0f * s);
        g.DrawString(
            i18n::t("card.footer.stuttometer").c_str(),
            -1, &font_small, rc_fl, &fmt_left, &br_dim);

        RectF rc_fr(static_cast<float>(width) - side_margin - 300.0f * s, footer_y, 300.0f * s, 24.0f * s);
        g.DrawString(i18n::t("card.footer.github").c_str(),
                     -1, &font_small, rc_fr, &fmt_right, &br_dim);
    }
}

// -----------------------------------------------------------------------------
// Public API (unchanged signatures & semantics)
// -----------------------------------------------------------------------------
bool CardRenderer::initialize() noexcept {
    try {
        std::lock_guard<std::mutex> lock(g_init_mutex);
        if (g_is_initialized) {
            return true; // Idempotent
        }
        if (g_ever_initialized) {
            return false; // One-shot: no re-init after shutdown
        }

        Gdiplus::GdiplusStartupInput input;
        input.GdiplusVersion = 1;
        input.DebugEventCallback = nullptr;
        input.SuppressBackgroundThread = FALSE;
        input.SuppressExternalCodecs = FALSE;

        if (Gdiplus::GdiplusStartup(&g_gdiplus_token, &input, nullptr) == Gdiplus::Ok) {
            g_is_initialized = true;
            g_ever_initialized = true;
            return true;
        }
        return false;
    } catch (...) {
        return false;
    }
}

void CardRenderer::shutdown() noexcept {
    try {
        std::lock_guard<std::mutex> render_lock(g_render_mutex);
        std::lock_guard<std::mutex> init_lock(g_init_mutex);
        if (g_is_initialized) {
            Gdiplus::GdiplusShutdown(g_gdiplus_token);
            g_is_initialized = false;
        }
    } catch (...) {
    }
}

bool CardRenderer::is_initialized() noexcept {
    std::lock_guard<std::mutex> lock(g_init_mutex);
    return g_is_initialized;
}

std::vector<uint8_t> CardRenderer::render_card_to_png_bytes(
    const DiagnosticReport& report,
    const CardRenderOptions& options
) noexcept {
    try {
        std::lock_guard<std::mutex> lock(g_render_mutex);
        if (!is_initialized()) {
            return {};
        }

        if (options.base_width <= 0 || options.base_height <= 0 ||
            !std::isfinite(options.dpi_scale) || options.dpi_scale <= 0.0) {
            return {};
        }

        const auto [final_w, final_h] = compute_dib_dimensions(options);
        if (final_w <= 0 || final_h <= 0) {
            return {};
        }

        std::vector<uint8_t> result;
        {
            Gdiplus::Bitmap bitmap(final_w, final_h, PixelFormat24bppRGB);
            if (bitmap.GetLastStatus() != Gdiplus::Ok) {
                return {};
            }

            {
                Gdiplus::Graphics g(&bitmap);
                if (g.GetLastStatus() != Gdiplus::Ok) {
                    return {};
                }
                draw_card(g, final_w, final_h, report, options);
            } // Flush Graphics

            IStream* pStream = nullptr;
            if (CreateStreamOnHGlobal(nullptr, TRUE, &pStream) == S_OK && pStream) {
                struct StreamGuard {
                    IStream* s{nullptr};
                    ~StreamGuard() noexcept { if (s) s->Release(); }
                } stream_guard{pStream};

                CLSID pngClsid;
                if (GetEncoderClsid(L"image/png", &pngClsid) != -1) {
                    if (bitmap.Save(pStream, &pngClsid, nullptr) == Gdiplus::Ok) {
                        STATSTG stat{};
                        if (SUCCEEDED(pStream->Stat(&stat, STATFLAG_NONAME)) && stat.cbSize.QuadPart > 0) {
                            if (stat.cbSize.QuadPart > MAXDWORD) { return {}; }
                            LARGE_INTEGER zero{};
                            zero.QuadPart = 0;
                            pStream->Seek(zero, STREAM_SEEK_SET, nullptr);
                            result.resize(static_cast<size_t>(stat.cbSize.QuadPart));
                            ULONG read = 0;
                            if (FAILED(pStream->Read(result.data(), static_cast<ULONG>(result.size()), &read)) ||
                                read != result.size()) {
                                result.clear();
                                return {};
                            }
                        }
                    }
                }
            }
        }

        return result;
    } catch (...) {
        return {};
    }
}

bool CardRenderer::save_card_to_png(
    const DiagnosticReport& report,
    const std::filesystem::path& file_path,
    const CardRenderOptions& options
) noexcept {
    try {
        std::vector<uint8_t> bytes = render_card_to_png_bytes(report, options);
        if (bytes.empty()) {
            return false;
        }

        if (file_path.has_parent_path()) {
            std::error_code ec;
            std::filesystem::create_directories(file_path.parent_path(), ec);
        }

        std::ofstream out(file_path, std::ios::binary);
        if (!out.is_open()) {
            return false;
        }
        out.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
        out.flush();
        return out.good();
    } catch (...) {
        return false;
    }
}

std::vector<uint8_t> CardRenderer::render_card_to_dib_bytes(
    const DiagnosticReport& report,
    const CardRenderOptions& options
) noexcept {
    try {
        std::lock_guard<std::mutex> lock(g_render_mutex);
        if (!is_initialized()) {
            return {};
        }

        if (options.base_width <= 0 || options.base_height <= 0 ||
            !std::isfinite(options.dpi_scale) || options.dpi_scale <= 0.0) {
            return {};
        }

        const auto [final_w, final_h] = compute_dib_dimensions(options);
        if (final_w <= 0 || final_h <= 0) {
            return {};
        }

        Gdiplus::Bitmap bitmap(final_w, final_h, PixelFormat24bppRGB);
        if (bitmap.GetLastStatus() != Gdiplus::Ok) {
            return {};
        }

        {
            Gdiplus::Graphics g(&bitmap);
            if (g.GetLastStatus() != Gdiplus::Ok) {
                return {};
            }
            draw_card(g, final_w, final_h, report, options);
        } // Flush Graphics

        HBITMAP hbm = nullptr;
        if (bitmap.GetHBITMAP(to_gdiplus_color(COLOR_BG), &hbm) != Gdiplus::Ok || !hbm) {
            return {};
        }
        struct BitmapGuard {
            HBITMAP bm{nullptr};
            ~BitmapGuard() noexcept { if (bm) DeleteObject(bm); }
        } bm_guard{hbm};

        DWORD row_stride = ((final_w * 3 + 3) & ~3);
        DWORD image_bytes = row_stride * final_h;
        DWORD total_size = sizeof(BITMAPINFOHEADER) + image_bytes;

        std::vector<uint8_t> dib(total_size);
        auto* bih = reinterpret_cast<BITMAPINFOHEADER*>(dib.data());
        std::memset(bih, 0, sizeof(BITMAPINFOHEADER));
        bih->biSize = sizeof(BITMAPINFOHEADER);
        bih->biWidth = final_w;
        bih->biHeight = final_h; // Positive => bottom-up
        bih->biPlanes = 1;
        bih->biBitCount = 24;
        bih->biCompression = BI_RGB;
        bih->biSizeImage = image_bytes;

        uint8_t* pPixels = dib.data() + sizeof(BITMAPINFOHEADER);
        HDC screen_dc = GetDC(nullptr);
        if (!screen_dc) {
            return {};
        }
        BITMAPINFO bi{};
        bi.bmiHeader = *bih;
        int lines = GetDIBits(screen_dc, hbm, 0, final_h, pPixels, &bi, DIB_RGB_COLORS);
        ReleaseDC(nullptr, screen_dc);

        if (lines != final_h) {
            return {};
        }

        return dib;
    } catch (...) {
        return {};
    }
}

bool CardRenderer::copy_card_to_clipboard(
    HWND owner_hwnd,
    const DiagnosticReport& report,
    const CardRenderOptions& options
) noexcept {
    try {
        std::vector<uint8_t> dib = render_card_to_dib_bytes(report, options);
        if (dib.empty()) {
            return false;
        }

        HGLOBAL hGlobal = GlobalAlloc(GMEM_MOVEABLE, dib.size());
        if (!hGlobal) {
            return false;
        }

        void* pBuf = GlobalLock(hGlobal);
        if (!pBuf) {
            GlobalFree(hGlobal);
            return false;
        }
        std::memcpy(pBuf, dib.data(), dib.size());
        GlobalUnlock(hGlobal);

        if (!OpenClipboard(owner_hwnd)) {
            GlobalFree(hGlobal);
            return false;
        }
        EmptyClipboard();
        if (!SetClipboardData(CF_DIB, hGlobal)) {
            GlobalFree(hGlobal);
            CloseClipboard();
            return false;
        }
        CloseClipboard();
        return true;
    } catch (...) {
        return false;
    }
}

} // namespace stuttometer::gui
