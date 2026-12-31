#ifndef _CRT_SECURE_NO_WARNINGS
#define _CRT_SECURE_NO_WARNINGS
#endif

// ==============================================================================
// NOTE ON LAYOUT CONSTANTS:
// All pixel coordinates, dimensions, padding, and offsets asserted in this test
// suite represent strict, deterministic visual rendering contracts for PNG card
// export. They are intentionally defined as literal values to prevent silent UI
// regressions or layout drift across rendering backend changes.
// ==============================================================================

#include "test_common.hpp"
#include "card_renderer.hpp"
#include "theme.hpp"
#include "gui_i18n.hpp"
#include "osd_toast.hpp"
#include "stuttometer/internal/redaction_utils.hpp"
#include "stuttometer/version.hpp"

#include <windows.h>
#include <gdiplus.h>
#include <locale.h>
#include <iostream>
#include <vector>
#include <cstdint>
#include <cmath>
#include <cstdlib>
#include <string_view>
#include <algorithm>
#include <sstream>
#include <iomanip>

using namespace stuttometer;
using namespace stuttometer::gui;

static DiagnosticReport create_dummy_report() {
    DiagnosticReport report;
    report.tool_version = std::string(stuttometer::TOOL_VERSION);
    report.timestamp_utc = "2026-09-15 01:00:00 UTC";
    report.target_process = "Cyberpunk2077.exe";
    report.trigger.source = TriggerSource::DXGI_PRESENT_STUTTER;
    report.trigger.reason = TriggerReason::RELATIVE_SPIKE;
    report.trigger.duration_ms = 45.5;
    report.trigger.baseline_fps = 60.0;
    report.trigger.baseline_avg_ms = 16.67;
    report.trigger.spike_ratio = 2.74;
    report.trigger.target_pid = 4321;
    report.trigger.target_tid = 8765;
    report.trigger.cpu_index = 4;
    report.present_threshold_ms = 25.0;

    report.attribution = AttributionTag::GAME_ENGINE;
    report.attribution_process = "Cyberpunk2077.exe";
    report.attribution_pid = 4321;

    Diagnosis diag;
    diag.rank = 1;
    diag.hypothesis = "game_render_thread_stall";
    diag.confidence = 0.92;
    diag.summary = "Render thread execution stall on Core 4";
    report.diagnoses.push_back(diag);

    report.frame_timeline.reserve(1024);
    for (int i = -512; i < 512; ++i) {
        FrameTimelinePoint pt;
        pt.frame_index = static_cast<uint32_t>(i + 512);
        pt.relative_index = i;
        pt.duration_ms = (i == 0) ? 45.5 : (16.67 + (std::sin(i * 0.1) * 2.0));
        pt.offset_from_trigger_ms = static_cast<double>(i) * 16.67;
        pt.is_trigger_frame = (i == 0);
        pt.is_pacing_stall = (pt.duration_ms >= 25.0);
        report.frame_timeline.push_back(pt);
    }

    return report;
}

static uint32_t parse_be32(const uint8_t* p) {
    return (static_cast<uint32_t>(p[0]) << 24) |
           (static_cast<uint32_t>(p[1]) << 16) |
           (static_cast<uint32_t>(p[2]) << 8)  |
           static_cast<uint32_t>(p[3]);
}

// Test 1: COM & GDI+ Startup / Shutdown & Idempotency
static void test_initialization() {
    std::cout << "[TEST 1] Testing CardRenderer GDI+ startup and shutdown semantics...\n";
    HRESULT hr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    STUTTO_ASSERT(SUCCEEDED(hr) || hr == S_FALSE);

    // Initial startup
    bool ok1 = CardRenderer::initialize();
    STUTTO_ASSERT(ok1 && "GDI+ startup failed in test_card_renderer");
    STUTTO_ASSERT(CardRenderer::is_initialized());

    // Idempotent re-entry
    bool ok2 = CardRenderer::initialize();
    STUTTO_ASSERT(ok2 && "GDI+ re-entrant initialize must succeed");
    STUTTO_ASSERT(CardRenderer::is_initialized());

    std::cout << "  -> Initialization and idempotency PASSED.\n";
}

// Test 2: PNG Encoding & Header Validation (with Nit 1 fix)
static void test_png_encoding_and_sampling() {
    std::cout << "[TEST 2] Testing PNG encoding, IHDR chunk validation, and pixel sampling...\n";

    // Unit assertions for detail::format_offset
    STUTTO_ASSERT(stuttometer::gui::detail::format_offset(-83.0) == L"-83 ms");
    STUTTO_ASSERT(stuttometer::gui::detail::format_offset(83.0) == L"+83 ms");
    STUTTO_ASSERT(stuttometer::gui::detail::format_offset(-1500.0) == L"-1.5 s");
    STUTTO_ASSERT(stuttometer::gui::detail::format_offset(1500.0) == L"+1.5 s");
    STUTTO_ASSERT(stuttometer::gui::detail::format_offset(0.0) == L"+0 ms");
    STUTTO_ASSERT(stuttometer::gui::detail::format_offset(-1000.0) == L"-1.0 s");
    STUTTO_ASSERT(stuttometer::gui::detail::format_offset(1000.0) == L"+1.0 s");
    STUTTO_ASSERT(stuttometer::gui::detail::format_offset(-999.0) == L"-999 ms");
    STUTTO_ASSERT(stuttometer::gui::detail::format_offset(999.0) == L"+999 ms");

    auto report = create_dummy_report();

    CardRenderOptions opts;
    opts.base_width = 1200;
    opts.base_height = 675;
    opts.dpi_scale = 1.0;

    auto bytes = CardRenderer::render_card_to_png_bytes(report, opts);
    STUTTO_ASSERT(!bytes.empty() && "PNG byte vector must not be empty");
    STUTTO_ASSERT(bytes.size() > 33 && "PNG byte vector too small for valid header");

    // 8-byte PNG signature
    const uint8_t png_magic[] = { 0x89, 0x50, 0x4E, 0x47, 0x0D, 0x0A, 0x1A, 0x0A };
    for (size_t i = 0; i < 8; ++i) {
        STUTTO_ASSERT(bytes[i] == png_magic[i] && "PNG magic byte mismatch");
    }

    // IHDR Chunk verification
    STUTTO_ASSERT(bytes[12] == 'I' && bytes[13] == 'H' && bytes[14] == 'D' && bytes[15] == 'R');
    uint32_t ihdr_w = parse_be32(&bytes[16]);
    uint32_t ihdr_h = parse_be32(&bytes[20]);
    uint8_t bit_depth = bytes[24];
    uint8_t color_type = bytes[25];

    STUTTO_ASSERT(ihdr_w == 1200);
    STUTTO_ASSERT(ihdr_h == 675);
    STUTTO_ASSERT(bit_depth == 8);
    STUTTO_ASSERT(color_type == 2 && "Color type must be 2 (RGB)");

    // Pixel Sampling: Decode PNG bytes in-memory and inspect colors
    HGLOBAL hMem = GlobalAlloc(GMEM_MOVEABLE, bytes.size());
    STUTTO_ASSERT(hMem != nullptr);
    void* pMem = GlobalLock(hMem);
    std::memcpy(pMem, bytes.data(), bytes.size());
    GlobalUnlock(hMem);

    IStream* pStream = nullptr;
    HRESULT hr = CreateStreamOnHGlobal(hMem, TRUE, &pStream);
    STUTTO_ASSERT(SUCCEEDED(hr) && pStream != nullptr);

    {
        Gdiplus::Bitmap loaded_bmp(pStream);
        STUTTO_ASSERT(loaded_bmp.GetLastStatus() == Gdiplus::Ok);
        STUTTO_ASSERT(loaded_bmp.GetWidth() == 1200);
        STUTTO_ASSERT(loaded_bmp.GetHeight() == 675);

        // Pixel Sampling Convention (A): The 1px inset accent border (#2a354b) is edge-occupying
        // at the outer perimeter (1, 0), while the full-bleed header band (#161a22) spans y=0..44
        // and the dark canvas background (#111317) fills the margin below it.
        Gdiplus::Color hdr_px;
        loaded_bmp.GetPixel(2, 2, &hdr_px);
        STUTTO_ASSERT(hdr_px.GetR() == 0x16 && hdr_px.GetG() == 0x1A && hdr_px.GetB() == 0x22);

        loaded_bmp.GetPixel(10, 10, &hdr_px);
        STUTTO_ASSERT(hdr_px.GetR() == 0x16 && hdr_px.GetG() == 0x1A && hdr_px.GetB() == 0x22);

        Gdiplus::Color bg_px;
        loaded_bmp.GetPixel(10, 48, &bg_px);
        STUTTO_ASSERT(bg_px.GetR() == 0x11 && bg_px.GetG() == 0x13 && bg_px.GetB() == 0x17);

        // Sample top edge (1, 0) for 1px accent inset border (#2a354b)
        // With SmoothingModeAntiAlias, allow rasterizer tolerance and assert pixel is closer to border (#2a354b) than header (#161a22)
        Gdiplus::Color border_px;
        loaded_bmp.GetPixel(1, 0, &border_px);
        int dist_border = std::abs(static_cast<int>(border_px.GetR()) - 0x2A) +
                          std::abs(static_cast<int>(border_px.GetG()) - 0x35) +
                          std::abs(static_cast<int>(border_px.GetB()) - 0x4B);
        int dist_hdr = std::abs(static_cast<int>(border_px.GetR()) - 0x16) +
                       std::abs(static_cast<int>(border_px.GetG()) - 0x1A) +
                       std::abs(static_cast<int>(border_px.GetB()) - 0x22);
        STUTTO_ASSERT(dist_border < dist_hdr && "Border pixel at (1, 0) must be distinctly closer to border accent (#2a354b) than header bg (#161a22)");

        // Regression Assertion: Scan plot area to ensure Emerald (#10B981) dominates over Sky Blue (#38BDF8)
        // Plot area geometry matching draw_card() at 1200x675
        int plot_x = 24 + 60; // side_margin (24) + 60 = 84
        int plot_y = 232 + 38; // graph_y (232) + 38 = 270
        int plot_w = (1200 - 48) - 76; // 1076
        int plot_h = 398 - 62; // 336

        size_t emerald_dominant = 0;
        size_t sky_dominant = 0;
        for (int y = plot_y; y < plot_y + plot_h; y += 2) {
            for (int x = plot_x; x < plot_x + plot_w; x += 2) {
                Gdiplus::Color px;
                loaded_bmp.GetPixel(x, y, &px);
                int g = static_cast<int>(px.GetG());
                int b = static_cast<int>(px.GetB());
                // Emerald fill/curve has g > b and elevated green (g > 30)
                if (g > b && g > 30) {
                    ++emerald_dominant;
                }
                // Sky blue (#38BDF8) has high blue brightness (b > 100 && b - g > 20),
                // distinguishing it from dark slate gridlines (b=59, g=41)
                if (b > 100 && (b - g) > 20) {
                    ++sky_dominant;
                }
            }
        }
        STUTTO_ASSERT(emerald_dominant > 50 && "Must detect emerald curve/fill pixels in plot area");
        STUTTO_ASSERT(sky_dominant == 0 && "Sky blue must be completely eliminated from plot area");
    }
    pStream->Release();

    // Invalid input checks (failure contract)
    CardRenderOptions opt_w0{ .base_width = 0 };
    STUTTO_ASSERT(CardRenderer::render_card_to_png_bytes(report, opt_w0).empty());

    CardRenderOptions opt_h0{ .base_height = -10 };
    STUTTO_ASSERT(CardRenderer::render_card_to_png_bytes(report, opt_h0).empty());

    CardRenderOptions opt_dpi0{ .dpi_scale = 0.0 };
    STUTTO_ASSERT(CardRenderer::render_card_to_png_bytes(report, opt_dpi0).empty());

    std::cout << "  -> PNG encoding, IHDR header, and pixel sampling PASSED.\n";
}

// Test 3: Clipboard CF_DIB Direct Paste & In-Memory DIB Encoding
static void test_clipboard_roundtrip() {
    std::cout << "[TEST 3] Testing clipboard CF_DIB format and in-memory DIB encoding...\n";

    auto report = create_dummy_report();

    // 1. Verify in-memory DIB generation (completely safe, zero OS clipboard side effects)
    auto dib = CardRenderer::render_card_to_dib_bytes(report);
    STUTTO_ASSERT(!dib.empty() && "DIB render must succeed");
    STUTTO_ASSERT(dib.size() >= sizeof(BITMAPINFOHEADER));
    auto* bih = reinterpret_cast<const BITMAPINFOHEADER*>(dib.data());
    STUTTO_ASSERT(bih->biSize == sizeof(BITMAPINFOHEADER));
    STUTTO_ASSERT(bih->biWidth == 1200);
    STUTTO_ASSERT(bih->biHeight == 675 && "biHeight must be positive for bottom-up orientation");
    STUTTO_ASSERT(bih->biBitCount == 24);
    STUTTO_ASSERT(bih->biCompression == BI_RGB);
    DWORD expected_stride = ((1200 * 3 + 3) & ~3);
    DWORD expected_bytes = expected_stride * 675;
    STUTTO_ASSERT(bih->biSizeImage == expected_bytes);
    STUTTO_ASSERT(dib.size() == sizeof(BITMAPINFOHEADER) + expected_bytes);

    // Invalid input checks (failure contract)
    CardRenderOptions opt_w0{ .base_width = 0 };
    STUTTO_ASSERT(CardRenderer::render_card_to_dib_bytes(report, opt_w0).empty());

    CardRenderOptions opt_h0{ .base_height = -10 };
    STUTTO_ASSERT(CardRenderer::render_card_to_dib_bytes(report, opt_h0).empty());

    CardRenderOptions opt_dpi0{ .dpi_scale = 0.0 };
    STUTTO_ASSERT(CardRenderer::render_card_to_dib_bytes(report, opt_dpi0).empty());

    std::cout << "  -> In-memory CF_DIB byte structure & failure contracts PASSED.\n";

    // 2. Live OS clipboard test: only executed when explicitly opted-in (e.g. in CI or with STUTTO_TEST_CLIPBOARD=1)
    //    Guarantees local developer workflows NEVER have their system clipboard hijacked.
    const char* env_cb = std::getenv("STUTTO_TEST_CLIPBOARD");
    const char* env_ci = std::getenv("CI");
    if ((env_cb && env_cb[0] != '\0') || (env_ci && env_ci[0] != '\0')) {
        std::cout << "  -> Running opt-in live OS clipboard test...\n";

        struct ClipboardGuard {
            bool open{false};
            HGLOBAL locked_handle{nullptr};
            explicit ClipboardGuard(HWND hwnd = nullptr) : open(OpenClipboard(hwnd) != FALSE) {}
            ~ClipboardGuard() {
                if (locked_handle) GlobalUnlock(locked_handle);
                if (open) CloseClipboard();
            }
        };

        // Backup existing text on clipboard if present
        std::wstring saved_text;
        bool had_text = false;
        {
            ClipboardGuard cb_guard;
            if (cb_guard.open) {
                HANDLE hText = GetClipboardData(CF_UNICODETEXT);
                if (hText) {
                    const wchar_t* p = static_cast<const wchar_t*>(GlobalLock(hText));
                    if (p) {
                        cb_guard.locked_handle = hText;
                        saved_text = p;
                        had_text = true;
                        GlobalUnlock(hText);
                        cb_guard.locked_handle = nullptr;
                    }
                }
            }
        }

        bool cb_ok = CardRenderer::copy_card_to_clipboard(nullptr, report);
        if (!cb_ok) {
            std::cout << "  -> Clipboard access rejected by environment. Soft-skipping live test.\n";
            return;
        }

        {
            ClipboardGuard cb_guard;
            if (cb_guard.open) {
                HANDLE hData = GetClipboardData(CF_DIB);
                STUTTO_ASSERT(hData != nullptr && "CF_DIB handle expected in clipboard");
                auto* live_bih = reinterpret_cast<BITMAPINFOHEADER*>(GlobalLock(hData));
                STUTTO_ASSERT(live_bih != nullptr);
                cb_guard.locked_handle = hData;

                STUTTO_ASSERT(live_bih->biSize == sizeof(BITMAPINFOHEADER));
                STUTTO_ASSERT(live_bih->biWidth == 1200);
                STUTTO_ASSERT(live_bih->biHeight == 675);
                STUTTO_ASSERT(live_bih->biBitCount == 24);
                STUTTO_ASSERT(live_bih->biCompression == BI_RGB);

                GlobalUnlock(hData);
                cb_guard.locked_handle = nullptr;

                // Clean up: Restore previous clipboard state so we never leave dummy card behind
                EmptyClipboard();
                if (had_text) {
                    size_t bytes = (saved_text.size() + 1) * sizeof(wchar_t);
                    HGLOBAL hRestore = GlobalAlloc(GMEM_MOVEABLE, bytes);
                    if (hRestore) {
                        void* p = GlobalLock(hRestore);
                        if (p) {
                            std::memcpy(p, saved_text.c_str(), bytes);
                            GlobalUnlock(hRestore);
                            SetClipboardData(CF_UNICODETEXT, hRestore);
                        } else {
                            GlobalFree(hRestore);
                        }
                    }
                }
            }
        }
        std::cout << "  -> Live OS clipboard test PASSED and clipboard restored.\n";
    } else {
        std::cout << "  -> Live OS clipboard mutation skipped to protect user clipboard (set STUTTO_TEST_CLIPBOARD=1 to run).\n";
    }
}

// Test 4: Attribution Tag Coverage
static void test_attribution_tags() {
    std::cout << "[TEST 4] Testing attribution tag coverage...\n";
    AttributionTag tags[] = {
        AttributionTag::GAME_ENGINE,
        AttributionTag::DWM_COMPOSITION,
        AttributionTag::EXTERNAL_CONTENTION,
        AttributionTag::UNKNOWN
    };

    for (auto tag : tags) {
        auto report = create_dummy_report();
        report.attribution = tag;
        auto bytes = CardRenderer::render_card_to_png_bytes(report);
        STUTTO_ASSERT(!bytes.empty());
    }

    std::cout << "  -> All 4 attribution tags rendered successfully PASSED.\n";
}

// Test 5: Redaction 4-Way Permutation Matrix
static void test_redaction_permutations() {
    std::cout << "[TEST 5] Testing 4-way redaction matrix...\n";
    bool flags[2] = { false, true };

    std::vector<uint8_t> unredacted_png;
    for (bool red : flags) {
        for (bool attr_red : flags) {
            auto report = create_dummy_report();
            report.redacted = red;
            report.attribution_redacted = attr_red;
            report.target_process = "SensitiveApp.exe";
            report.attribution_process = "sensitive_driver.sys";
            report.trigger.target_pid = 4321;
            report.trigger.target_tid = 8765;

            // 1. Attribution culprit module sanitization via production helper
            std::string culprit = get_redacted_module_name(report.attribution_process, red || attr_red);
            if (red || attr_red) {
                STUTTO_ASSERT(culprit == "driver_REDACTED.sys");
            } else {
                STUTTO_ASSERT(culprit == "sensitive_driver.sys");
            }

            // 2. Evidence and summary ID scrubbing via production helper
            std::string text = "Stall in PID 4321 TID 8765 on Core 4";
            auto ids = collect_report_ids(report);
            std::string sanitized = redact_text_with_ids(text, ids);
            STUTTO_ASSERT(sanitized.find("4321") == std::string::npos);
            STUTTO_ASSERT(sanitized.find("8765") == std::string::npos);
            STUTTO_ASSERT(sanitized.find("REDACTED") != std::string::npos);

            // 3. Render card PNG for permutation and confirm redaction changes rendered output
            auto bytes = CardRenderer::render_card_to_png_bytes(report);
            STUTTO_ASSERT(!bytes.empty());
            if (!red && !attr_red) {
                unredacted_png = bytes;
            } else if (!unredacted_png.empty()) {
                STUTTO_ASSERT(bytes != unredacted_png);
            }
            STUTTO_ASSERT(!bytes.empty());
        }
    }

    std::cout << "  -> Redaction matrix PASSED.\n";
}

// Test 6: DPI Scale Variations & std::lround Dimensions
static void test_dpi_scaling() {
    std::cout << "[TEST 6] Testing DPI scale variations and std::lround pixel dimensions...\n";
    auto report = create_dummy_report();

    struct ScaleTestCase {
        double scale;
        uint32_t expected_w;
        uint32_t expected_h;
    };

    ScaleTestCase cases[] = {
        { 1.0,  1200, 675 },
        { 1.25, 1500, 844 },   // std::lround(675 * 1.25) = 844
        { 1.5,  1800, 1013 },  // std::lround(675 * 1.5)  = 1013
        { 2.0,  2400, 1350 }
    };

    for (const auto& tc : cases) {
        CardRenderOptions opts;
        opts.base_width = 1200;
        opts.base_height = 675;
        opts.dpi_scale = tc.scale;

        auto bytes = CardRenderer::render_card_to_png_bytes(report, opts);
        STUTTO_ASSERT(!bytes.empty());

        uint32_t w = parse_be32(&bytes[16]);
        uint32_t h = parse_be32(&bytes[20]);
        STUTTO_ASSERT(w == tc.expected_w);
        STUTTO_ASSERT(h == tc.expected_h);
    }

    std::cout << "  -> DPI scaling and exact std::lround dimensions PASSED.\n";
}

// Test 7: Extreme Metric Values & Fallbacks
static void test_extreme_metrics() {
    std::cout << "[TEST 7] Testing extreme metric values and fallbacks...\n";

    // 1. Massive stall (5000 ms)
    {
        auto report = create_dummy_report();
        report.trigger.duration_ms = 5000.0;
        auto bytes = CardRenderer::render_card_to_png_bytes(report);
        STUTTO_ASSERT(!bytes.empty());
    }

    // 2. Audio glitch / zero duration (renders N/A)
    {
        auto report = create_dummy_report();
        report.trigger.source = TriggerSource::AUDIO_GLITCH;
        report.trigger.duration_ms = 0.0;
        report.trigger.glitch_count = 3;
        auto bytes = CardRenderer::render_card_to_png_bytes(report);
        STUTTO_ASSERT(!bytes.empty());
    }

    // 3. Baseline FPS = 0.0 (triggers N/A -> XX.X FPS fallback)
    {
        auto report = create_dummy_report();
        report.trigger.baseline_fps = 0.0;
        report.trigger.duration_ms = 33.3;
        auto bytes = CardRenderer::render_card_to_png_bytes(report);
        STUTTO_ASSERT(!bytes.empty());
    }

    // 4. Spike ratio = 0.0
    {
        auto report = create_dummy_report();
        report.trigger.spike_ratio = 0.0;
        auto bytes = CardRenderer::render_card_to_png_bytes(report);
        STUTTO_ASSERT(!bytes.empty());
    }

    // 5. Timeline boundaries: 0 points, 1 point, 1024 points
    {
        auto report0 = create_dummy_report();
        report0.frame_timeline.clear();
        STUTTO_ASSERT(!CardRenderer::render_card_to_png_bytes(report0).empty());

        auto report1 = create_dummy_report();
        report1.frame_timeline.resize(1);
        report1.frame_timeline[0].duration_ms = 25.0;
        STUTTO_ASSERT(!CardRenderer::render_card_to_png_bytes(report1).empty());
    }

    std::cout << "  -> Extreme metric values and fallbacks PASSED.\n";
}

// Test 8: Long String Truncation
static void test_long_string_truncation() {
    std::cout << "[TEST 8] Testing long string truncation and layout safety...\n";
    auto report = create_dummy_report();

    // Oversized strings
    report.target_process = std::string(120, 'A') + ".exe";
    report.attribution_process = std::string(150, 'B') + ".sys";
    report.diagnoses[0].summary = std::string(400, 'C');

    auto bytes = CardRenderer::render_card_to_png_bytes(report);
    STUTTO_ASSERT(!bytes.empty());

    std::cout << "  -> Long string truncation PASSED.\n";
}

// Test 9: File Export & Invalid Paths
static void test_file_export_and_errors() {
    std::cout << "[TEST 9] Testing file export and error path handling...\n";
    auto report = create_dummy_report();

    // Valid path
    std::filesystem::path valid_path = std::filesystem::temp_directory_path() / "stutto_card_test.png";
    bool save_ok = CardRenderer::save_card_to_png(report, valid_path);
    STUTTO_ASSERT(save_ok && "Saving to valid temp path must succeed");
    STUTTO_ASSERT(std::filesystem::exists(valid_path));
    std::filesystem::remove(valid_path);

    // Check if user requested dumping dummy cards for visual inspection (UTF-16 path-safe)
    const wchar_t* dump_dir_env = _wgetenv(L"STUTTO_DUMP_CARD_DIR");
    if (dump_dir_env && dump_dir_env[0] != L'\0') {
        std::filesystem::path dump_dir(dump_dir_env);
        std::filesystem::create_directories(dump_dir);

        // 1. Game Engine Stutter
        bool ok_ge = CardRenderer::save_card_to_png(report, dump_dir / "dummy_card_game_engine.png");
        STUTTO_ASSERT(ok_ge && "Must succeed saving game engine card");

        // 2. DWM Composition
        auto dwm_report = report;
        dwm_report.attribution = AttributionTag::DWM_COMPOSITION;
        dwm_report.attribution_process = "dwm.exe";
        dwm_report.diagnoses[0].summary = "Desktop Window Manager compositing queue delay";
        bool ok_dwm = CardRenderer::save_card_to_png(dwm_report, dump_dir / "dummy_card_dwm.png");
        STUTTO_ASSERT(ok_dwm && "Must succeed saving DWM card");

        // 3. External Contention
        auto ext_report = report;
        ext_report.attribution = AttributionTag::EXTERNAL_CONTENTION;
        ext_report.attribution_process = "AntivirusScan.exe";
        ext_report.diagnoses[0].summary = "High CPU contention from background process on Core 4";
        bool ok_ext = CardRenderer::save_card_to_png(ext_report, dump_dir / "dummy_card_contention.png");
        STUTTO_ASSERT(ok_ext && "Must succeed saving contention card");

        // 4. Audio Glitch
        auto audio_report = report;
        audio_report.trigger.source = TriggerSource::AUDIO_GLITCH;
        audio_report.trigger.reason = TriggerReason::AUDIO_BUFFER_UNDERRUN;
        audio_report.trigger.duration_ms = 0.0;
        audio_report.trigger.glitch_count = 3;
        audio_report.attribution = AttributionTag::EXTERNAL_CONTENTION;
        audio_report.attribution_process = "audiodg.exe";
        audio_report.diagnoses[0].summary = "Audio buffer underrun detected in audio engine worker";
        bool ok_aud = CardRenderer::save_card_to_png(audio_report, dump_dir / "dummy_card_audio_glitch.png");
        STUTTO_ASSERT(ok_aud && "Must succeed saving audio glitch card");

        std::cout << "  -> Dumped dummy card images to: " << dump_dir.string() << "\n";
    }

    // Invalid / illegal path (independent of whether Z: is mapped on the host)
    std::filesystem::path invalid_path = "bad<>|path.png";
    bool fail_ok = CardRenderer::save_card_to_png(report, invalid_path);
    STUTTO_ASSERT(!fail_ok && "Saving to illegal path must return false without crashing");

    std::cout << "  -> File export and error paths PASSED.\n";
}

// Test 10: UI/UX Regressions (v7)
static void test_ui_ux_regressions() {
    std::cout << "[TEST 10] Testing UI/UX regressions (v7)...\n";

    // 1. Detail Pure Function Assertions
    {
        STUTTO_ASSERT(detail::format_center_label(8500.0) == L"Trigger (0.0 s)");
        STUTTO_ASSERT(detail::format_center_label(1000.0) == L"Trigger (0.0 s)");
        STUTTO_ASSERT(detail::format_center_label(999.9) == L"Trigger (0 ms)");
        STUTTO_ASSERT(detail::format_center_label(500.0) == L"Trigger (0 ms)");

        auto make_trigger = [](double dur_ms, double baseline_avg_ms, double spike_ratio,
                               stuttometer::TriggerSource source = stuttometer::TriggerSource::DXGI_PRESENT_STUTTER,
                               uint32_t glitch_count = 0) {
            stuttometer::TriggerInfo info{};
            info.duration_ms = dur_ms;
            info.baseline_avg_ms = baseline_avg_ms;
            info.spike_ratio = spike_ratio;
            info.source = source;
            info.glitch_count = glitch_count;
            return info;
        };
        const double ref_ms = stuttometer::DEFAULT_60HZ_VBLANK_MS;
        STUTTO_ASSERT(stuttometer::classify_severity(make_trigger(45.5, ref_ms, 2.74), ref_ms) == stuttometer::MetricSeverity::WARNING);
        STUTTO_ASSERT(stuttometer::classify_severity(make_trigger(52.0, 0.0, 1.0), ref_ms) == stuttometer::MetricSeverity::DANGER);
        STUTTO_ASSERT(stuttometer::classify_severity(make_trigger(48.0, 0.0, 1.9), ref_ms) == stuttometer::MetricSeverity::WARNING);
        STUTTO_ASSERT(stuttometer::classify_severity(make_trigger(24.0, ref_ms, 2.0), ref_ms) == stuttometer::MetricSeverity::NORMAL);
        STUTTO_ASSERT(stuttometer::classify_severity(make_trigger(0.0, 0.0, 0.0, stuttometer::TriggerSource::AUDIO_GLITCH, 2), ref_ms) == stuttometer::MetricSeverity::DANGER);
        // TriggerEngine::on_audio_glitch rejects glitch_count == 0, so classify_severity treats AUDIO_GLITCH as unconditionally DANGER.
        STUTTO_ASSERT(stuttometer::classify_severity(make_trigger(0.0, 0.0, 0.0, stuttometer::TriggerSource::AUDIO_GLITCH, 0), ref_ms) == stuttometer::MetricSeverity::DANGER);
        STUTTO_ASSERT(stuttometer::classify_severity(make_trigger(10.0, ref_ms, 0.60), ref_ms) == stuttometer::MetricSeverity::NORMAL);
    }

    auto report = create_dummy_report();
    CardRenderOptions opts;
    opts.base_width = 1200;
    opts.base_height = 675;
    opts.dpi_scale = 1.0;

    auto bytes = CardRenderer::render_card_to_png_bytes(report, opts);
    STUTTO_ASSERT(!bytes.empty());

    HGLOBAL hMem = GlobalAlloc(GMEM_MOVEABLE, bytes.size());
    STUTTO_ASSERT(hMem != nullptr);
    void* pMem = GlobalLock(hMem);
    std::memcpy(pMem, bytes.data(), bytes.size());
    GlobalUnlock(hMem);

    IStream* pStream = nullptr;
    HRESULT hr = CreateStreamOnHGlobal(hMem, TRUE, &pStream);
    STUTTO_ASSERT(SUCCEEDED(hr) && pStream != nullptr);

    {
        Gdiplus::Bitmap loaded_bmp(pStream);
        STUTTO_ASSERT(loaded_bmp.GetLastStatus() == Gdiplus::Ok);

        // 2. Banner Row Alignment Test (inline culprit left + inline attribution/confidence right)
        {
            std::vector<int> culprit_ink_y;
            for (int x = 40; x <= 260; ++x) {
                for (int y = 64; y <= 88; ++y) {
                    Gdiplus::Color px;
                    loaded_bmp.GetPixel(x, y, &px);
                    if (px.GetR() > 160 && px.GetG() > 160 && px.GetB() > 160) {
                        culprit_ink_y.push_back(y);
                    }
                }
            }
            STUTTO_ASSERT(!culprit_ink_y.empty() && "Culprit ink must be present in banner row 1");

            std::vector<int> right_ink_y;
            for (int x = 920; x <= 1160; ++x) {
                for (int y = 64; y <= 88; ++y) {
                    Gdiplus::Color px;
                    loaded_bmp.GetPixel(x, y, &px);
                    if (px.GetR() > 140 && px.GetG() > 140 && px.GetB() > 140) {
                        right_ink_y.push_back(y);
                    }
                }
            }
            STUTTO_ASSERT(!right_ink_y.empty() && "Inline attribution/confidence ink must be present in banner row 1");

            std::sort(culprit_ink_y.begin(), culprit_ink_y.end());
            std::sort(right_ink_y.begin(), right_ink_y.end());
            int mid_culprit = culprit_ink_y[culprit_ink_y.size() / 2];
            int mid_right   = right_ink_y[right_ink_y.size() / 2];
            STUTTO_ASSERT(std::abs(mid_culprit - mid_right) <= 4 &&
                "Culprit text and inline attribution/confidence must align in banner row 1");
        }

        // 2b. Banner Alignment with Telemetry Loss
        {
            auto report_loss = create_dummy_report();
            report_loss.dropped_events = 5;
            auto bytes_loss = CardRenderer::render_card_to_png_bytes(report_loss, opts);
            STUTTO_ASSERT(!bytes_loss.empty());

            HGLOBAL hMemLoss = GlobalAlloc(GMEM_MOVEABLE, bytes_loss.size());
            STUTTO_ASSERT(hMemLoss != nullptr);
            void* pMemLoss = GlobalLock(hMemLoss);
            std::memcpy(pMemLoss, bytes_loss.data(), bytes_loss.size());
            GlobalUnlock(hMemLoss);

            IStream* pStreamLoss = nullptr;
            hr = CreateStreamOnHGlobal(hMemLoss, TRUE, &pStreamLoss);
            STUTTO_ASSERT(SUCCEEDED(hr) && pStreamLoss != nullptr);
            {
                Gdiplus::Bitmap bmp_loss(pStreamLoss);
                STUTTO_ASSERT(bmp_loss.GetLastStatus() == Gdiplus::Ok);

                int loss_amber = 0;
                for (int y = 114; y <= 134; ++y) {
                    for (int x = 40; x <= 420; ++x) {
                        Gdiplus::Color px;
                        bmp_loss.GetPixel(x, y, &px);
                        if (px.GetR() > 180 && px.GetG() > 100 && px.GetR() > px.GetG() + 70) {
                            ++loss_amber;
                        }
                    }
                }
                STUTTO_ASSERT(loss_amber >= 10 && "Telemetry loss warning must render cleanly inside Row 3");
            }
            pStreamLoss->Release();
        }

        // 3. Vertex Occlusion & Layering Test
        {
            Gdiplus::PointF peak = detail::compute_peak_pixel(report, 1200, 675, 1.0f);
            int x_peak = std::lround(peak.X);
            int y_peak = std::lround(peak.Y);

            Gdiplus::Color peak_px;
            loaded_bmp.GetPixel(x_peak, y_peak, &peak_px);
            STUTTO_ASSERT(peak_px.GetR() > peak_px.GetG() &&
                          peak_px.GetR() > peak_px.GetB() &&
                          peak_px.GetR() > 180 && peak_px.GetG() > 100 &&
                          peak_px.GetR() > peak_px.GetG() + 70 &&
                          peak_px.GetR() > peak_px.GetB() + 30 &&
                          "Peak pixel must be amber dominant");

            // Empty timeline test
            DiagnosticReport empty_report;
            Gdiplus::PointF p_empty = detail::compute_peak_pixel(empty_report, 1200, 675, 1.0f);
            STUTTO_ASSERT(p_empty.X == 0.0f && p_empty.Y == 0.0f);

            // Trigger-preference test when non-trigger frame has strictly higher duration
            auto report_higher_non_trigger = report;
            report_higher_non_trigger.frame_timeline[100].duration_ms = 80.0;
            Gdiplus::PointF p_non_trig = detail::compute_peak_pixel(report_higher_non_trigger, 1200, 675, 1.0f);
            const float side_margin = 24.0f;
            const float content_w = 1200.0f - (side_margin * 2.0f);
            const float plot_x = side_margin + 60.0f;
            const float plot_w = content_w - 76.0f;
            const float data_x_min = plot_x + 10.0f;
            const float data_w = plot_w - 20.0f;
            float expected_x_100 = data_x_min + (100.0f / 1023.0f) * data_w;
            STUTTO_ASSERT(std::abs(p_non_trig.X - expected_x_100) < 0.01f &&
                          "compute_peak_pixel must select the highest sample when anchor duration is strictly smaller");

            // Trigger-preference test when trigger frame duration equals peak_dur
            auto report_equal_trigger = report;
            report_equal_trigger.frame_timeline[100].duration_ms = 45.5; // same as trigger at 512
            Gdiplus::PointF p_equal = detail::compute_peak_pixel(report_equal_trigger, 1200, 675, 1.0f);
            float expected_x_512 = data_x_min + (512.0f / 1023.0f) * data_w;
            STUTTO_ASSERT(std::abs(p_equal.X - expected_x_512) < 0.01f &&
                          "compute_peak_pixel must prefer anchor frame when duration is at least as large as peak_dur");
        }

        // 4. ClearType-Safe Amber Text Detection
        {
            // Amber predicate: ClearType-safe distinction between amber (#f59e0b: R=245, G=158, B=11)
            // and white text (#f1f5f9) which has subpixel ClearType edge fringing with R - G up to 63.
            auto is_amber = [](const Gdiplus::Color& px) -> bool {
                return (px.GetR() > 180 &&
                        px.GetG() > 100 &&
                        px.GetR() > px.GetG() + 70 &&
                        px.GetR() > px.GetB() + 30);
            };

            // Tile 0 main text box: X in [50, 150], Y in [172, 198]
            size_t amber_count = 0;
            for (int y = 172; y <= 198; ++y) {
                for (int x = 50; x <= 150; ++x) {
                    Gdiplus::Color px;
                    loaded_bmp.GetPixel(x, y, &px);
                    if (is_amber(px)) {
                        ++amber_count;
                    }
                }
            }
            STUTTO_ASSERT(amber_count >= 10 && "Must detect at least 10 amber text pixels in Tile 0");

            // Healthy report fixture
            auto healthy_report = create_dummy_report();
            healthy_report.trigger.duration_ms = 10.0;
            healthy_report.trigger.spike_ratio = 0.60;
            healthy_report.trigger.baseline_fps = 60.0;
            for (auto& pt : healthy_report.frame_timeline) {
                pt.duration_ms = 10.0;
                pt.is_pacing_stall = false;
            }

            auto healthy_bytes = CardRenderer::render_card_to_png_bytes(healthy_report, opts);
            STUTTO_ASSERT(!healthy_bytes.empty());

            HGLOBAL hMemH = GlobalAlloc(GMEM_MOVEABLE, healthy_bytes.size());
            STUTTO_ASSERT(hMemH != nullptr);
            void* pMemH = GlobalLock(hMemH);
            std::memcpy(pMemH, healthy_bytes.data(), healthy_bytes.size());
            GlobalUnlock(hMemH);

            IStream* pStreamH = nullptr;
            hr = CreateStreamOnHGlobal(hMemH, TRUE, &pStreamH);
            STUTTO_ASSERT(SUCCEEDED(hr) && pStreamH != nullptr);

            {
                Gdiplus::Bitmap healthy_bmp(pStreamH);
                STUTTO_ASSERT(healthy_bmp.GetLastStatus() == Gdiplus::Ok);

                size_t healthy_amber_count = 0;
                for (int y = 172; y <= 198; ++y) {
                    for (int x = 50; x <= 150; ++x) {
                        Gdiplus::Color px;
                        healthy_bmp.GetPixel(x, y, &px);
                        if (is_amber(px)) {
                            ++healthy_amber_count;
                        }
                    }
                }
                STUTTO_ASSERT(healthy_amber_count == 0 && "Healthy report Tile 0 must have 0 amber pixels");
            }
            pStreamH->Release();
        }

        // 5. Multi-Point Chevron Absence Test
        {
            // Sample points at y = std::lround(plot_y + 2.0f * s)
            // plot_y = 232 + 36 = 268; y = 270 at s = 1.0
            const float s = 1.0f;
            const float side_margin = 24.0f * s;
            const float content_w = 1200.0f - (side_margin * 2.0f);
            const float plot_x = side_margin + 60.0f * s;
            const float plot_w = content_w - 76.0f * s;
            const size_t pt_count = report.frame_timeline.size();
            size_t trig_idx = pt_count / 2;
            for (size_t i = 0; i < pt_count; ++i) {
                if (report.frame_timeline[i].relative_index == 0) {
                    trig_idx = i;
                    break;
                }
            }
            const float trig_x = (pt_count <= 1) ? (plot_x + plot_w / 2.0f) : (plot_x + (static_cast<float>(trig_idx) / static_cast<float>(pt_count - 1)) * plot_w);
            const int sample_y = std::lround(268.0f * s + 2.0f * s);

            const int sample_xs[] = {
                std::lround(trig_x - 6.0f * s),
                std::lround(trig_x - 5.0f * s),
                std::lround(trig_x - 4.0f * s),
                std::lround(trig_x + 4.0f * s),
                std::lround(trig_x + 5.0f * s),
                std::lround(trig_x + 6.0f * s)
            };

            auto is_amber = [](const Gdiplus::Color& px) -> bool {
                return (px.GetR() > 180 &&
                        px.GetG() > 100 &&
                        px.GetR() > px.GetG() &&
                        px.GetR() > px.GetB() + 30);
            };

            for (int sx : sample_xs) {
                Gdiplus::Color px;
                loaded_bmp.GetPixel(sx, sample_y, &px);
                STUTTO_ASSERT(!is_amber(px) && "Chevron footprint must not contain amber pixels");
            }
        }

        // 6. Inline Unconfirmed Attribution Rendering
        {
            auto unconf_report = create_dummy_report();
            unconf_report.diagnoses.clear();
            auto unconf_bytes = CardRenderer::render_card_to_png_bytes(unconf_report, opts);
            STUTTO_ASSERT(!unconf_bytes.empty());

            HGLOBAL hMemUnconf = GlobalAlloc(GMEM_MOVEABLE, unconf_bytes.size());
            STUTTO_ASSERT(hMemUnconf != nullptr);
            void* pMemUnconf = GlobalLock(hMemUnconf);
            std::memcpy(pMemUnconf, unconf_bytes.data(), unconf_bytes.size());
            GlobalUnlock(hMemUnconf);

            IStream* pStreamUnconf = nullptr;
            hr = CreateStreamOnHGlobal(hMemUnconf, TRUE, &pStreamUnconf);
            STUTTO_ASSERT(SUCCEEDED(hr) && pStreamUnconf != nullptr);

            {
                Gdiplus::Bitmap unconf_bmp(pStreamUnconf);
                STUTTO_ASSERT(unconf_bmp.GetLastStatus() == Gdiplus::Ok);

                auto is_muted_slate = [](const Gdiplus::Color& px) -> bool {
                    return (px.GetR() >= 135 && px.GetR() <= 165 &&
                            px.GetG() >= 150 && px.GetG() <= 180 &&
                            px.GetB() >= 170 && px.GetB() <= 200);
                };
                int muted_count = 0;
                for (int x = 1040; x <= 1160; ++x) {
                    for (int y = 64; y <= 88; ++y) {
                        Gdiplus::Color px;
                        unconf_bmp.GetPixel(x, y, &px);
                        if (is_muted_slate(px)) ++muted_count;
                    }
                }
                STUTTO_ASSERT(muted_count >= 5 && "Unconfirmed inline text must render ink in muted slate #94a3b8");
            }
            pStreamUnconf->Release();

            // Also verify non-empty diagnoses with confidence <= 0.0 renders Unconfirmed
            auto unconf_zero_report = create_dummy_report();
            unconf_zero_report.diagnoses[0].confidence = 0.0;
            auto unconf_zero_bytes = CardRenderer::render_card_to_png_bytes(unconf_zero_report, opts);
            STUTTO_ASSERT(!unconf_zero_bytes.empty());

            HGLOBAL hMemZero = GlobalAlloc(GMEM_MOVEABLE, unconf_zero_bytes.size());
            STUTTO_ASSERT(hMemZero != nullptr);
            void* pMemZero = GlobalLock(hMemZero);
            std::memcpy(pMemZero, unconf_zero_bytes.data(), unconf_zero_bytes.size());
            GlobalUnlock(hMemZero);

            IStream* pStreamZero = nullptr;
            hr = CreateStreamOnHGlobal(hMemZero, TRUE, &pStreamZero);
            STUTTO_ASSERT(SUCCEEDED(hr) && pStreamZero != nullptr);

            {
                Gdiplus::Bitmap zero_bmp(pStreamZero);
                STUTTO_ASSERT(zero_bmp.GetLastStatus() == Gdiplus::Ok);

                auto is_muted_slate = [](const Gdiplus::Color& px) -> bool {
                    return (px.GetR() >= 135 && px.GetR() <= 165 &&
                            px.GetG() >= 150 && px.GetG() <= 180 &&
                            px.GetB() >= 170 && px.GetB() <= 200);
                };
                int muted_zero_count = 0;
                for (int x = 1040; x <= 1160; ++x) {
                    for (int y = 64; y <= 88; ++y) {
                        Gdiplus::Color px;
                        zero_bmp.GetPixel(x, y, &px);
                        if (is_muted_slate(px)) ++muted_zero_count;
                    }
                }
                STUTTO_ASSERT(muted_zero_count >= 5 && "Zero-confidence inline text must render ink in muted slate #94a3b8");
            }
            pStreamZero->Release();
        }

        // 7. Upper Plot Amber Regression Guard
        // Regression guard: verifies plot_y + 4px (old hairline/callout region) remains free of amber ink.
        {
            const float s = 1.0f;
            const float side_margin = 24.0f * s;
            const float content_w = 1200.0f - (side_margin * 2.0f);
            const float plot_x = side_margin + 60.0f * s;
            const float plot_w = content_w - 76.0f * s;
            const size_t pt_count = report.frame_timeline.size();
            size_t trig_idx = pt_count / 2;
            for (size_t i = 0; i < pt_count; ++i) {
                if (report.frame_timeline[i].relative_index == 0) {
                    trig_idx = i;
                    break;
                }
            }
            const float trig_x = (pt_count <= 1) ? (plot_x + plot_w / 2.0f) : (plot_x + (static_cast<float>(trig_idx) / static_cast<float>(pt_count - 1)) * plot_w);
            const int sample_x = std::lround(trig_x);
            const int sample_y = std::lround(268.0f * s + 4.0f * s); // plot_y + 4.0f * s

            auto is_amber = [](const Gdiplus::Color& px) -> bool {
                return (px.GetR() > 180 &&
                        px.GetG() > 100 &&
                        px.GetR() > px.GetG() &&
                        px.GetR() > px.GetB() + 30);
            };

            Gdiplus::Color px;
            loaded_bmp.GetPixel(sample_x, sample_y, &px);
            STUTTO_ASSERT(!is_amber(px) && "Antenna stub above callout badge must be eliminated");
        }

        // 8. Peak Duration Calculation
        {
            STUTTO_ASSERT(detail::compute_peak_duration(report) == 45.5);

            auto report_higher = report;
            report_higher.frame_timeline[100].duration_ms = 80.0;
            STUTTO_ASSERT(detail::compute_peak_duration(report_higher) == 80.0);

            DiagnosticReport empty_rep;
            empty_rep.trigger.duration_ms = 12.3;
            STUTTO_ASSERT(detail::compute_peak_duration(empty_rep) == 12.3);
        }

        // 9. Lowercase Culprit Optical Centering (Issue 6)
        {
            auto audio_rep = report;
            audio_rep.attribution = AttributionTag::EXTERNAL_CONTENTION;
            audio_rep.attribution_process = "audiodg.exe";

            auto audio_bytes = CardRenderer::render_card_to_png_bytes(audio_rep, opts);
            STUTTO_ASSERT(!audio_bytes.empty());

            HGLOBAL hMemAudio = GlobalAlloc(GMEM_MOVEABLE, audio_bytes.size());
            STUTTO_ASSERT(hMemAudio != nullptr);
            void* pMemAudio = GlobalLock(hMemAudio);
            std::memcpy(pMemAudio, audio_bytes.data(), audio_bytes.size());
            GlobalUnlock(hMemAudio);

            IStream* pStreamAudio = nullptr;
            hr = CreateStreamOnHGlobal(hMemAudio, TRUE, &pStreamAudio);
            STUTTO_ASSERT(SUCCEEDED(hr) && pStreamAudio != nullptr);

            {
                Gdiplus::Bitmap audio_bmp(pStreamAudio);
                STUTTO_ASSERT(audio_bmp.GetLastStatus() == Gdiplus::Ok);

                // Sample culprit region for audiodg.exe (x in [40, 220], y in [64, 88])
                int min_y = 9999;
                int max_y = -1;
                for (int y = 64; y <= 88; ++y) {
                    for (int x = 40; x <= 220; ++x) {
                        Gdiplus::Color px;
                        audio_bmp.GetPixel(x, y, &px);
                        if (px.GetR() > 120 && px.GetG() > 120 && px.GetB() > 120) {
                            if (y < min_y) min_y = y;
                            if (y > max_y) max_y = y;
                        }
                    }
                }
                STUTTO_ASSERT(min_y != 9999 && max_y != -1 && "Must detect ink for audiodg.exe");

                // Pill box is at Y=64, Height=24 (Y in [64, 88], vertical center = 76.0)
                // 1. Must not protrude above the pill box top (Y >= 64)
                STUTTO_ASSERT(min_y >= 64 && "audiodg.exe text ink must not protrude above the pill top edge");
                // 2. Must not extend below the pill box bottom (Y <= 88)
                STUTTO_ASSERT(max_y <= 88 && "audiodg.exe text ink must not extend below the pill bottom edge");
                // 3. Vertical midpoint must align within pill box vertical bounds (near 76.5)
                double mid_y = (min_y + max_y) * 0.5;
                STUTTO_ASSERT(std::abs(mid_y - 76.5) <= 2.5 && "audiodg.exe vertical midpoint must align within pill bounds");
            }
            pStreamAudio->Release();
        }

        // 10. Adjacent Peak Callout Adjacency, Right-Edge Flip & Top Clamping Guard
        {
            auto is_amber = [](const Gdiplus::Color& px) -> bool {
                return (px.GetR() > 180 &&
                        px.GetG() > 100 &&
                        px.GetR() > px.GetG() &&
                        px.GetR() > px.GetB() + 30);
            };

            // Part A: Normal adjacency (peak in middle -> badge sits +(4.5 + 8.0)px to the right)
            {
                Gdiplus::PointF peak = detail::compute_peak_pixel(report, 1200, 675, 1.0f);
                float callout_x = peak.X + 12.5f;
                float callout_y = peak.Y - 11.0f;

                int amber_right = 0;
                for (int y = std::lround(callout_y + 4.0f); y <= std::lround(callout_y + 18.0f); ++y) {
                    for (int x = std::lround(callout_x + 6.0f); x <= std::lround(callout_x + 66.0f); ++x) {
                        Gdiplus::Color px;
                        loaded_bmp.GetPixel(x, y, &px);
                        if (is_amber(px)) ++amber_right;
                    }
                }
                STUTTO_ASSERT(amber_right >= 5 && "Adjacent callout badge must contain amber text to the right of peak dot");

                // Region to the left of peak dot must be free of amber callout text
                int amber_left = 0;
                for (int y = std::lround(callout_y + 4.0f); y <= std::lround(callout_y + 18.0f); ++y) {
                    for (int x = std::lround(peak.X - 84.5f); x <= std::lround(peak.X - 12.5f); ++x) {
                        Gdiplus::Color px;
                        loaded_bmp.GetPixel(x, y, &px);
                        if (is_amber(px)) ++amber_left;
                    }
                }
                STUTTO_ASSERT(amber_left == 0 && "Left of peak dot must not contain callout badge text when un-flipped");
            }

            // Part B: Right-edge flip (peak at right boundary -> badge flips to the left)
            {
                auto right_rep = report;
                right_rep.frame_timeline.back().duration_ms = 85.0; // Spike at last frame
                right_rep.trigger.duration_ms = 16.67;             // Ensure anchor is not preferred

                auto right_bytes = CardRenderer::render_card_to_png_bytes(right_rep, opts);
                STUTTO_ASSERT(!right_bytes.empty());

                HGLOBAL hMemR = GlobalAlloc(GMEM_MOVEABLE, right_bytes.size());
                STUTTO_ASSERT(hMemR != nullptr);
                void* pMemR = GlobalLock(hMemR);
                std::memcpy(pMemR, right_bytes.data(), right_bytes.size());
                GlobalUnlock(hMemR);

                IStream* pStreamR = nullptr;
                hr = CreateStreamOnHGlobal(hMemR, TRUE, &pStreamR);
                STUTTO_ASSERT(SUCCEEDED(hr) && pStreamR != nullptr);

                {
                    Gdiplus::Bitmap right_bmp(pStreamR);
                    STUTTO_ASSERT(right_bmp.GetLastStatus() == Gdiplus::Ok);

                    Gdiplus::PointF peak_r = detail::compute_peak_pixel(right_rep, 1200, 675, 1.0f);
                    float flipped_x = peak_r.X - 72.0f - 12.5f;
                    float flipped_y = peak_r.Y - 11.0f;

                    int amber_flipped = 0;
                    for (int y = std::lround(flipped_y + 4.0f); y <= std::lround(flipped_y + 18.0f); ++y) {
                        for (int x = std::lround(flipped_x + 6.0f); x <= std::lround(flipped_x + 66.0f); ++x) {
                            Gdiplus::Color px;
                            right_bmp.GetPixel(x, y, &px);
                            if (is_amber(px)) ++amber_flipped;
                        }
                    }
                    STUTTO_ASSERT(amber_flipped >= 5 && "Right-edge peak must flip callout badge to the left of the dot");

                    // Right of peak dot must have no amber badge text
                    int amber_overflow = 0;
                    for (int y = std::lround(flipped_y + 4.0f); y <= std::lround(flipped_y + 18.0f); ++y) {
                        for (int x = std::lround(peak_r.X + 12.5f); x <= std::lround(peak_r.X + 84.5f); ++x) {
                            if (x < 1200) {
                                Gdiplus::Color px;
                                right_bmp.GetPixel(x, y, &px);
                                if (is_amber(px)) ++amber_overflow;
                            }
                        }
                    }
                    STUTTO_ASSERT(amber_overflow == 0 && "Flipped badge must not leave text overflowing to the right");
                }
                pStreamR->Release();
            }

            // Part C: Top Clamping (peak near top -> badge clamped to plot_y + 4px)
            {
                auto top_rep = report;
                top_rep.frame_timeline[512].duration_ms = 5000.0;
                top_rep.trigger.duration_ms = 5000.0;

                auto top_bytes = CardRenderer::render_card_to_png_bytes(top_rep, opts);
                STUTTO_ASSERT(!top_bytes.empty());

                HGLOBAL hMemT = GlobalAlloc(GMEM_MOVEABLE, top_bytes.size());
                STUTTO_ASSERT(hMemT != nullptr);
                void* pMemT = GlobalLock(hMemT);
                std::memcpy(pMemT, top_bytes.data(), top_bytes.size());
                GlobalUnlock(hMemT);

                IStream* pStreamT = nullptr;
                hr = CreateStreamOnHGlobal(hMemT, TRUE, &pStreamT);
                STUTTO_ASSERT(SUCCEEDED(hr) && pStreamT != nullptr);

                {
                    Gdiplus::Bitmap top_bmp(pStreamT);
                    STUTTO_ASSERT(top_bmp.GetLastStatus() == Gdiplus::Ok);

                    Gdiplus::PointF peak_t = detail::compute_peak_pixel(top_rep, 1200, 675, 1.0f);
                    float callout_x = peak_t.X + 12.5f;

                    // Above clamped_y (y in [258, 273]), there must be no badge background or text
                    int badge_ink_above = 0;
                    for (int y = 258; y < 274; ++y) {
                        for (int x = std::lround(callout_x + 6.0f); x <= std::lround(callout_x + 66.0f); ++x) {
                            Gdiplus::Color px;
                            top_bmp.GetPixel(x, y, &px);
                            if (is_amber(px) || (px.GetR() == 24 && px.GetG() == 30 && px.GetB() == 43)) {
                                ++badge_ink_above;
                            }
                        }
                    }
                    STUTTO_ASSERT(badge_ink_above == 0 && "Peak callout badge must not protrude above plot_y + 4px clamp");

                    // Inside clamped badge (y in [278, 292]), amber text must be present
                    int amber_clamped = 0;
                    for (int y = 278; y <= 292; ++y) {
                        for (int x = std::lround(callout_x + 6.0f); x <= std::lround(callout_x + 66.0f); ++x) {
                            Gdiplus::Color px;
                            top_bmp.GetPixel(x, y, &px);
                            if (is_amber(px)) ++amber_clamped;
                        }
                    }
                    STUTTO_ASSERT(amber_clamped >= 5 && "Top-clamped callout badge must contain amber text");
                }
                pStreamT->Release();
            }

            // Part D: Bottom Clamping (peak near baseline -> badge clamped with 8px margin)
            {
                auto bot_rep = report;
                bot_rep.trigger.duration_ms = 0.1;
                for (auto& pt : bot_rep.frame_timeline) {
                    pt.duration_ms = 0.1;
                }

                auto bot_bytes = CardRenderer::render_card_to_png_bytes(bot_rep, opts);
                STUTTO_ASSERT(!bot_bytes.empty());

                HGLOBAL hMemB = GlobalAlloc(GMEM_MOVEABLE, bot_bytes.size());
                STUTTO_ASSERT(hMemB != nullptr);
                void* pMemB = GlobalLock(hMemB);
                std::memcpy(pMemB, bot_bytes.data(), bot_bytes.size());
                GlobalUnlock(hMemB);

                IStream* pStreamB = nullptr;
                hr = CreateStreamOnHGlobal(hMemB, TRUE, &pStreamB);
                STUTTO_ASSERT(SUCCEEDED(hr) && pStreamB != nullptr);

                {
                    Gdiplus::Bitmap bot_bmp(pStreamB);
                    STUTTO_ASSERT(bot_bmp.GetLastStatus() == Gdiplus::Ok);

                    Gdiplus::PointF peak_b = detail::compute_peak_pixel(bot_rep, 1200, 675, 1.0f);
                    float callout_x = peak_b.X + 12.5f;
                    // plot_y (270) + plot_h (336) - 8px margin = 598px max bottom edge
                    // Callout height = 22px -> clamped callout_y = 576px

                    // Below 598px (y in [599, 606]), there must be no badge background or text
                    int badge_ink_below = 0;
                    for (int y = 599; y <= 606; ++y) {
                        for (int x = std::lround(callout_x + 6.0f); x <= std::lround(callout_x + 66.0f); ++x) {
                            Gdiplus::Color px;
                            bot_bmp.GetPixel(x, y, &px);
                            if (is_amber(px) || (px.GetR() == 24 && px.GetG() == 30 && px.GetB() == 43)) {
                                ++badge_ink_below;
                            }
                        }
                    }
                    STUTTO_ASSERT(badge_ink_below == 0 && "Peak callout badge must not protrude below bottom 8px margin clamp");

                    // Inside clamped badge (y in [578, 594]), amber text must be present
                    int amber_bot = 0;
                    for (int y = 578; y <= 594; ++y) {
                        for (int x = std::lround(callout_x + 6.0f); x <= std::lround(callout_x + 66.0f); ++x) {
                            Gdiplus::Color px;
                            bot_bmp.GetPixel(x, y, &px);
                            if (is_amber(px)) ++amber_bot;
                        }
                    }
                    STUTTO_ASSERT(amber_bot >= 5 && "Bottom-clamped callout badge must contain amber text");
                }
                pStreamB->Release();
            }

            // Part E: Simultaneous Top Clamping & Right-Edge Flip (Peak at top-right corner)
            {
                auto tr_rep = report;
                tr_rep.frame_timeline.back().duration_ms = 5000.0; // Spike at last frame
                tr_rep.trigger.duration_ms = 16.67;               // Ensure anchor is not preferred

                auto tr_bytes = CardRenderer::render_card_to_png_bytes(tr_rep, opts);
                STUTTO_ASSERT(!tr_bytes.empty());

                HGLOBAL hMemTR = GlobalAlloc(GMEM_MOVEABLE, tr_bytes.size());
                STUTTO_ASSERT(hMemTR != nullptr);
                void* pMemTR = GlobalLock(hMemTR);
                std::memcpy(pMemTR, tr_bytes.data(), tr_bytes.size());
                GlobalUnlock(hMemTR);

                IStream* pStreamTR = nullptr;
                hr = CreateStreamOnHGlobal(hMemTR, TRUE, &pStreamTR);
                STUTTO_ASSERT(SUCCEEDED(hr) && pStreamTR != nullptr);

                {
                    Gdiplus::Bitmap tr_bmp(pStreamTR);
                    STUTTO_ASSERT(tr_bmp.GetLastStatus() == Gdiplus::Ok);

                    Gdiplus::PointF peak_tr = detail::compute_peak_pixel(tr_rep, 1200, 675, 1.0f);
                    float flipped_x = peak_tr.X - 72.0f - 12.5f;

                    // Above clamped_y (y in [258, 273]), there must be no badge background or text
                    int ink_above = 0;
                    for (int y = 258; y < 274; ++y) {
                        for (int x = std::lround(flipped_x + 6.0f); x <= std::lround(flipped_x + 66.0f); ++x) {
                            Gdiplus::Color px;
                            tr_bmp.GetPixel(x, y, &px);
                            if (is_amber(px) || (px.GetR() == 24 && px.GetG() == 30 && px.GetB() == 43)) {
                                ++ink_above;
                            }
                        }
                    }
                    STUTTO_ASSERT(ink_above == 0 && "Simultaneous top-clamped and flipped badge must not protrude above plot_y + 4px");

                    // Inside clamped and flipped badge (y in [278, 292], x in [flipped_x + 6, flipped_x + 66])
                    int amber_tr = 0;
                    for (int y = 278; y <= 292; ++y) {
                        for (int x = std::lround(flipped_x + 6.0f); x <= std::lround(flipped_x + 66.0f); ++x) {
                            Gdiplus::Color px;
                            tr_bmp.GetPixel(x, y, &px);
                            if (is_amber(px)) ++amber_tr;
                        }
                    }
                    STUTTO_ASSERT(amber_tr >= 5 && "Simultaneous top-clamped and flipped badge must contain amber text");
                }
                pStreamTR->Release();
            }
        }
    }
    pStream->Release();

    std::cout << "  -> UI/UX regressions (v7) PASSED.\n";
}

static void test_palette_and_theme() {
    using stuttometer::AttributionTag;
    using stuttometer::MetricSeverity;

    g_theme.init();

    // Attribution colors match centralized palette constants.
    // Hue-shifted per Plan §2.3 to eliminate collisions with severity colors:
    //   WARNING = #F59E0B (hue ~38°), DANGER = #EF4444 (hue 0°)
    // The new attribution hues (~18° rust and ~12° brick) are intentionally
    // distinct. Do not revert without re-verifying hue separation on the
    // dark canvas (COLOR_BG #111317, COLOR_CARD_BG #1C212C).
    STUTTO_ASSERT(COLOR_ATTR_GAME_ENGINE         == RGB(0xa8, 0x7a, 0x3c));
    STUTTO_ASSERT(COLOR_ATTR_EXTERNAL_CONTENTION == RGB(0xa8, 0x5a, 0x4a));
    STUTTO_ASSERT(COLOR_ATTR_DWM_COMPOSITION     == RGB(0x9a, 0x64, 0xcd));
    STUTTO_ASSERT(COLOR_ATTR_UNKNOWN             == RGB(0x69, 0x73, 0x82));

    STUTTO_ASSERT(get_attribution_color(AttributionTag::GAME_ENGINE) == COLOR_ATTR_GAME_ENGINE);
    STUTTO_ASSERT(get_attribution_color(AttributionTag::DWM_COMPOSITION) == COLOR_ATTR_DWM_COMPOSITION);
    STUTTO_ASSERT(get_attribution_color(AttributionTag::EXTERNAL_CONTENTION) == COLOR_ATTR_EXTERNAL_CONTENTION);
    STUTTO_ASSERT(get_attribution_color(AttributionTag::UNKNOWN) == COLOR_ATTR_UNKNOWN);
    STUTTO_ASSERT(get_attribution_color(static_cast<AttributionTag>(99)) == COLOR_ATTR_UNKNOWN);

    // Severity colors match centralized palette constants
    STUTTO_ASSERT(COLOR_SEV_NORMAL               == RGB(0xf1, 0xf5, 0xf9));
    STUTTO_ASSERT(COLOR_SEV_WARNING              == RGB(0xf5, 0x9e, 0x0b));
    STUTTO_ASSERT(COLOR_SEV_DANGER               == RGB(0xef, 0x44, 0x44));

    STUTTO_ASSERT(get_severity_color(MetricSeverity::NORMAL) == COLOR_SEV_NORMAL);
    STUTTO_ASSERT(get_severity_color(MetricSeverity::WARNING) == COLOR_SEV_WARNING);
    STUTTO_ASSERT(get_severity_color(MetricSeverity::DANGER) == COLOR_SEV_DANGER);
    STUTTO_ASSERT(get_severity_color(static_cast<MetricSeverity>(99)) == COLOR_SEV_NORMAL);

    // Badge constants
    STUTTO_ASSERT(COLOR_BADGE_BG                 == RGB(0x18, 0x1c, 0x26));
    STUTTO_ASSERT(COLOR_BADGE_BORDER             == RGB(0x2c, 0x34, 0x46));

    // Severity brush cache validation (exercises active cache)
    STUTTO_ASSERT(get_severity_brush(MetricSeverity::NORMAL)  == g_theme.br_sev_normal);
    STUTTO_ASSERT(get_severity_brush(MetricSeverity::WARNING) == g_theme.br_sev_warning);
    STUTTO_ASSERT(get_severity_brush(MetricSeverity::DANGER)  == g_theme.br_sev_danger);

    // Warning banner GDI resource cache validation (Issue #5 / Finding #22)
    STUTTO_ASSERT(g_theme.br_warn_banner != nullptr);
    STUTTO_ASSERT(g_theme.br_warn_accent != nullptr);
    STUTTO_ASSERT(g_theme.pen_warn_banner != nullptr);
    LOGBRUSH lb_banner{}, lb_accent{};
    STUTTO_ASSERT(GetObjectW(g_theme.br_warn_banner, sizeof(lb_banner), &lb_banner) == sizeof(lb_banner));
    STUTTO_ASSERT(lb_banner.lbColor == RGB(45, 33, 14));
    STUTTO_ASSERT(GetObjectW(g_theme.br_warn_accent, sizeof(lb_accent), &lb_accent) == sizeof(lb_accent));
    STUTTO_ASSERT(lb_accent.lbColor == COLOR_ACCENT_AMB);
    LOGPEN lp_banner{};
    STUTTO_ASSERT(GetObjectW(g_theme.pen_warn_banner, sizeof(lp_banner), &lp_banner) == sizeof(lp_banner));
    STUTTO_ASSERT(lp_banner.lopnColor == RGB(120, 82, 18));

    // Monotonic ordering
    STUTTO_ASSERT(static_cast<uint8_t>(MetricSeverity::NORMAL) < static_cast<uint8_t>(MetricSeverity::WARNING));
    STUTTO_ASSERT(static_cast<uint8_t>(MetricSeverity::WARNING) < static_cast<uint8_t>(MetricSeverity::DANGER));

    g_theme.destroy();
    STUTTO_ASSERT(g_theme.br_warn_banner == nullptr);
    STUTTO_ASSERT(g_theme.br_warn_accent == nullptr);
    STUTTO_ASSERT(g_theme.pen_warn_banner == nullptr);

    std::cout << "  -> Centralized Palette & Theme (v1.0) PASSED.\n";
}

static void test_osd_toast_layered_clickthrough_styles() {
    std::cout << "[TEST] Validating OsdToast WS_EX_LAYERED | WS_EX_TRANSPARENT click-through styles (C5-6)...\n";

    stuttometer::gui::OsdToast toast;
    STUTTO_ASSERT(toast.create(GetModuleHandleW(nullptr)));
    STUTTO_ASSERT(toast.hwnd() != nullptr);
    STUTTO_ASSERT(!toast.is_visible());

    const LONG_PTR ex = GetWindowLongPtrW(toast.hwnd(), GWL_EXSTYLE);
    STUTTO_ASSERT((ex & WS_EX_LAYERED) != 0);
    STUTTO_ASSERT((ex & WS_EX_TRANSPARENT) != 0);
    STUTTO_ASSERT((ex & WS_EX_TOPMOST) != 0);
    STUTTO_ASSERT((ex & WS_EX_NOACTIVATE) != 0);
    STUTTO_ASSERT((ex & WS_EX_TOOLWINDOW) != 0);

    BYTE alpha = 0;
    DWORD flags = 0;
    STUTTO_ASSERT(GetLayeredWindowAttributes(toast.hwnd(), nullptr, &alpha, &flags) != FALSE);
    STUTTO_ASSERT(alpha == 255);
    STUTTO_ASSERT((flags & LWA_ALPHA) != 0);

    toast.destroy();
    STUTTO_ASSERT(toast.hwnd() == nullptr);
    std::cout << "  -> OsdToast layered click-through styles (C5-6) PASSED.\n";
}

// Regression (#11b): Judder report Y-axis scaling ignores multi-second episode span
static void test_judder_card_y_axis_scaling() {
    std::cout << "[TEST] Verifying judder CardRenderer Y-axis scaling (#11b)...\n";
    auto report = create_dummy_report();
    report.trigger.source = TriggerSource::FRAME_PACING_JUDDER;
    report.trigger.reason = TriggerReason::CADENCE_JUDDER;
    report.trigger.duration_ms = 2000.0; // Episode span
    report.present_threshold_ms = 16.67;
    report.frame_timeline.clear();
    for (int i = 0; i < 10; ++i) {
        FrameTimelinePoint pt{};
        pt.frame_index = static_cast<uint32_t>(i);
        pt.relative_index = i - 5;
        pt.duration_ms = (i % 2 == 0) ? 10.0 : 23.0;
        pt.is_trigger_frame = (i == 5);
        report.frame_timeline.push_back(pt);
    }

    const Gdiplus::PointF peak = stuttometer::gui::detail::compute_peak_pixel(report, 1200, 675, 1.0f);
    // plot_y = 268.0, plot_h = 338.0 -> 23ms / 50ms = 0.46 height -> y ~ 268 + 338 * 0.54 = 450.5
    // (Whereas if scaled by 2000*1.2 = 2400ms, y would be ~602.8 near the bottom)
    STUTTO_ASSERT(peak.Y < 480.0f);
    auto bytes = CardRenderer::render_card_to_png_bytes(report);
    STUTTO_ASSERT(!bytes.empty());
    std::cout << "  -> Judder CardRenderer Y-axis scaling PASSED.\n";
}

static void test_tier0_adaptive_bars_and_edge_cases() {
    std::cout << "[TEST] Verifying Tier 0 adaptive bars (<=60), high-FPS Y-axis, anchor_lost, and edge trigger clamping...\n";
    // 1. 34-frame high-FPS report (4.0 ms spike at right edge)
    {
        auto rep = create_dummy_report();
        rep.target_process = "Overwatch.exe";
        rep.trigger.duration_ms = 4.0;
        rep.trigger.baseline_avg_ms = 1.6;
        rep.trigger.baseline_fps = 619.2;
        rep.trigger.spike_ratio = 2.5;
        rep.present_threshold_ms = 16.67;
        rep.frame_timeline.clear();
        for (int i = 0; i < 34; ++i) {
            FrameTimelinePoint pt{};
            pt.frame_index = static_cast<uint32_t>(i);
            pt.relative_index = i - 33;
            pt.offset_from_trigger_ms = (i - 33) * 1.6;
            pt.duration_ms = (i == 33) ? 4.0 : 1.6;
            pt.is_trigger_frame = (i == 33);
            rep.frame_timeline.push_back(pt);
        }

        const Gdiplus::PointF peak = detail::compute_peak_pixel(rep, 1200, 675, 1.0f);
        // 4.0 ms on 0..6.0 ms auto-scaled Y-axis => ~67% height from bottom (y ~ 270 + 336 * 0.333 = 382)
        STUTTO_ASSERT(peak.Y < 420.0f && "High-FPS 4.0 ms spike must auto-scale Y-axis instead of being squashed near 606px");

        auto bytes = CardRenderer::render_card_to_png_bytes(rep);
        STUTTO_ASSERT(!bytes.empty());
    }

    // 2. anchor_lost (strictly post-trigger frames, relative_index >= 1)
    {
        auto rep = create_dummy_report();
        for (size_t i = 0; i < rep.frame_timeline.size(); ++i) {
            rep.frame_timeline[i].relative_index = static_cast<int32_t>(i) + 1;
            rep.frame_timeline[i].is_trigger_frame = false;
            rep.frame_timeline[i].offset_from_trigger_ms = static_cast<double>(i + 1) * 1.6;
        }
        auto bytes = CardRenderer::render_card_to_png_bytes(rep);
        STUTTO_ASSERT(!bytes.empty());
    }

    // 3. Judder with empty timeline (must not fabricate ~0.5 FPS)
    {
        auto rep = create_dummy_report();
        rep.trigger.source = TriggerSource::FRAME_PACING_JUDDER;
        rep.trigger.reason = TriggerReason::CADENCE_JUDDER;
        rep.trigger.duration_ms = 2000.0;
        rep.frame_timeline.clear();
        auto bytes = CardRenderer::render_card_to_png_bytes(rep);
        STUTTO_ASSERT(!bytes.empty());
    }

    // 4. Single-point timeline & non-finite duration guard
    {
        auto rep = create_dummy_report();
        rep.frame_timeline.resize(1);
        rep.frame_timeline[0].duration_ms = std::numeric_limits<double>::quiet_NaN();
        auto bytes = CardRenderer::render_card_to_png_bytes(rep);
        STUTTO_ASSERT(!bytes.empty());
    }
    std::cout << "  -> Tier 0 adaptive bars and edge cases PASSED.\n";
}

static void test_truthful_anchor_on_found_prec() {
    std::cout << "[TEST] Verifying CardRenderer does not fabricate trigger anchor on found_prec (relative_index==0, is_trigger_frame==false)...\n";
    auto rep = create_dummy_report();
    rep.present_threshold_ms = 16.67;
    rep.frame_timeline.clear();
    for (int i = 0; i < 11; ++i) {
        FrameTimelinePoint pt{};
        pt.frame_index = static_cast<uint32_t>(i);
        pt.relative_index = i - 2; // index 2 has relative_index == 0 (closest preceding)
        pt.offset_from_trigger_ms = -50.0 + static_cast<double>(i) * 4.5;
        pt.duration_ms = (i == 7) ? 42.0 : 12.0; // true peak is index 7, not index 2
        pt.is_trigger_frame = false;             // AGENTS.md §3: found_prec has no trigger anchor
        rep.frame_timeline.push_back(pt);
    }

    const Gdiplus::PointF peak = detail::compute_peak_pixel(rep, 1200, 675, 1.0f);
    // plot_x = 16 + 44 = 60, plot_w = 1168 - 54 = 1114; index 7/10 => ~60 + 0.7 * 1114 = ~839.8
    // index 2/10 would be ~60 + 0.2 * 1114 = ~282.8
    STUTTO_ASSERT(peak.X > 700.0f && "Peak must track true max sample (index 7), not fabricated relative_index==0 anchor");

    auto bytes = CardRenderer::render_card_to_png_bytes(rep);
    STUTTO_ASSERT(!bytes.empty());
    std::cout << "  -> Truthful anchor on found_prec PASSED.\n";
}

static void test_card_renderer_redacts_non_sys_summary() {
    std::cout << "[TEST] Verifying CardRenderer non-.sys summary redaction...\n";
    auto rep = create_dummy_report();
    rep.redacted = false;
    rep.attribution_redacted = false;
    rep.attribution_process = "hal.dll (System)";
    rep.diagnoses[0].summary = "Driver hal.dll stalled on Core 2";
    EvidenceItem ev{};
    ev.driver_module = "hal.dll";
    rep.diagnoses[0].evidence.push_back(ev);

    const std::string scrubbed = redact_diagnosis_summary(rep, rep.diagnoses[0], collect_report_ids(rep));
    STUTTO_ASSERT(scrubbed.find("hal.dll") == std::string::npos);
    STUTTO_ASSERT(scrubbed.find("module_REDACTED") != std::string::npos);

    CardRenderOptions opts{};
    opts.redact = true;
    auto bytes = CardRenderer::render_card_to_png_bytes(rep, opts);
    STUTTO_ASSERT(!bytes.empty());
    std::cout << "  -> CardRenderer non-.sys summary redaction PASSED.\n";
}

static void test_card_renderer_phase8_extreme_inputs() {
    std::cout << "[TEST] Verifying CardRenderer rejects NaN/Inf dpi_scale and handles extreme durations (H-15/M-28)...\n";
    auto rep = create_dummy_report();

    // 1. NaN / +Inf / -Inf dpi_scale must cleanly return empty bytes
    for (double bad_scale : {
             std::numeric_limits<double>::quiet_NaN(),
             std::numeric_limits<double>::infinity(),
             -std::numeric_limits<double>::infinity(),
             0.0,
             -1.5
         }) {
        CardRenderOptions opts{};
        opts.dpi_scale = bad_scale;
        STUTTO_ASSERT(CardRenderer::render_card_to_png_bytes(rep, opts).empty());
        STUTTO_ASSERT(CardRenderer::render_card_to_dib_bytes(rep, opts).empty());
    }

    // 2. Huge base_width + tiny dpi_scale must not crash or trigger invalid num_cols
    {
        CardRenderOptions opts{};
        opts.base_width = 1000000;
        opts.base_height = 675;
        opts.dpi_scale = 0.0012; // ~1200 x 1
        auto bytes = CardRenderer::render_card_to_png_bytes(rep, opts);
        (void)bytes; // Either empty or valid PNG, must not fastfail/crash
    }

    // 3. Extreme trigger.duration_ms (1e-40, 1e20) must not crash or fastfail wfmt/DrawString
    for (double extreme_ms : { 1e-40, 1e20 }) {
        auto ext_rep = create_dummy_report();
        ext_rep.trigger.duration_ms = extreme_ms;
        ext_rep.trigger.baseline_avg_ms = 16.67;
        ext_rep.trigger.baseline_fps = 60.0;
        auto bytes = CardRenderer::render_card_to_png_bytes(ext_rep);
        STUTTO_ASSERT(!bytes.empty());
    }

    std::cout << "  -> CardRenderer Phase 8 extreme inputs PASSED.\n";
}

static void test_card_renderer_degraded_kernel_banner() {
    std::cout << "[TEST] Verifying CardRenderer Row 3 degraded kernel ETW warning (Issue #5)...\n";
    CardRenderOptions opts{};
    opts.base_width = 1200;
    opts.base_height = 675;
    opts.dpi_scale = 1.0;

    auto is_amber = [](const Gdiplus::Color& px) -> bool {
        return (px.GetR() > 180 &&
                px.GetG() > 100 &&
                px.GetR() > px.GetG() &&
                px.GetR() > px.GetB() + 30);
    };

    auto count_row3_amber = [&](const DiagnosticReport& rep, double dpi_scale, int x_min, int x_max) -> int {
        CardRenderOptions local_opts = opts;
        local_opts.dpi_scale = dpi_scale;
        auto bytes = CardRenderer::render_card_to_png_bytes(rep, local_opts);
        STUTTO_ASSERT(!bytes.empty());
        HGLOBAL hMem = GlobalAlloc(GMEM_MOVEABLE, bytes.size());
        STUTTO_ASSERT(hMem != nullptr);
        void* pMem = GlobalLock(hMem);
        std::memcpy(pMem, bytes.data(), bytes.size());
        GlobalUnlock(hMem);

        IStream* pStream = nullptr;
        HRESULT hr = CreateStreamOnHGlobal(hMem, TRUE, &pStream);
        STUTTO_ASSERT(SUCCEEDED(hr) && pStream != nullptr);

        int count = 0;
        {
            Gdiplus::Bitmap bmp(pStream);
            STUTTO_ASSERT(bmp.GetLastStatus() == Gdiplus::Ok);
            const int y_min = static_cast<int>(std::lround(116.0 * dpi_scale));
            const int y_max = std::min(static_cast<int>(bmp.GetHeight()) - 1, static_cast<int>(std::lround(132.0 * dpi_scale)));
            const int cx_min = std::max(0, x_min);
            const int cx_max = std::min(static_cast<int>(bmp.GetWidth()) - 1, x_max);
            for (int y = y_min; y <= y_max; ++y) {
                for (int x = cx_min; x <= cx_max; ++x) {
                    Gdiplus::Color px;
                    bmp.GetPixel(x, y, &px);
                    if (is_amber(px)) ++count;
                }
            }
        }
        pStream->Release();
        return count;
    };

    // 1. Healthy full-tier report with zero loss -> 0 amber pixels across full Row 3 width
    auto healthy = create_dummy_report();
    healthy.provider_tier = "full";
    healthy.dropped_events = 0;
    healthy.producer_dropped_events = 0;
    healthy.etw_events_lost = 0;
    STUTTO_ASSERT(count_row3_amber(healthy, 1.0, 40, 1150) == 0);

    // 2. Degraded full-tier report (all 4 kernel providers inactive) -> amber warning in Row 3
    auto degraded = healthy;
    degraded.provider_context.kernel_dpc_active = false;
    degraded.provider_context.kernel_disk_active = false;
    degraded.provider_context.kernel_cswitch_active = false;
    degraded.provider_context.kernel_pagefault_active = false;
    STUTTO_ASSERT(count_row3_amber(degraded, 1.0, 40, 1150) >= 20);

    // 3. Degraded standard-tier report -> amber warning in Row 3
    auto std_degraded = degraded;
    std_degraded.provider_tier = "standard";
    STUTTO_ASSERT(count_row3_amber(std_degraded, 1.0, 40, 1150) >= 20);

    // 4. Healthy standard-tier partial-active (T, T, F, T) -> 0 amber pixels in Row 3
    auto std_healthy = healthy;
    std_healthy.provider_tier = "standard";
    std_healthy.provider_context.kernel_cswitch_active = false;
    STUTTO_ASSERT(count_row3_amber(std_healthy, 1.0, 40, 1150) == 0);

    // 5. Minimal / MINIMAL-tier reports (kernel providers intentionally disabled) -> 0 amber pixels
    auto minimal = degraded;
    minimal.provider_tier = "minimal";
    STUTTO_ASSERT(count_row3_amber(minimal, 1.0, 40, 1150) == 0);
    minimal.provider_tier = "MINIMAL";
    STUTTO_ASSERT(count_row3_amber(minimal, 1.0, 40, 1150) == 0);

    // 6. Minimal-tier with upstream telemetry loss -> still renders amber loss warning
    auto min_loss = minimal;
    min_loss.provider_tier = "minimal";
    min_loss.etw_events_lost = 7;
    STUTTO_ASSERT(count_row3_amber(min_loss, 1.0, 40, 1150) >= 20);

    // 7. Combined total_loss > 0 && kernel_degraded -> amber across full width AND past degraded-only prefix
    auto combined = degraded;
    combined.dropped_events = 3;
    combined.etw_events_lost = 5;
    const int combined_full = count_row3_amber(combined, 1.0, 40, 1150);
    const int loss_only_full = count_row3_amber(min_loss, 1.0, 40, 1150);
    STUTTO_ASSERT(combined_full >= 40);
    STUTTO_ASSERT(combined_full > loss_only_full);
    STUTTO_ASSERT(count_row3_amber(combined, 1.0, 280, 1150) >= 10);

    // 8. HiDPI dpi_scale = 1.5 (scaled Row 3 scan bounds: y = 174..198, x = 60..1725)
    STUTTO_ASSERT(count_row3_amber(combined, 1.5, 60, 1725) >= 40);
    STUTTO_ASSERT(count_row3_amber(healthy, 1.5, 60, 1725) == 0);

    std::cout << "  -> CardRenderer Row 3 degraded kernel ETW warning PASSED.\n";
}

void test_card_renderer_i18n_smoke() {
    auto report = create_dummy_report();
    CardRenderOptions opts;
    opts.base_width = 1200;
    opts.base_height = 675;
    opts.dpi_scale = 1.0;

    // Static default must still be EN
    STUTTO_ASSERT(stuttometer::gui::i18n::active_language() == stuttometer::gui::i18n::UiLanguage::EN);

    auto verify_png_bytes = [](const std::vector<uint8_t>& bytes) {
        STUTTO_ASSERT(bytes.size() > 64);
        STUTTO_ASSERT(bytes[0] == 0x89 && bytes[1] == 'P' && bytes[2] == 'N' && bytes[3] == 'G');
        HGLOBAL hMem = GlobalAlloc(GMEM_MOVEABLE, bytes.size());
        STUTTO_ASSERT(hMem != nullptr);
        void* pMem = GlobalLock(hMem);
        std::memcpy(pMem, bytes.data(), bytes.size());
        GlobalUnlock(hMem);
        IStream* pStream = nullptr;
        STUTTO_ASSERT(SUCCEEDED(CreateStreamOnHGlobal(hMem, TRUE, &pStream)) && pStream != nullptr);
        {
            Gdiplus::Bitmap bmp(pStream);
            STUTTO_ASSERT(bmp.GetLastStatus() == Gdiplus::Ok);
            STUTTO_ASSERT(bmp.GetWidth() == 1200);
            STUTTO_ASSERT(bmp.GetHeight() == 675);
        }
        pStream->Release();
    };

    const auto en_bytes = CardRenderer::render_card_to_png_bytes(report, opts);
    verify_png_bytes(en_bytes);

    std::vector<uint8_t> ru_bytes;
    {
        stuttometer::gui::i18n::ScopedLanguageOverride guard_ru(stuttometer::gui::i18n::UiLanguage::RU);
        STUTTO_ASSERT(stuttometer::gui::i18n::active_language() == stuttometer::gui::i18n::UiLanguage::RU);
        ru_bytes = CardRenderer::render_card_to_png_bytes(report, opts);
        verify_png_bytes(ru_bytes);
    }

    std::vector<uint8_t> zh_bytes;
    {
        stuttometer::gui::i18n::ScopedLanguageOverride guard_zh(stuttometer::gui::i18n::UiLanguage::ZH_CN);
        STUTTO_ASSERT(stuttometer::gui::i18n::active_language() == stuttometer::gui::i18n::UiLanguage::ZH_CN);
        zh_bytes = CardRenderer::render_card_to_png_bytes(report, opts);
        verify_png_bytes(zh_bytes);
    }

    // Localized card labels must produce distinct rendered PNGs across EN / RU / ZH_CN
    STUTTO_ASSERT(en_bytes != ru_bytes);
    STUTTO_ASSERT(en_bytes != zh_bytes);
    STUTTO_ASSERT(ru_bytes != zh_bytes);

    STUTTO_ASSERT(stuttometer::gui::i18n::active_language() == stuttometer::gui::i18n::UiLanguage::EN);
    std::cout << "  -> CardRenderer i18n smoke test (EN / RU / ZH_CN) PASSED.\n";
}

int main() {
    _wsetlocale(LC_ALL, L"C");  // Pin C locale to match std::wstringstream behavior
    try {
        test_initialization();
        test_palette_and_theme();
        test_osd_toast_layered_clickthrough_styles();
        test_png_encoding_and_sampling();
        test_clipboard_roundtrip();
        test_attribution_tags();
        test_redaction_permutations();
        test_dpi_scaling();
        test_extreme_metrics();
        test_long_string_truncation();
        test_file_export_and_errors();
        test_ui_ux_regressions();
        test_judder_card_y_axis_scaling();
        test_tier0_adaptive_bars_and_edge_cases();
        test_truthful_anchor_on_found_prec();
        test_card_renderer_redacts_non_sys_summary();
        test_card_renderer_phase8_extreme_inputs();
        test_card_renderer_degraded_kernel_banner();
        test_card_renderer_i18n_smoke();

        CardRenderer::shutdown();

        // Verify one-shot lifecycle contract: re-initialization prohibited after shutdown
        STUTTO_ASSERT(!CardRenderer::initialize() && "Re-initialization after shutdown must return false");
        STUTTO_ASSERT(!CardRenderer::is_initialized() && "Must report not initialized after shutdown");

        CoUninitialize();

        std::cout << "\n========================================\n";
        std::cout << " ALL CARD RENDERER TESTS PASSED (100%)\n";
        std::cout << "========================================\n";
        return 0;
    } catch (const std::exception& e) {
        std::cerr << "\n[TEST RUNNER FATAL ERROR] " << e.what() << "\n";
        return 1;
    }
}
