#include "test_common.hpp"
#include "stuttometer/internal/display_strings.hpp"
#include "sound_cues.hpp"
#include "theme.hpp"
#include "gui_helpers.hpp"
#include "dark_controls.hpp"
#include "gui_state.hpp"

#include <cmath>
#include <cstdint>
#include <cstring>
#include <iostream>
#include <limits>
#include <string>
#include <vector>

// Minimal definitions for gui_state globals referenced by dark_controls.cpp,
// keeping test_gui_helpers free of GuiController / OsdToast / GDI+ dependencies.
namespace stuttometer::gui {
GuiSessionState g_current_session_state = GuiSessionState::IDLE;
UINT g_hotkey_vk = VK_F11;
UINT g_hotkey_mods = MOD_CONTROL;
std::wstring format_hotkey_display(UINT, UINT) { return L"Ctrl+F11"; }
} // namespace stuttometer::gui

namespace {

uint32_t read_u32_le(const std::vector<uint8_t>& buf, size_t offset) {
    uint32_t v = 0;
    std::memcpy(&v, buf.data() + offset, sizeof(v));
    return v;
}

uint16_t read_u16_le(const std::vector<uint8_t>& buf, size_t offset) {
    uint16_t v = 0;
    std::memcpy(&v, buf.data() + offset, sizeof(v));
    return v;
}

void test_display_strings() {
    std::cout << "[TEST] Testing display_strings mapping & unknown passthrough...\n";
    using namespace stuttometer::display;

    // Trigger sources
    STUTTO_ASSERT(!trigger_source_display("DXGI_PRESENT_STUTTER").empty());
    STUTTO_ASSERT(!trigger_source_display("KERNEL_FRAME_STALL").empty());
    STUTTO_ASSERT(!trigger_source_display("FRAME_PACING_JUDDER").empty());
    STUTTO_ASSERT(!trigger_source_display("DWM_GLITCH").empty());
    STUTTO_ASSERT(!trigger_source_display("AUDIO_GLITCH").empty());
    STUTTO_ASSERT(!trigger_source_display("MANUAL").empty());
    STUTTO_ASSERT(trigger_source_display("UNKNOWN_CUSTOM_SRC") == "UNKNOWN_CUSTOM_SRC");

    // Trigger reasons
    STUTTO_ASSERT(!trigger_reason_display("STATIC_THRESHOLD").empty());
    STUTTO_ASSERT(!trigger_reason_display("RELATIVE_SPIKE").empty());
    STUTTO_ASSERT(!trigger_reason_display("STATISTICAL_OUTLIER").empty());
    STUTTO_ASSERT(!trigger_reason_display("CADENCE_JUDDER").empty());
    STUTTO_ASSERT(!trigger_reason_display("AUDIO_BUFFER_UNDERRUN").empty());
    STUTTO_ASSERT(!trigger_reason_display("DWM_COMPOSITOR_GLITCH").empty());
    STUTTO_ASSERT(trigger_reason_display("MY_UNKNOWN_REASON") == "MY_UNKNOWN_REASON");

    // Hypotheses including "unattributed" and unknown passthrough
    STUTTO_ASSERT(!hypothesis_display("unattributed").empty());
    STUTTO_ASSERT(hypothesis_display("unattributed") != "unattributed");
    STUTTO_ASSERT(!hypothesis_display("dpc_isr_contention").empty());
    STUTTO_ASSERT(!hypothesis_display("d3d12_pso_compilation").empty());
    STUTTO_ASSERT(hypothesis_display("custom_unknown_hyp_xyz") == "custom_unknown_hyp_xyz");

    std::cout << "  -> display_strings PASSED.\n";
}

void test_sound_cues_wav_generation() {
    std::cout << "[TEST] Testing generate_sine_wav header, payload & invalid-input guards...\n";
    using stuttometer::gui::generate_sine_wav;

    const auto wav = generate_sine_wav(440.0f, 0.1f, 0.5f);
    STUTTO_ASSERT(wav.size() > 44);
    STUTTO_ASSERT(std::memcmp(wav.data(), "RIFF", 4) == 0);
    STUTTO_ASSERT(std::memcmp(wav.data() + 8, "WAVE", 4) == 0);
    STUTTO_ASSERT(std::memcmp(wav.data() + 12, "fmt ", 4) == 0);
    STUTTO_ASSERT(std::memcmp(wav.data() + 36, "data", 4) == 0);
    STUTTO_ASSERT(read_u16_le(wav, 20) == 1);     // PCM
    STUTTO_ASSERT(read_u16_le(wav, 22) == 1);     // Mono
    STUTTO_ASSERT(read_u32_le(wav, 24) == 44100); // 44.1 kHz
    STUTTO_ASSERT(read_u16_le(wav, 34) == 16);    // 16-bit
    const uint32_t data_bytes = read_u32_le(wav, 40);
    STUTTO_ASSERT(data_bytes == wav.size() - 44);
    STUTTO_ASSERT(data_bytes == 4410U * 2U);

    // Invalid / adversarial inputs must fail closed (empty buffer)
    STUTTO_ASSERT(generate_sine_wav(std::numeric_limits<float>::quiet_NaN(), 0.1f, 0.5f).empty());
    STUTTO_ASSERT(generate_sine_wav(440.0f, std::numeric_limits<float>::quiet_NaN(), 0.5f).empty());
    STUTTO_ASSERT(generate_sine_wav(440.0f, std::numeric_limits<float>::infinity(), 0.5f).empty());
    STUTTO_ASSERT(generate_sine_wav(440.0f, -1.0f, 0.5f).empty());
    STUTTO_ASSERT(generate_sine_wav(440.0f, 0.0f, 0.5f).empty());
    // Huge finite duration is clamped to 60.0s (44100 * 60 samples * 2 bytes + 44-byte WAV header)
    const auto clamped_wav = generate_sine_wav(440.0f, 1e9f, 0.5f);
    STUTTO_ASSERT(clamped_wav.size() == 44U + 44100U * 60U * 2U);

    std::cout << "  -> generate_sine_wav PASSED.\n";
}

void test_theme_ui_scale() {
    std::cout << "[TEST] Testing apply_effective_ui_scale clamping & edge cases...\n";
    using namespace stuttometer::gui;

    const RECT large_work{0, 0, 3840, 2160};
    const RECT small_work{0, 0, 800, 600};

    // Normal scale fits in large work area
    const double s_normal = apply_effective_ui_scale(1.25, 96, large_work, MAIN_WINDOW_STYLE);
    STUTTO_ASSERT(std::isfinite(s_normal) && s_normal >= 1.0 && s_normal <= 1.25 + 1e-6);

    // NaN desired scale falls back safely (>= 1.0)
    const double s_nan = apply_effective_ui_scale(std::numeric_limits<double>::quiet_NaN(), 96, large_work, MAIN_WINDOW_STYLE);
    STUTTO_ASSERT(std::isfinite(s_nan) && s_nan >= 1.0);

    // Small work area clamps down to floor 1.0
    const double s_small = apply_effective_ui_scale(2.5, 96, small_work, MAIN_WINDOW_STYLE);
    STUTTO_ASSERT(std::isfinite(s_small) && s_small == 1.0);

    // dpi == 0 does not divide by zero
    const double s_zero_dpi = apply_effective_ui_scale(1.25, 0, large_work, MAIN_WINDOW_STYLE);
    STUTTO_ASSERT(std::isfinite(s_zero_dpi) && s_zero_dpi >= 1.0);

    std::cout << "  -> apply_effective_ui_scale PASSED.\n";
}

void test_gui_helpers_edit_and_palette() {
    std::cout << "[TEST] Testing read_clamped_edit & resolve_button_palette state matrix...\n";
    using namespace stuttometer::gui;

    g_theme.init();

    // Null HWND fails cleanly
    int out_i = 0;
    STUTTO_ASSERT(!read_clamped_edit(nullptr, 1, 100, out_i));

    // Create hidden parent + EDIT control to exercise read_clamped_edit
    HWND hParent = CreateWindowExW(
        0, L"STATIC", L"stutto_test_parent", WS_OVERLAPPED,
        0, 0, 200, 100, nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
    STUTTO_ASSERT(hParent != nullptr);

    HWND hEdit = CreateWindowExW(
        0, L"EDIT", L"  42  ", WS_CHILD,
        0, 0, 100, 24, hParent, nullptr, GetModuleHandleW(nullptr), nullptr);
    STUTTO_ASSERT(hEdit != nullptr);

    STUTTO_ASSERT(read_clamped_edit(hEdit, 10, 100, out_i) && out_i == 42);

    SetWindowTextW(hEdit, L"500");
    STUTTO_ASSERT(read_clamped_edit(hEdit, 10, 100, out_i) && out_i == 100);

    SetWindowTextW(hEdit, L"-5");
    STUTTO_ASSERT(read_clamped_edit(hEdit, 10, 100, out_i) && out_i == 10);

    SetWindowTextW(hEdit, L"abc");
    STUTTO_ASSERT(!read_clamped_edit(hEdit, 10, 100, out_i));

    double out_d = 0.0;
    SetWindowTextW(hEdit, L"12,5");
    STUTTO_ASSERT(read_clamped_edit(hEdit, 1.0, 50.0, out_d) && std::abs(out_d - 12.5) < 1e-6);

    SetWindowTextW(hEdit, L"nan");
    STUTTO_ASSERT(!read_clamped_edit(hEdit, 1.0, 50.0, out_d));

    // resolve_button_palette full state matrix
    const BtnStyle styles[] = {
        BtnStyle::PrimaryEmerald,
        BtnStyle::DangerRed,
        BtnStyle::SecondarySlate,
        BtnStyle::QuickAction
    };
    for (BtnStyle st : styles) {
        const auto dis = resolve_button_palette(st, true, false, false);
        STUTTO_ASSERT(dis.brush == g_theme.br_btn_disabled);
        STUTTO_ASSERT(dis.pen == g_theme.pen_btn_disabled);
        STUTTO_ASSERT(dis.text_color == COLOR_TEXT_DIM);

        const auto idle = resolve_button_palette(st, false, false, false);
        const auto hov  = resolve_button_palette(st, false, false, true);
        const auto prs  = resolve_button_palette(st, false, true, true);
        STUTTO_ASSERT(idle.brush != nullptr && idle.pen != nullptr);
        STUTTO_ASSERT(hov.brush != nullptr && hov.pen != nullptr);
        STUTTO_ASSERT(prs.brush != nullptr && prs.pen != nullptr);
        STUTTO_ASSERT(prs.brush != idle.brush);
    }

    DestroyWindow(hEdit);
    DestroyWindow(hParent);
    g_theme.destroy();

    std::cout << "  -> read_clamped_edit & resolve_button_palette PASSED.\n";
}

void test_dark_combo_long_item_regression() {
    std::cout << "[TEST] Testing DarkComboSubclassProc with >260-char item strings (C-2 regression)...\n";
    using namespace stuttometer::gui;

    g_theme.init();

    HWND hParent = CreateWindowExW(
        0, L"STATIC", L"stutto_combo_parent", WS_OVERLAPPED,
        0, 0, 400, 200, nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
    STUTTO_ASSERT(hParent != nullptr);

    HWND hCombo = CreateWindowExW(
        0, L"COMBOBOX", L"", WS_CHILD | CBS_DROPDOWNLIST | CBS_HASSTRINGS,
        0, 0, 300, 120, hParent, nullptr, GetModuleHandleW(nullptr), nullptr);
    STUTTO_ASSERT(hCombo != nullptr);

    SetWindowSubclass(hCombo, DarkComboSubclassProc, 1, 0);

    const std::wstring long_item(512, L'W');
    const LRESULT idx = SendMessageW(hCombo, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(long_item.c_str()));
    STUTTO_ASSERT(idx == 0);
    SendMessageW(hCombo, CB_SETCURSEL, 0, 0);

    // Exercise WM_PAINT path on the subclassed combobox with a >260-char selected item
    HDC mem_dc = CreateCompatibleDC(nullptr);
    HBITMAP bmp = CreateCompatibleBitmap(mem_dc, 300, 32);
    HGDIOBJ old_bmp = SelectObject(mem_dc, bmp);
    SendMessageW(hCombo, WM_PRINTCLIENT, reinterpret_cast<WPARAM>(mem_dc), PRF_CLIENT);
    InvalidateRect(hCombo, nullptr, TRUE);
    UpdateWindow(hCombo);
    SelectObject(mem_dc, old_bmp);
    DeleteObject(bmp);
    DeleteDC(mem_dc);

    RemoveWindowSubclass(hCombo, DarkComboSubclassProc, 1);
    DestroyWindow(hCombo);
    DestroyWindow(hParent);
    g_theme.destroy();

    std::cout << "  -> DarkComboSubclassProc >260-char regression PASSED.\n";
}

} // namespace

int main() {
    std::cout << "=== Stuttometer GUI Helpers Unit Tests ===\n";
    try {
        test_display_strings();
        test_sound_cues_wav_generation();
        test_theme_ui_scale();
        test_gui_helpers_edit_and_palette();
        test_dark_combo_long_item_regression();
        std::cout << ">>> All GUI Helpers tests PASSED! <<<\n\n";
        return 0;
    } catch (const std::exception& e) {
        std::cerr << "\n[TEST FAILED] Exception: " << e.what() << "\n";
        return 1;
    }
}
