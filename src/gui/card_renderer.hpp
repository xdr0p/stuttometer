#pragma once
#include "gui_language.hpp"

#include "stuttometer/correlator.hpp"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <objidl.h>
#include <gdiplus.h>
#include <vector>
#include <string>
#include <cstdint>
#include <filesystem>

namespace stuttometer::gui {

namespace detail {
    [[nodiscard]] std::wstring format_offset(double ms);

    [[nodiscard]] inline std::wstring format_center_label(double max_abs_offset_ms) {
        return (max_abs_offset_ms >= 1000.0) ? STUTTO_TEXT(L"Trigger (0.0 s)", L"触发 (0 s)") : STUTTO_TEXT(L"Trigger (0 ms)", L"触发 (0 ms)");
    }

    /**
     * Computes exact peak PointF in bitmap pixels from report timeline geometry.
     * Follows the trigger-preference logic: prefers the anchor/trigger frame if its
     * duration is at least as large as the max duration sample; otherwise uses the
     * highest duration sample in the timeline.
     */
    [[nodiscard]] Gdiplus::PointF compute_peak_pixel(
        const DiagnosticReport& report, int width, int /*height*/, float s
    );

    /**
     * Computes exact peak duration in milliseconds matching compute_peak_pixel.
     */
    [[nodiscard]] double compute_peak_duration(const DiagnosticReport& report);
}

struct CardRenderOptions {
    int base_width{1200};
    int base_height{675};
    double dpi_scale{1.0};
    bool redact{false};
};

class CardRenderer {
public:
    [[nodiscard]] static bool initialize() noexcept;
    static void shutdown() noexcept;
    [[nodiscard]] static bool is_initialized() noexcept;

    // Export to PNG file on disk
    [[nodiscard]] static bool save_card_to_png(
        const DiagnosticReport& report,
        const std::filesystem::path& file_path,
        const CardRenderOptions& options = {}
    ) noexcept;

    // Export to memory buffer for testing / verification (returns empty vector on failure)
    [[nodiscard]] static std::vector<uint8_t> render_card_to_png_bytes(
        const DiagnosticReport& report,
        const CardRenderOptions& options = {}
    ) noexcept;

    // Export to DIB memory buffer (BITMAPINFOHEADER + 24bpp RGB pixels, returns empty vector on failure)
    [[nodiscard]] static std::vector<uint8_t> render_card_to_dib_bytes(
        const DiagnosticReport& report,
        const CardRenderOptions& options = {}
    ) noexcept;

    // Direct Windows clipboard copy (CF_DIB format)
    [[nodiscard]] static bool copy_card_to_clipboard(
        HWND owner_hwnd,
        const DiagnosticReport& report,
        const CardRenderOptions& options = {}
    ) noexcept;
};

} // namespace stuttometer::gui
