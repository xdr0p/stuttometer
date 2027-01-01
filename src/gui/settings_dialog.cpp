#include "settings_dialog.hpp"
#include "theme.hpp"
#include "gui_i18n.hpp"
#include "gui_state.hpp"
#include "dark_controls.hpp"
#include "gui_helpers.hpp"

#include <windows.h>
#include <commctrl.h>
#include <shlobj.h>
#include <shobjidl.h>

#include <string>
#include <algorithm>
#include <atomic>
#include <cmath>

namespace stuttometer::gui {

// Settings Dialog Control IDs
constexpr int IDC_SET_HOTKEY_EDIT    = 2001;
constexpr int IDC_SET_CHK_SOUND      = 2002;
constexpr int IDC_SET_CHK_REDACT     = 2003;
constexpr int IDC_SET_CHK_AUDIO      = 2004;
constexpr int IDC_SET_COMBO_TIER     = 2005;
constexpr int IDC_SET_EDIT_PRE_WIN   = 2006;
constexpr int IDC_SET_EDIT_POST_WIN  = 2007;
constexpr int IDC_SET_EDIT_COOLDOWN  = 2008;
constexpr int IDC_SET_COMBO_BUFFER   = 2009;
constexpr int IDC_SET_EDIT_DPC       = 2010;
constexpr int IDC_SET_EDIT_ISR       = 2011;
constexpr int IDC_SET_EDIT_DISK      = 2012;
constexpr int IDC_SET_EDIT_CSWITCH   = 2013;
constexpr int IDC_SET_EDIT_SMI       = 2014;
constexpr int IDC_SET_BTN_RESET      = 2015;
constexpr int IDC_SET_BTN_SAVE       = 2017;
constexpr int IDC_SET_CHK_ADVANCED   = 2018;
constexpr int IDC_SET_EDIT_MEM_ALLOC = 2019;
constexpr int IDC_SET_EDIT_MEM_TRIM  = 2020;
constexpr int IDC_SET_EDIT_MEM_PHYS  = 2021;
constexpr int IDC_SET_COMBO_TRIG_MODE = 2022;
constexpr int IDC_SET_EDIT_SPIKE_MULT = 2023;
constexpr int IDC_SET_EDIT_MIN_DELTA  = 2024;
constexpr int IDC_SET_CHK_JUDDER      = 2025;
constexpr int IDC_SET_EDIT_TARGET_FPS = 2026;
constexpr int IDC_SET_CHK_AUTO_SAVE        = 2027;
constexpr int IDC_SET_EDIT_AUTO_SAVE       = 2028;
constexpr int IDC_SET_BTN_BROWSE_AUTO_SAVE = 2029;
constexpr int IDC_SET_EDIT_D3D12_PSO       = 2030;
constexpr int IDC_SET_EDIT_VRAM_DEMOTED    = 2031;
constexpr int IDC_SET_CHK_OSD              = 2032;
constexpr int IDC_SET_COMBO_OSD_POS        = 2033;
constexpr int IDC_SET_BTN_CANCEL           = 2034;
constexpr int IDC_SET_COMBO_PACING_PROFILE = 2035;
constexpr int IDC_SET_LBL_PROFILE_HINT     = 2036;
constexpr int IDC_SET_COMBO_PRESET         = 2037;
constexpr int IDC_SET_EDIT_JUDDER_MIN_ALT  = 2038;
constexpr int IDC_SET_COMBO_AUTO_SAVE_MODE = 2039;
constexpr int IDC_SET_CHK_TRANSITION_SALIENCE = 2040;
constexpr int IDC_SET_COMBO_UI_SCALE          = 2041;
constexpr int IDC_SET_CHK_PREWARM             = 2042;
constexpr int IDC_SET_COMBO_LANGUAGE          = 2043;
constexpr int IDC_SET_COMBO_OSD_SEVERITY      = 2044;



// -----------------------------------------------------------------------------
// Settings Dialog Implementation
// -----------------------------------------------------------------------------
// Settings Dialog State & Event Handling
// -----------------------------------------------------------------------------
struct ScopedNotificationSuppressor {
    bool& flag;
    explicit ScopedNotificationSuppressor(bool& f) noexcept : flag(f) { flag = true; }
    ~ScopedNotificationSuppressor() noexcept { flag = false; }
    ScopedNotificationSuppressor(const ScopedNotificationSuppressor&) = delete;
    ScopedNotificationSuppressor& operator=(const ScopedNotificationSuppressor&) = delete;
    ScopedNotificationSuppressor(ScopedNotificationSuppressor&&) = delete;
    ScopedNotificationSuppressor& operator=(ScopedNotificationSuppressor&&) = delete;
};

struct SettingsDialogFonts {
    HFONT ui{nullptr};
    HFONT ui_bold{nullptr};
    HFONT ui_sm_bold{nullptr};
};

static SettingsDialogFonts create_settings_dialog_fonts(UINT dpi) noexcept {
    if (dpi == 0) dpi = 96;
    const wchar_t* ui_font = i18n::ui_font_family();
    const bool is_cjk = (i18n::active_language() == i18n::UiLanguage::ZH_CN);
    const int scale_ui    = scale_px(is_cjk ? 16 : 14, dpi);
    const int scale_ui_sm = scale_px(is_cjk ? 14 : 12, dpi);
    SettingsDialogFonts f;
    f.ui         = CreateFontW(scale_ui, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_DONTCARE, ui_font);
    f.ui_bold    = CreateFontW(scale_ui, 0, 0, 0, FW_BOLD, FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_DONTCARE, ui_font);
    f.ui_sm_bold = CreateFontW(scale_ui_sm, 0, 0, 0, FW_BOLD, FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_DONTCARE, ui_font);
    return f;
}

static void destroy_settings_dialog_fonts(SettingsDialogFonts& f) noexcept {
    if (f.ui) { DeleteObject(f.ui); f.ui = nullptr; }
    if (f.ui_bold) { DeleteObject(f.ui_bold); f.ui_bold = nullptr; }
    if (f.ui_sm_bold) { DeleteObject(f.ui_sm_bold); f.ui_sm_bold = nullptr; }
}

static std::wstring resolve_default_reports_dir() {
    struct CoTaskMemGuard {
        PWSTR ptr{nullptr};
        ~CoTaskMemGuard() { if (ptr) CoTaskMemFree(ptr); }
    };
    CoTaskMemGuard local_app_data;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_LocalAppData, 0, nullptr, &local_app_data.ptr)) &&
        local_app_data.ptr && local_app_data.ptr[0] != L'\0') {
        std::wstring base(local_app_data.ptr);
        while (base.size() > 3 && (base.back() == L'\\' || base.back() == L'/')) {
            base.pop_back();
        }
        if (!base.empty() && base.back() != L'\\' && base.back() != L'/') {
            base += L'\\';
        }
        return base + L"Stuttometer\\Reports";
    }
    wchar_t env_buf[MAX_PATH]{};
    DWORD n = GetEnvironmentVariableW(L"LOCALAPPDATA", env_buf, MAX_PATH);
    if (n > 0 && n < MAX_PATH) {
        std::wstring base(env_buf, n);
        while (base.size() > 3 && (base.back() == L'\\' || base.back() == L'/')) {
            base.pop_back();
        }
        if (!base.empty() && base.back() != L'\\' && base.back() != L'/') {
            base += L'\\';
        }
        return base + L"Stuttometer\\Reports";
    }
    return {};
}

struct SettingsDialogState {
    UINT dpi{96};
    double font_ui_scale{1.0};
    HFONT font_ui{nullptr};
    HFONT font_ui_bold{nullptr};
    HFONT font_ui_sm_bold{nullptr};

    uint32_t hotkey_vk{VK_F11};
    uint32_t hotkey_mods{MOD_CONTROL};
    uint32_t original_hotkey_vk{VK_F11};
    uint32_t original_hotkey_mods{MOD_CONTROL};
    bool advanced_unlocked{false};

    HWND h_content{nullptr};
    int scroll_y{0};
    int max_scroll_y{0};

    HWND h_hotkey_edit{nullptr};
    HWND h_combo_ui_scale{nullptr};
    HWND h_combo_language{nullptr};
    HWND h_chk_sound{nullptr};
    HWND h_chk_redact{nullptr};
    HWND h_chk_audio{nullptr};
    HWND h_chk_auto_save{nullptr};
    HWND h_combo_auto_save_mode{nullptr};
    HWND h_edit_auto_save{nullptr};
    HWND h_btn_browse_auto_save{nullptr};
    HWND h_chk_osd{nullptr};
    HWND h_combo_osd_pos{nullptr};
    HWND h_combo_osd_severity{nullptr};
    HWND h_chk_advanced{nullptr};
    HWND h_combo_tier{nullptr};
    HWND h_edit_pre_win{nullptr};
    HWND h_edit_post_win{nullptr};
    HWND h_edit_cooldown{nullptr};
    HWND h_combo_buffer{nullptr};
    HWND h_chk_prewarm{nullptr};
    HWND h_edit_dpc{nullptr};
    HWND h_edit_isr{nullptr};
    HWND h_edit_disk{nullptr};
    HWND h_edit_cswitch{nullptr};
    HWND h_edit_smi{nullptr};
    HWND h_edit_mem_alloc{nullptr};
    HWND h_edit_mem_trim{nullptr};
    HWND h_edit_mem_phys{nullptr};
    HWND h_edit_d3d12_pso{nullptr};
    HWND h_edit_vram_demoted{nullptr};
    HWND h_combo_preset{nullptr};
    HWND h_combo_trig_mode{nullptr};
    HWND h_combo_pacing_profile{nullptr};
    HWND h_edit_target_fps{nullptr};
    HWND h_edit_spike_mult{nullptr};
    HWND h_edit_min_delta{nullptr};
    HWND h_lbl_profile_hint{nullptr};
    HWND h_chk_judder{nullptr};
    HWND h_edit_judder_min_alt{nullptr};
    HWND h_chk_transition_salience{nullptr};
    HWND h_btn_reset{nullptr};
    HWND h_btn_cancel{nullptr};
    HWND h_btn_save{nullptr};
    HWND h_tooltip{nullptr};

    DetectionPreset current_preset{DetectionPreset::BALANCED};
    PacingProfile current_profile{PacingProfile::AUTO_ADAPTIVE};
    PacingProfile previous_preset{PacingProfile::AUTO_ADAPTIVE};
    double custom_spike_mult{2.0};
    double custom_min_delta{4.0};
    uint8_t custom_judder_min_alt{5};
    ReportSeverity min_report_severity{ReportSeverity::WARNING};
    double judder_swing_ratio{0.50};
    uint8_t dwm_min_missed_vblanks{2};
    uint8_t kernel_frame_stall_min_missed_vblanks{2};
    uint32_t osd_duration_ms{3500};
    uint32_t target_pid{0};
    DisplayRefreshInfo detected_display{};
    bool smi_threshold_manual{false};
    bool smi_edited_by_user{false};
    bool defaults_reset{false};
    // Set to true around any programmatic edit-control update (e.g. SetWindowTextW) to prevent spurious manual-flag commitment
    bool suppress_change_notification{false};

    // Synchronized Hit-Testing Rectangles for Master Banner & Checkbox Labels
    RECT rc_lbl_adv{};
    RECT rc_lbl_snd{};
    RECT rc_lbl_rd{};
    RECT rc_lbl_aud{};
    RECT rc_lbl_auto_save{};
    RECT rc_lbl_osd{};
    RECT rc_lbl_judder{};
    RECT rc_lbl_transition_salience{};
    RECT rc_lbl_prewarm{};
};

static LRESULT CALLBACK SettingsHotkeySubclassProc(HWND hwnd, UINT uMsg, WPARAM wParam, LPARAM lParam, UINT_PTR uIdSubclass, DWORD_PTR dwRefData) {
    auto* state = reinterpret_cast<SettingsDialogState*>(dwRefData);
    switch (uMsg) {
        case WM_NCDESTROY:
            RemovePropW(hwnd, L"OnCard");
            RemovePropW(hwnd, L"OnHeader");
            RemoveWindowSubclass(hwnd, SettingsHotkeySubclassProc, uIdSubclass);
            break;

        case WM_SETFONT:
        case WM_SIZE: {
            LRESULT res = DefSubclassProc(hwnd, uMsg, wParam, lParam);
            HFONT hFont = (uMsg == WM_SETFONT) ? reinterpret_cast<HFONT>(wParam) : nullptr;
            apply_edit_centered_padding(hwnd, hFont);
            return res;
        }

        case WM_NCHITTEST:
            return HTCLIENT;

        case WM_SETCURSOR: {
            SetCursor(LoadCursor(NULL, IDC_ARROW));
            return TRUE;
        }

        case WM_SETFOCUS: {
            LRESULT res = DefSubclassProc(hwnd, uMsg, wParam, lParam);
            if (state) {
                state->original_hotkey_vk = state->hotkey_vk;
                state->original_hotkey_mods = state->hotkey_mods;
            }
            SetWindowTextW(hwnd, L"Ctrl/Alt + ...");
            apply_edit_centered_padding(hwnd);
            SendMessageW(hwnd, EM_SETSEL, static_cast<WPARAM>(-1), 0);
            HideCaret(hwnd);
            InvalidateRect(hwnd, NULL, TRUE);
            return res;
        }

        case WM_KILLFOCUS: {
            LRESULT res = DefSubclassProc(hwnd, uMsg, wParam, lParam);
            if (state) {
                std::wstring hk_str = format_hotkey_display(state->hotkey_mods, state->hotkey_vk);
                SetWindowTextW(hwnd, hk_str.c_str());
                apply_edit_centered_padding(hwnd);
            }
            SendMessageW(hwnd, EM_SETSEL, static_cast<WPARAM>(-1), 0);
            HideCaret(hwnd);
            InvalidateRect(hwnd, NULL, TRUE);
            return res;
        }

        case WM_LBUTTONDOWN:
        case WM_LBUTTONDBLCLK:
        case WM_RBUTTONDOWN: {
            SetFocus(hwnd);
            HideCaret(hwnd);
            return 0;
        }

        case WM_NCCALCSIZE: {
            if (wParam) {
                return calc_edit_nc_size(hwnd, wParam, lParam);
            }
            break;
        }

        case WM_NCPAINT: {
            paint_edit_nc_frame(hwnd);
            return 0;
        }

        case WM_ERASEBKGND: {
            HDC hdc = reinterpret_cast<HDC>(wParam);
            RECT rc;
            GetClientRect(hwnd, &rc);
            FillRect(hdc, &rc, g_theme.br_input);
            return 1;
        }

        case WM_PAINT: {
            LRESULT res = DefSubclassProc(hwnd, uMsg, wParam, lParam);
            HideCaret(hwnd);
            paint_edit_border(hwnd);
            return res;
        }

        case WM_GETDLGCODE:
            return DLGC_WANTALLKEYS;

        case WM_CHAR:
        case WM_UNICHAR:
        case WM_SYSCHAR:
            return 0; // Block raw typing

        case WM_KEYDOWN:
        case WM_SYSKEYDOWN: {
            if (wParam == VK_ESCAPE) {
                if (state) {
                    state->hotkey_vk = state->original_hotkey_vk;
                    state->hotkey_mods = state->original_hotkey_mods;
                    std::wstring hk_str = format_hotkey_display(state->hotkey_mods, state->hotkey_vk);
                    SetWindowTextW(hwnd, hk_str.c_str());
                    apply_edit_centered_padding(hwnd);
                }
                SetFocus(GetParent(hwnd));
                return 0;
            }

            if (wParam == VK_CONTROL || wParam == VK_LCONTROL || wParam == VK_RCONTROL) {
                SetWindowTextW(hwnd, L"Ctrl + ...");
                apply_edit_centered_padding(hwnd);
                return 0;
            }
            if (wParam == VK_MENU || wParam == VK_LMENU || wParam == VK_RMENU) {
                SetWindowTextW(hwnd, L"Alt + ...");
                apply_edit_centered_padding(hwnd);
                return 0;
            }
            if (wParam == VK_SHIFT || wParam == VK_LSHIFT || wParam == VK_RSHIFT) {
                SetWindowTextW(hwnd, L"Shift + ...");
                apply_edit_centered_padding(hwnd);
                return 0;
            }

            // Note: Ctrl and Alt (along with standalone function/navigation keys) are the only
            // modifier hotkeys supported by design to ensure reliable global registration and prevent
            // conflicts with Windows shell shortcuts or accidental game interruption.
            UINT vk = static_cast<UINT>(wParam);
            bool ctrl_down  = ((GetKeyState(VK_CONTROL) & 0x8000) != 0) || ((GetKeyState(VK_LCONTROL) & 0x8000) != 0) || ((GetKeyState(VK_RCONTROL) & 0x8000) != 0);
            bool alt_down   = ((GetKeyState(VK_MENU) & 0x8000) != 0) || ((GetKeyState(VK_LMENU) & 0x8000) != 0) || ((GetKeyState(VK_RMENU) & 0x8000) != 0) || ((lParam & (1 << 29)) != 0);
            bool shift_down = ((GetKeyState(VK_SHIFT) & 0x8000) != 0) || ((GetKeyState(VK_LSHIFT) & 0x8000) != 0) || ((GetKeyState(VK_RSHIFT) & 0x8000) != 0);

            bool is_f_key = (vk >= VK_F1 && vk <= VK_F24) || vk == VK_PAUSE || vk == VK_SCROLL || vk == VK_INSERT;

            if ((vk == VK_F1 || vk == VK_F5 || vk == VK_F10) && !ctrl_down && !alt_down && !shift_down) {
                SetWindowTextW(hwnd, L"Ctrl/Alt + [Key]");
                apply_edit_centered_padding(hwnd);
                return 0;
            }

            if (!ctrl_down && !alt_down && !is_f_key) {
                SetWindowTextW(hwnd, L"Ctrl/Alt + [Key]");
                apply_edit_centered_padding(hwnd);
                return 0;
            }

            UINT fsModifiers = MOD_NOREPEAT;
            if (ctrl_down)  fsModifiers |= MOD_CONTROL;
            if (shift_down) fsModifiers |= MOD_SHIFT;
            if (alt_down)   fsModifiers |= MOD_ALT;

            if (state) {
                state->hotkey_vk = vk;
                state->hotkey_mods = fsModifiers;
                std::wstring hk_str = format_hotkey_display(state->hotkey_mods, state->hotkey_vk);
                SetWindowTextW(hwnd, hk_str.c_str());
                apply_edit_centered_padding(hwnd);
            }

            SetFocus(GetParent(hwnd));
            return 0;
        }
    }
    return DefSubclassProc(hwnd, uMsg, wParam, lParam);
}

static void update_settings_dependencies(SettingsDialogState* state) {
    if (!state) return;
    bool auto_save_enabled = (SendMessageW(state->h_chk_auto_save, BM_GETCHECK, 0, 0) == BST_CHECKED);
    EnableWindow(state->h_combo_auto_save_mode, auto_save_enabled ? TRUE : FALSE);
    EnableWindow(state->h_edit_auto_save, auto_save_enabled ? TRUE : FALSE);
    EnableWindow(state->h_btn_browse_auto_save, auto_save_enabled ? TRUE : FALSE);
    if (state->h_content) {
        InvalidateRect(state->h_content, nullptr, FALSE);
    }

    bool osd_enabled = (SendMessageW(state->h_chk_osd, BM_GETCHECK, 0, 0) == BST_CHECKED);
    EnableWindow(state->h_combo_osd_pos, osd_enabled ? TRUE : FALSE);
    EnableWindow(state->h_combo_osd_severity, osd_enabled ? TRUE : FALSE);

    HWND SettingsDialogState::* const advanced_controls[] = {
        &SettingsDialogState::h_combo_tier,
        &SettingsDialogState::h_edit_pre_win,
        &SettingsDialogState::h_edit_post_win,
        &SettingsDialogState::h_edit_cooldown,
        &SettingsDialogState::h_combo_buffer,
        &SettingsDialogState::h_edit_dpc,
        &SettingsDialogState::h_edit_isr,
        &SettingsDialogState::h_edit_disk,
        &SettingsDialogState::h_edit_cswitch,
        &SettingsDialogState::h_edit_smi,
        &SettingsDialogState::h_edit_mem_alloc,
        &SettingsDialogState::h_edit_mem_trim,
        &SettingsDialogState::h_edit_mem_phys,
        &SettingsDialogState::h_edit_d3d12_pso,
        &SettingsDialogState::h_edit_vram_demoted,
        &SettingsDialogState::h_combo_trig_mode,
        &SettingsDialogState::h_edit_target_fps,
        &SettingsDialogState::h_chk_judder,
    };
    const BOOL enable_adv = state->advanced_unlocked ? TRUE : FALSE;
    for (auto m : advanced_controls) {
        HWND h = state->*m;
        if (h) {
            EnableWindow(h, enable_adv);
            InvalidateRect(h, NULL, TRUE);
        }
    }

    int tm_sel = static_cast<int>(SendMessageW(state->h_combo_trig_mode, CB_GETCURSEL, 0, 0));
    FrameTriggerMode mode = (tm_sel == 1) ? FrameTriggerMode::DYNAMIC_ONLY : ((tm_sel == 2) ? FrameTriggerMode::STATIC_ONLY : FrameTriggerMode::HYBRID);

    bool enable_profile = (mode != FrameTriggerMode::STATIC_ONLY);
    EnableWindow(state->h_combo_pacing_profile, enable_profile);

    bool enable_spike_edits = (state->advanced_unlocked && state->current_profile == PacingProfile::CUSTOM && mode != FrameTriggerMode::STATIC_ONLY);
    EnableWindow(state->h_edit_spike_mult, enable_spike_edits);
    EnableWindow(state->h_edit_min_delta, enable_spike_edits);

    bool enable_judder_alt = (state->advanced_unlocked && state->current_preset == DetectionPreset::CUSTOM && (SendMessageW(state->h_chk_judder, BM_GETCHECK, 0, 0) == BST_CHECKED));
    EnableWindow(state->h_edit_judder_min_alt, enable_judder_alt);

    if (mode == FrameTriggerMode::STATIC_ONLY) {
        SetWindowTextW(state->h_lbl_profile_hint, i18n::tr(i18n::StrId::SettingsHintStaticNa).data());
    } else if (state->current_profile == PacingProfile::CUSTOM) {
        if (!state->advanced_unlocked) {
            SetWindowTextW(state->h_lbl_profile_hint, i18n::tr(i18n::StrId::SettingsHintCustomLocked).data());
        } else {
            SetWindowTextW(state->h_lbl_profile_hint, L"");
        }
    } else {
        if (state->advanced_unlocked) {
            SetWindowTextW(state->h_lbl_profile_hint, i18n::tr(i18n::StrId::SettingsHintPresetLocked).data());
        } else {
            SetWindowTextW(state->h_lbl_profile_hint, L"");
        }
    }

    InvalidateRect(state->h_combo_pacing_profile, NULL, TRUE);
    InvalidateRect(state->h_edit_spike_mult, NULL, TRUE);
    InvalidateRect(state->h_edit_min_delta, NULL, TRUE);
    InvalidateRect(state->h_edit_judder_min_alt, NULL, TRUE);
    InvalidateRect(state->h_lbl_profile_hint, NULL, TRUE);
}

static void toggle_advanced_settings(HWND hwnd, SettingsDialogState* state) {
    if (!state) return;
    if (!state->advanced_unlocked) {
        int res = show_centered_message_box(hwnd,
            i18n::tr(i18n::StrId::SettingsSafeguardUnlockBody).data(),
            i18n::tr(i18n::StrId::SettingsSafeguardTitle).data(),
            MB_YESNO | MB_ICONWARNING | MB_DEFBUTTON2);
        if (!IsWindow(hwnd)) return;
        state = reinterpret_cast<SettingsDialogState*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
        if (!state) return;
        if (res == IDYES) {
            state->advanced_unlocked = true;
            SendMessageW(state->h_chk_advanced, BM_SETCHECK, BST_CHECKED, 0);
        } else {
            state->advanced_unlocked = false;
            SendMessageW(state->h_chk_advanced, BM_SETCHECK, BST_UNCHECKED, 0);
        }
    } else {
        state->advanced_unlocked = false;
        SendMessageW(state->h_chk_advanced, BM_SETCHECK, BST_UNCHECKED, 0);
    }
    update_settings_dependencies(state);
    RedrawWindow(hwnd, NULL, NULL, RDW_INVALIDATE | RDW_ERASE | RDW_ALLCHILDREN | RDW_UPDATENOW);
}

struct SettingsLayout {
    UINT dpi{96};
    int width{0};
    int height{0};
    double v_scale{1.0};
    int margin{0};
    int gap{0};
    int col_w{0};
    int ctrl_h{0};

    int c1_x{0}, c1_y{0}, c1_w{0}, c1_h{0};
    int c2_x{0}, c2_y{0}, c2_w{0}, c2_h{0};
    int c3_x{0}, c3_y{0}, c3_w{0}, c3_h{0};
    int c4_x{0}, c4_y{0}, c4_w{0}, c4_h{0};

    int r1_y{0}, r2_y{0}, r3_y{0}, r4_y{0}, r5_y{0}, r6_y{0}, r7_osd_y{0}, r8_osd_sev_y{0};
    int r10_y{0}, r11_y{0}, r11_prewarm_y{0}, r12_y{0}, r13_y{0}, r14_y{0};
    int p0_y{0}, p1_y{0}, p2_y{0}, p3_y{0}, p4_y{0}, p5_hint_y{0}, p6_jud_y{0}, p7_sal_y{0};
    int sm_edit_x{0}, md_edit_x{0}, j_edit_x{0}, th_pacing_w{0};
    int k1_y{0}, k2_y{0}, k3_y{0}, k4_y{0}, k5_y{0};
    int col1_edit_x{0}, col2_edit_x{0}, th_edit_w{0};
    int f_y{0}, f_h{0};
    int content_h{0};
    int viewport_h{0};

    [[nodiscard]] int scale_y(int y) const {
        return static_cast<int>(scale_px(y, dpi) * v_scale + 0.5);
    }
};

static SettingsLayout compute_settings_layout(HWND hwnd, UINT dpi, int content_w = 0) {
    RECT client_rc{};
    GetClientRect(hwnd, &client_rc);

    SettingsLayout L;
    L.dpi = (dpi > 0) ? dpi : 96;
    L.width = client_rc.right;
    L.height = client_rc.bottom;

    const int target_h = scale_px(620, L.dpi);
    if (L.height < target_h) {
        L.v_scale = (std::max)(0.85, static_cast<double>(L.height) / static_cast<double>(target_h));
    }

    L.margin = scale_px(16, L.dpi);
    L.gap = scale_px(14, L.dpi);
    const int inner_w = (content_w > 0) ? content_w : L.width;
    L.col_w = (inner_w - L.margin * 2 - L.gap) / 2;
    L.ctrl_h = (std::max)(scale_px(18, L.dpi), L.scale_y(24));

    const int c_left_x = L.margin;
    const int c_right_x = c_left_x + L.col_w + L.gap;

    // Card 1: General Preferences (Left Top)
    L.c1_x = c_left_x;
    L.c1_y = L.scale_y(16);
    L.c1_w = L.col_w;
    L.c1_h = L.scale_y(260);
    L.r1_y = L.c1_y + L.scale_y(30);
    L.r2_y = L.c1_y + L.scale_y(58);
    L.r3_y = L.c1_y + L.scale_y(86);
    L.r4_y = L.c1_y + L.scale_y(114);
    L.r5_y = L.c1_y + L.scale_y(142);
    L.r6_y = L.c1_y + L.scale_y(170);
    L.r7_osd_y = L.c1_y + L.scale_y(198);
    L.r8_osd_sev_y = L.c1_y + L.scale_y(226);

    // Card 3: Advanced Engine & Buffer Tuning (Right Top)
    L.c3_x = c_right_x;
    L.c3_y = L.scale_y(16);
    L.c3_w = L.col_w;
    L.c3_h = L.scale_y(260);
    L.r10_y = L.c3_y + L.scale_y(30);
    L.r11_y = L.c3_y + L.scale_y(58);
    L.r11_prewarm_y = L.c3_y + L.scale_y(86);
    L.r12_y = L.c3_y + L.scale_y(140);
    L.r13_y = L.c3_y + L.scale_y(168);
    L.r14_y = L.c3_y + L.scale_y(196);

    // Card 2: Frame Pacing & Judder Triggers (Left Bottom)
    L.c2_x = c_left_x;
    L.c2_y = L.scale_y(290);
    L.c2_w = L.col_w;
    L.c2_h = L.scale_y(260);
    L.p0_y = L.c2_y + L.scale_y(30);
    L.p1_y = L.c2_y + L.scale_y(58);
    L.p2_y = L.c2_y + L.scale_y(86);
    L.p3_y = L.c2_y + L.scale_y(114);
    L.p4_y = L.c2_y + L.scale_y(142);
    L.p5_hint_y = L.c2_y + L.scale_y(170);
    L.p6_jud_y = L.c2_y + L.scale_y(194);
    L.p7_sal_y = L.c2_y + L.scale_y(222);
    L.sm_edit_x = L.c2_x + scale_px(134, L.dpi);
    L.md_edit_x = L.c2_x + scale_px(354, L.dpi);
    L.j_edit_x = L.c2_x + scale_px(354, L.dpi);
    L.th_pacing_w = scale_px(48, L.dpi);

    // Card 4: Kernel & System Anomaly Thresholds (Right Bottom)
    L.c4_x = c_right_x;
    L.c4_y = L.scale_y(290);
    L.c4_w = L.col_w;
    L.c4_h = L.scale_y(260);
    L.k1_y = L.c4_y + L.scale_y(58);
    L.k2_y = L.c4_y + L.scale_y(90);
    L.k3_y = L.c4_y + L.scale_y(122);
    L.k4_y = L.c4_y + L.scale_y(154);
    L.k5_y = L.c4_y + L.scale_y(186);
    L.col1_edit_x = L.c4_x + scale_px(134, L.dpi);
    L.col2_edit_x = L.c4_x + scale_px(354, L.dpi);
    L.th_edit_w = scale_px(48, L.dpi);

    // Footer (pinned to bottom of outer dialog client area)
    L.f_h = (std::max)(scale_px(28, L.dpi), L.scale_y(34));
    const int footer_pad = (std::max)(scale_px(8, L.dpi), L.scale_y(16));
    L.f_y = (std::max)(0, L.height - L.f_h - footer_pad);
    L.viewport_h = (std::max)(scale_px(60, L.dpi), L.f_y - (std::max)(scale_px(4, L.dpi), L.scale_y(6)));
    L.content_h = L.c2_y + L.c2_h + L.scale_y(4);

    return L;
}

static void layout_settings_controls(HWND hwnd, SettingsDialogState* state) {
    if (!state) return;
    const UINT dpi = state->dpi;

    SettingsLayout L = compute_settings_layout(hwnd, dpi);
    if (state->h_content) {
        MoveWindow(state->h_content, 0, 0, L.width, L.viewport_h, FALSE);

        state->max_scroll_y = (std::max)(0, L.content_h - L.viewport_h);
        state->scroll_y = std::clamp(state->scroll_y, 0, state->max_scroll_y);

        SCROLLINFO si{};
        si.cbSize = sizeof(si);
        si.fMask = SIF_RANGE | SIF_PAGE | SIF_POS;
        si.nMin = 0;
        si.nMax = (std::max)(0, L.content_h - 1);
        si.nPage = static_cast<UINT>(L.viewport_h);
        si.nPos = state->scroll_y;
        SetScrollInfo(state->h_content, SB_VERT, &si, TRUE);
        ShowScrollBar(state->h_content, SB_VERT, (state->max_scroll_y > 0) ? TRUE : FALSE);

        RECT content_rc{};
        GetClientRect(state->h_content, &content_rc);
        L = compute_settings_layout(hwnd, dpi, content_rc.right);
    }
    const int sy = state->scroll_y;

    HDC hdc = GetDC(hwnd);
    HFONT f_bold = state->font_ui_bold ? state->font_ui_bold : g_font_ui_bold;
    HFONT old_font = (HFONT)SelectObject(hdc, f_bold);

    const std::wstring_view txt_snd = i18n::tr(i18n::StrId::SettingsChkSoundCues);
    const std::wstring_view txt_rd = i18n::tr(i18n::StrId::SettingsChkRedactPii);
    const std::wstring_view txt_aud = i18n::tr(i18n::StrId::SettingsChkAudioGlitch);
    const std::wstring_view txt_as = i18n::tr(i18n::StrId::SettingsChkAutoSave);
    const std::wstring_view txt_osd = i18n::tr(i18n::StrId::SettingsChkOsdToast);
    const std::wstring_view txt_adv = i18n::tr(i18n::StrId::SettingsUnlockAdvanced);
    const std::wstring_view txt_jud = i18n::tr(i18n::StrId::SettingsChkJudder);
    const std::wstring_view txt_sal = i18n::tr(i18n::StrId::SettingsChkSuppressTrans);
    const std::wstring_view txt_prewarm = i18n::tr(i18n::StrId::SettingsPrewarmEtw);

    SIZE sz_snd{}, sz_rd{}, sz_aud{}, sz_as{}, sz_osd{}, sz_adv{}, sz_jud{}, sz_sal{}, sz_prewarm{};
    GetTextExtentPoint32W(hdc, txt_snd.data(), static_cast<int>(txt_snd.size()), &sz_snd);
    GetTextExtentPoint32W(hdc, txt_rd.data(), static_cast<int>(txt_rd.size()), &sz_rd);
    GetTextExtentPoint32W(hdc, txt_aud.data(), static_cast<int>(txt_aud.size()), &sz_aud);
    GetTextExtentPoint32W(hdc, txt_as.data(), static_cast<int>(txt_as.size()), &sz_as);
    GetTextExtentPoint32W(hdc, txt_osd.data(), static_cast<int>(txt_osd.size()), &sz_osd);
    GetTextExtentPoint32W(hdc, txt_adv.data(), static_cast<int>(txt_adv.size()), &sz_adv);
    GetTextExtentPoint32W(hdc, txt_jud.data(), static_cast<int>(txt_jud.size()), &sz_jud);
    GetTextExtentPoint32W(hdc, txt_sal.data(), static_cast<int>(txt_sal.size()), &sz_sal);
    GetTextExtentPoint32W(hdc, txt_prewarm.data(), static_cast<int>(txt_prewarm.size()), &sz_prewarm);

    SelectObject(hdc, old_font);
    ReleaseDC(hwnd, hdc);

    // ==========================================
    // LEFT COLUMN: Card 1 (General Preferences)
    // ==========================================
    MoveWindow(state->h_hotkey_edit, L.c1_x + scale_px(140, dpi), L.r1_y - sy, scale_px(92, dpi), L.ctrl_h, TRUE);
    apply_edit_centered_padding(state->h_hotkey_edit);
    MoveWindow(state->h_combo_ui_scale, L.c1_x + scale_px(300, dpi), L.r1_y - sy + scale_px(1, dpi), L.c1_w - scale_px(314, dpi), scale_px(150, dpi), TRUE);

    MoveWindow(state->h_chk_sound, L.c1_x + scale_px(14, dpi), L.r2_y - sy + (L.ctrl_h - scale_px(18, dpi)) / 2, scale_px(18, dpi), scale_px(18, dpi), TRUE);
    state->rc_lbl_snd = { L.c1_x + scale_px(32, dpi), L.r2_y, (std::min<int>)(L.c1_x + scale_px(32, dpi) + static_cast<int>(sz_snd.cx) + scale_px(6, dpi), L.c1_x + scale_px(214, dpi)), L.r2_y + L.ctrl_h };
    MoveWindow(state->h_combo_language, L.c1_x + scale_px(300, dpi), L.r2_y - sy + scale_px(1, dpi), L.c1_w - scale_px(314, dpi), scale_px(150, dpi), TRUE);

    MoveWindow(state->h_chk_redact, L.c1_x + scale_px(14, dpi), L.r3_y - sy + (L.ctrl_h - scale_px(18, dpi)) / 2, scale_px(18, dpi), scale_px(18, dpi), TRUE);
    state->rc_lbl_rd = { L.c1_x + scale_px(32, dpi), L.r3_y, (std::min<int>)(L.c1_x + scale_px(32, dpi) + static_cast<int>(sz_rd.cx) + scale_px(6, dpi), L.c1_x + L.c1_w - scale_px(14, dpi)), L.r3_y + L.ctrl_h };

    MoveWindow(state->h_chk_audio, L.c1_x + scale_px(14, dpi), L.r4_y - sy + (L.ctrl_h - scale_px(18, dpi)) / 2, scale_px(18, dpi), scale_px(18, dpi), TRUE);
    state->rc_lbl_aud = { L.c1_x + scale_px(32, dpi), L.r4_y, (std::min<int>)(L.c1_x + scale_px(32, dpi) + static_cast<int>(sz_aud.cx) + scale_px(6, dpi), L.c1_x + L.c1_w - scale_px(14, dpi)), L.r4_y + L.ctrl_h };

    MoveWindow(state->h_chk_auto_save, L.c1_x + scale_px(14, dpi), L.r5_y - sy + (L.ctrl_h - scale_px(18, dpi)) / 2, scale_px(18, dpi), scale_px(18, dpi), TRUE);
    state->rc_lbl_auto_save = { L.c1_x + scale_px(32, dpi), L.r5_y, L.c1_x + scale_px(190, dpi), L.r5_y + L.ctrl_h };
    MoveWindow(state->h_combo_auto_save_mode, L.c1_x + scale_px(252, dpi), L.r5_y - sy + scale_px(1, dpi), L.c1_w - scale_px(266, dpi), scale_px(150, dpi), TRUE);

    int browse_w = scale_px(66, dpi);
    int edit_as_x = L.c1_x + scale_px(140, dpi);
    int edit_as_w = (L.c1_x + L.c1_w - scale_px(14, dpi) - browse_w - scale_px(8, dpi)) - edit_as_x;
    MoveWindow(state->h_edit_auto_save, edit_as_x, L.r6_y - sy, edit_as_w, L.ctrl_h, TRUE);
    RECT rc_as = { scale_px(4, dpi), scale_px(3, dpi), edit_as_w - scale_px(4, dpi), L.ctrl_h };
    SendMessageW(state->h_edit_auto_save, EM_SETRECTNP, 0, (LPARAM)&rc_as);
    SendMessageW(state->h_edit_auto_save, EM_SETCUEBANNER, (WPARAM)FALSE, (LPARAM)L"Default: %LOCALAPPDATA%\\Stuttometer\\Reports");
    MoveWindow(state->h_btn_browse_auto_save, edit_as_x + edit_as_w + scale_px(8, dpi), L.r6_y - sy, browse_w, L.ctrl_h, TRUE);

    MoveWindow(state->h_chk_osd, L.c1_x + scale_px(14, dpi), L.r7_osd_y - sy + (L.ctrl_h - scale_px(18, dpi)) / 2, scale_px(18, dpi), scale_px(18, dpi), TRUE);
    state->rc_lbl_osd = { L.c1_x + scale_px(32, dpi), L.r7_osd_y, (std::min<int>)(L.c1_x + scale_px(32, dpi) + static_cast<int>(sz_osd.cx) + scale_px(6, dpi), L.c1_x + L.c1_w - scale_px(14, dpi)), L.r7_osd_y + L.ctrl_h };
    MoveWindow(state->h_combo_osd_pos, L.c1_x + scale_px(94, dpi), L.r8_osd_sev_y - sy + scale_px(1, dpi), scale_px(114, dpi), scale_px(150, dpi), TRUE);
    MoveWindow(state->h_combo_osd_severity, L.c1_x + scale_px(276, dpi), L.r8_osd_sev_y - sy + scale_px(1, dpi), L.c1_w - scale_px(290, dpi), scale_px(150, dpi), TRUE);

    // ==========================================
    // RIGHT COLUMN: Card 3 (Advanced Engine & Buffer Tuning)
    // ==========================================
    MoveWindow(state->h_combo_tier, L.c3_x + scale_px(140, dpi), L.r10_y - sy + scale_px(1, dpi), L.c3_w - scale_px(154, dpi), scale_px(200, dpi), TRUE);
    MoveWindow(state->h_combo_buffer, L.c3_x + scale_px(140, dpi), L.r11_y - sy + scale_px(1, dpi), L.c3_w - scale_px(154, dpi), scale_px(200, dpi), TRUE);
    MoveWindow(state->h_chk_prewarm, L.c3_x + scale_px(14, dpi), L.r11_prewarm_y - sy + (L.ctrl_h - scale_px(18, dpi)) / 2, scale_px(18, dpi), scale_px(18, dpi), TRUE);
    state->rc_lbl_prewarm = { L.c3_x + scale_px(32, dpi), L.r11_prewarm_y, (std::min<int>)(L.c3_x + scale_px(32, dpi) + static_cast<int>(sz_prewarm.cx) + scale_px(6, dpi), L.c3_x + L.c3_w - scale_px(14, dpi)), L.r11_prewarm_y + L.ctrl_h };
    MoveWindow(state->h_edit_pre_win, L.c3_x + scale_px(140, dpi), L.r12_y - sy + scale_px(1, dpi), scale_px(48, dpi), L.ctrl_h, TRUE);
    MoveWindow(state->h_edit_post_win, L.c3_x + scale_px(140, dpi), L.r13_y - sy + scale_px(1, dpi), scale_px(48, dpi), L.ctrl_h, TRUE);
    MoveWindow(state->h_edit_cooldown, L.c3_x + scale_px(140, dpi), L.r14_y - sy + scale_px(1, dpi), scale_px(48, dpi), L.ctrl_h, TRUE);

    // ==========================================
    // LEFT COLUMN: Card 2 (Frame Pacing & Judder Triggers)
    // ==========================================
    MoveWindow(state->h_combo_preset, L.c2_x + scale_px(134, dpi), L.p0_y - sy + scale_px(1, dpi), L.c2_w - scale_px(148, dpi), scale_px(150, dpi), TRUE);
    MoveWindow(state->h_combo_trig_mode, L.c2_x + scale_px(134, dpi), L.p1_y - sy + scale_px(1, dpi), L.c2_w - scale_px(148, dpi), scale_px(150, dpi), TRUE);
    MoveWindow(state->h_combo_pacing_profile, L.c2_x + scale_px(134, dpi), L.p2_y - sy + scale_px(1, dpi), L.c2_w - scale_px(148, dpi), scale_px(150, dpi), TRUE);
    MoveWindow(state->h_edit_target_fps, L.c2_x + scale_px(134, dpi), L.p3_y - sy + scale_px(1, dpi), scale_px(48, dpi), L.ctrl_h, TRUE);
    MoveWindow(state->h_edit_spike_mult, L.sm_edit_x, L.p4_y - sy + scale_px(1, dpi), L.th_pacing_w, L.ctrl_h, TRUE);
    MoveWindow(state->h_edit_min_delta, L.md_edit_x, L.p4_y - sy + scale_px(1, dpi), L.th_pacing_w, L.ctrl_h, TRUE);
    MoveWindow(state->h_lbl_profile_hint, L.c2_x + scale_px(14, dpi), L.p5_hint_y - sy, L.c2_w - scale_px(28, dpi), L.scale_y(18), TRUE);

    MoveWindow(state->h_chk_judder, L.c2_x + scale_px(14, dpi), L.p6_jud_y - sy + (L.ctrl_h - scale_px(18, dpi)) / 2, scale_px(18, dpi), scale_px(18, dpi), TRUE);
    state->rc_lbl_judder = { L.c2_x + scale_px(32, dpi), L.p6_jud_y, (std::min<int>)(L.c2_x + scale_px(32, dpi) + static_cast<int>(sz_jud.cx) + scale_px(6, dpi), L.c2_x + scale_px(230, dpi)), L.p6_jud_y + L.ctrl_h };
    MoveWindow(state->h_edit_judder_min_alt, L.j_edit_x, L.p6_jud_y - sy + scale_px(1, dpi), L.th_pacing_w, L.ctrl_h, TRUE);

    MoveWindow(state->h_chk_transition_salience, L.c2_x + scale_px(14, dpi), L.p7_sal_y - sy + (L.ctrl_h - scale_px(18, dpi)) / 2, scale_px(18, dpi), scale_px(18, dpi), TRUE);
    state->rc_lbl_transition_salience = { L.c2_x + scale_px(32, dpi), L.p7_sal_y, (std::min<int>)(L.c2_x + scale_px(32, dpi) + static_cast<int>(sz_sal.cx) + scale_px(6, dpi), L.c2_x + L.c2_w - scale_px(14, dpi)), L.p7_sal_y + L.ctrl_h };

    // ==========================================
    // RIGHT COLUMN: Card 4 (Kernel & System Anomaly Thresholds)
    // ==========================================
    // Left Sub-Column (CPU & GPU Pipeline)
    MoveWindow(state->h_edit_dpc, L.col1_edit_x, L.k1_y - sy + scale_px(1, dpi), L.th_edit_w, L.ctrl_h, TRUE);
    MoveWindow(state->h_edit_isr, L.col1_edit_x, L.k2_y - sy + scale_px(1, dpi), L.th_edit_w, L.ctrl_h, TRUE);
    MoveWindow(state->h_edit_cswitch, L.col1_edit_x, L.k3_y - sy + scale_px(1, dpi), L.th_edit_w, L.ctrl_h, TRUE);
    MoveWindow(state->h_edit_smi, L.col1_edit_x, L.k4_y - sy + scale_px(1, dpi), L.th_edit_w, L.ctrl_h, TRUE);
    MoveWindow(state->h_edit_d3d12_pso, L.col1_edit_x, L.k5_y - sy + scale_px(1, dpi), L.th_edit_w, L.ctrl_h, TRUE);

    // Right Sub-Column (Memory & Storage)
    MoveWindow(state->h_edit_disk, L.col2_edit_x, L.k1_y - sy + scale_px(1, dpi), L.th_edit_w, L.ctrl_h, TRUE);
    MoveWindow(state->h_edit_mem_alloc, L.col2_edit_x, L.k2_y - sy + scale_px(1, dpi), L.th_edit_w, L.ctrl_h, TRUE);
    MoveWindow(state->h_edit_mem_trim, L.col2_edit_x, L.k3_y - sy + scale_px(1, dpi), L.th_edit_w, L.ctrl_h, TRUE);
    MoveWindow(state->h_edit_mem_phys, L.col2_edit_x, L.k4_y - sy + scale_px(1, dpi), L.th_edit_w, L.ctrl_h, TRUE);
    MoveWindow(state->h_edit_vram_demoted, L.col2_edit_x, L.k5_y - sy + scale_px(1, dpi), L.th_edit_w, L.ctrl_h, TRUE);

    // ==========================================
    // FOOTER
    // ==========================================
    MoveWindow(state->h_btn_reset, L.margin, L.f_y, scale_px(130, dpi), L.f_h, TRUE);

    int chk_adv_x = L.margin + scale_px(130, dpi) + scale_px(20, dpi);
    MoveWindow(state->h_chk_advanced, chk_adv_x, L.f_y + (L.f_h - scale_px(18, dpi)) / 2, scale_px(18, dpi), scale_px(18, dpi), TRUE);
    state->rc_lbl_adv = { chk_adv_x + scale_px(20, dpi), L.f_y, chk_adv_x + scale_px(20, dpi) + static_cast<int>(sz_adv.cx) + scale_px(8, dpi), L.f_y + L.f_h };

    int save_w = scale_px(100, dpi);
    int cancel_w = scale_px(100, dpi);
    int btn_gap = scale_px(10, dpi);
    int save_x = L.width - L.margin - save_w;
    int cancel_x = save_x - btn_gap - cancel_w;
    MoveWindow(state->h_btn_cancel, cancel_x, L.f_y, cancel_w, L.f_h, TRUE);
    MoveWindow(state->h_btn_save, save_x, L.f_y, save_w, L.f_h, TRUE);
}

static constexpr int profile_to_combo_index(PacingProfile p) noexcept {
    switch (p) {
        case PacingProfile::HIGH_REFRESH:  return 1;
        case PacingProfile::CONSERVATIVE:  return 2;
        case PacingProfile::CUSTOM:        return 3;
        case PacingProfile::AUTO_ADAPTIVE:
        default:                           return 0;
    }
}

static constexpr PacingProfile combo_index_to_profile(int idx) noexcept {
    switch (idx) {
        case 1:  return PacingProfile::HIGH_REFRESH;
        case 2:  return PacingProfile::CONSERVATIVE;
        case 3:  return PacingProfile::CUSTOM;
        default: return PacingProfile::AUTO_ADAPTIVE;
    }
}

static _locale_t get_cached_c_locale() noexcept {
    struct CachedCLocale {
        _locale_t loc{nullptr};
        CachedCLocale() noexcept : loc(_create_locale(LC_ALL, "C")) {}
        ~CachedCLocale() { if (loc) _free_locale(loc); }
    };
    static CachedCLocale s_c_locale;
    return s_c_locale.loc;
}

static void apply_profile_edit_texts(SettingsDialogState* state, PacingProfile profile) {
    if (!state) return;
    wchar_t sm_buf[32]{}, md_buf[32]{};
    if (profile == PacingProfile::AUTO_ADAPTIVE) {
        SetWindowTextW(state->h_edit_spike_mult, L"Auto");
        SetWindowTextW(state->h_edit_min_delta, L"Auto");
    } else if (profile == PacingProfile::HIGH_REFRESH) {
        swprintf_s(sm_buf, L"%.1f", HIGH_REFRESH_SPIKE_MULTIPLIER);
        swprintf_s(md_buf, L"%.1f", HIGH_REFRESH_MIN_DELTA_MS);
        SetWindowTextW(state->h_edit_spike_mult, sm_buf);
        SetWindowTextW(state->h_edit_min_delta, md_buf);
    } else if (profile == PacingProfile::CONSERVATIVE) {
        swprintf_s(sm_buf, L"%.1f", CONSERVATIVE_SPIKE_MULTIPLIER);
        swprintf_s(md_buf, L"%.1f", CONSERVATIVE_MIN_DELTA_MS);
        SetWindowTextW(state->h_edit_spike_mult, sm_buf);
        SetWindowTextW(state->h_edit_min_delta, md_buf);
    } else {
        swprintf_s(sm_buf, L"%.1f", state->custom_spike_mult);
        swprintf_s(md_buf, L"%.1f", state->custom_min_delta);
        SetWindowTextW(state->h_edit_spike_mult, sm_buf);
        SetWindowTextW(state->h_edit_min_delta, md_buf);
    }
}

static bool s_settings_saved = false;

static void paint_settings_cards(HDC mem_dc, const SettingsLayout& L, SettingsDialogState* state) {
    if (!state) return;
    const UINT dpi = state->dpi;
    HFONT f_ui = state->font_ui ? state->font_ui : g_font_ui;
    HFONT f_ui_bold = state->font_ui_bold ? state->font_ui_bold : g_font_ui_bold;
    HFONT f_ui_sm_bold = state->font_ui_sm_bold ? state->font_ui_sm_bold : g_font_ui_sm_bold;

    SelectObject(mem_dc, g_theme.br_card);
    SelectObject(mem_dc, g_theme.pen_card_border);
    RoundRect(mem_dc, L.c1_x, L.c1_y, L.c1_x + L.c1_w, L.c1_y + L.c1_h, scale_px(6, dpi), scale_px(6, dpi));
    RoundRect(mem_dc, L.c3_x, L.c3_y, L.c3_x + L.c3_w, L.c3_y + L.c3_h, scale_px(6, dpi), scale_px(6, dpi));
    RoundRect(mem_dc, L.c2_x, L.c2_y, L.c2_x + L.c2_w, L.c2_y + L.c2_h, scale_px(6, dpi), scale_px(6, dpi));
    RoundRect(mem_dc, L.c4_x, L.c4_y, L.c4_x + L.c4_w, L.c4_y + L.c4_h, scale_px(6, dpi), scale_px(6, dpi));

    // Section Headers (Title Case)
    SelectObject(mem_dc, f_ui_bold);
    SetTextColor(mem_dc, COLOR_TEXT_PRI);

    RECT t1 = { L.c1_x + scale_px(14, dpi), L.c1_y + L.scale_y(6), L.c1_x + L.c1_w, L.c1_y + L.scale_y(24) };
    DrawTextW(mem_dc, i18n::tr(i18n::StrId::SettingsTabGeneral).data(), -1, &t1, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);

    RECT t3 = { L.c3_x + scale_px(14, dpi), L.c3_y + L.scale_y(6), L.c3_x + L.c3_w, L.c3_y + L.scale_y(24) };
    DrawTextW(mem_dc, i18n::tr(i18n::StrId::SettingsTabAdvanced).data(), -1, &t3, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);

    RECT t2 = { L.c2_x + scale_px(14, dpi), L.c2_y + L.scale_y(6), L.c2_x + L.c2_w, L.c2_y + L.scale_y(24) };
    DrawTextW(mem_dc, i18n::tr(i18n::StrId::SettingsTabPacing).data(), -1, &t2, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);

    RECT t4 = { L.c4_x + scale_px(14, dpi), L.c4_y + L.scale_y(6), L.c4_x + L.c4_w, L.c4_y + L.scale_y(24) };
    DrawTextW(mem_dc, i18n::tr(i18n::StrId::SettingsTabDetection).data(), -1, &t4, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);

    // Card 1 Labels (General Preferences)
    SelectObject(mem_dc, f_ui_bold);
    SetTextColor(mem_dc, COLOR_TEXT_LABEL);

    RECT rc_lbl_hk = { L.c1_x + scale_px(14, dpi), L.r1_y, L.c1_x + scale_px(135, dpi), L.r1_y + L.ctrl_h };
    DrawTextW(mem_dc, i18n::tr(i18n::StrId::SettingsLblHotkey).data(), -1, &rc_lbl_hk, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX | DT_END_ELLIPSIS);
    RECT rc_lbl_scale = { L.c1_x + scale_px(236, dpi), L.r1_y, L.c1_x + scale_px(292, dpi), L.r1_y + L.ctrl_h };
    DrawTextW(mem_dc, i18n::tr(i18n::StrId::SettingsLblScale).data(), -1, &rc_lbl_scale, DT_RIGHT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX | DT_END_ELLIPSIS);
    DrawTextW(mem_dc, i18n::tr(i18n::StrId::SettingsChkSoundCues).data(), -1, &state->rc_lbl_snd, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX | DT_END_ELLIPSIS);
    RECT rc_lbl_lang = { L.c1_x + scale_px(218, dpi), L.r2_y, L.c1_x + scale_px(292, dpi), L.r2_y + L.ctrl_h };
    DrawTextW(mem_dc, i18n::tr(i18n::StrId::SettingsLanguage).data(), -1, &rc_lbl_lang, DT_RIGHT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX | DT_END_ELLIPSIS);
    DrawTextW(mem_dc, i18n::tr(i18n::StrId::SettingsChkRedactPii).data(), -1, &state->rc_lbl_rd, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX | DT_END_ELLIPSIS);
    DrawTextW(mem_dc, i18n::tr(i18n::StrId::SettingsChkAudioGlitch).data(), -1, &state->rc_lbl_aud, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX | DT_END_ELLIPSIS);
    DrawTextW(mem_dc, i18n::tr(i18n::StrId::SettingsChkAutoSave).data(), -1, &state->rc_lbl_auto_save, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX | DT_END_ELLIPSIS);
    const bool auto_save_enabled = (SendMessageW(state->h_chk_auto_save, BM_GETCHECK, 0, 0) == BST_CHECKED);
    SetTextColor(mem_dc, auto_save_enabled ? COLOR_TEXT_LABEL : COLOR_TEXT_MUTED);
    RECT rc_lbl_as_mode = { L.c1_x + scale_px(194, dpi), L.r5_y, L.c1_x + scale_px(246, dpi), L.r5_y + L.ctrl_h };
    DrawTextW(mem_dc, i18n::tr(i18n::StrId::SettingsLblFormat).data(), -1, &rc_lbl_as_mode, DT_RIGHT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX | DT_END_ELLIPSIS);
    RECT rc_lbl_as_dir = { L.c1_x + scale_px(32, dpi), L.r6_y, L.c1_x + scale_px(135, dpi), L.r6_y + L.ctrl_h };
    DrawTextW(mem_dc, i18n::tr(i18n::StrId::SettingsLblOutputFolder).data(), -1, &rc_lbl_as_dir, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX | DT_END_ELLIPSIS);
    SetTextColor(mem_dc, COLOR_TEXT_LABEL);
    DrawTextW(mem_dc, i18n::tr(i18n::StrId::SettingsChkOsdToast).data(), -1, &state->rc_lbl_osd, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX | DT_END_ELLIPSIS);

    const bool osd_enabled = (SendMessageW(state->h_chk_osd, BM_GETCHECK, 0, 0) == BST_CHECKED);
    SetTextColor(mem_dc, osd_enabled ? COLOR_TEXT_LABEL : COLOR_TEXT_MUTED);
    RECT rc_lbl_pos = { L.c1_x + scale_px(32, dpi), L.r8_osd_sev_y, L.c1_x + scale_px(90, dpi), L.r8_osd_sev_y + L.ctrl_h };
    DrawTextW(mem_dc, i18n::tr(i18n::StrId::SettingsLblPosition).data(), -1, &rc_lbl_pos, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX | DT_END_ELLIPSIS);

    RECT rc_lbl_osd_sev = { L.c1_x + scale_px(212, dpi), L.r8_osd_sev_y, L.c1_x + scale_px(270, dpi), L.r8_osd_sev_y + L.ctrl_h };
    DrawTextW(mem_dc, i18n::tr(i18n::StrId::SettingsLblOsdSeverity).data(), -1, &rc_lbl_osd_sev, DT_RIGHT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX | DT_END_ELLIPSIS);

    // Card 3 Labels (Advanced Engine & Buffer Tuning)
    COLORREF adv_lbl_color = state->advanced_unlocked ? COLOR_TEXT_LABEL : COLOR_TEXT_MUTED;
    SelectObject(mem_dc, f_ui_bold);
    SetTextColor(mem_dc, adv_lbl_color);

    RECT rc_lbl_tier = { L.c3_x + scale_px(14, dpi), L.r10_y, L.c3_x + scale_px(136, dpi), L.r10_y + L.ctrl_h };
    DrawTextW(mem_dc, i18n::tr(i18n::StrId::SettingsLblProviderTier).data(), -1, &rc_lbl_tier, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX | DT_END_ELLIPSIS);

    RECT rc_lbl_buf = { L.c3_x + scale_px(14, dpi), L.r11_y, L.c3_x + scale_px(136, dpi), L.r11_y + L.ctrl_h };
    DrawTextW(mem_dc, i18n::tr(i18n::StrId::SettingsLblBufferCapacity).data(), -1, &rc_lbl_buf, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX | DT_END_ELLIPSIS);

    SetTextColor(mem_dc, COLOR_TEXT_LABEL);
    SelectObject(mem_dc, f_ui_bold);
    DrawTextW(mem_dc, i18n::tr(i18n::StrId::SettingsPrewarmEtw).data(), -1, &state->rc_lbl_prewarm, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX | DT_END_ELLIPSIS);

    SelectObject(mem_dc, f_ui_sm_bold);
    SetTextColor(mem_dc, COLOR_TEXT_MUTED);
    RECT rc_sub_win = { L.c3_x + scale_px(14, dpi), L.c3_y + L.scale_y(118), L.c3_x + L.c3_w, L.c3_y + L.scale_y(134) };
    DrawTextW(mem_dc, i18n::tr(i18n::StrId::SettingsSubCaptureWindows).data(), -1, &rc_sub_win, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);

    SelectObject(mem_dc, f_ui_bold);
    SetTextColor(mem_dc, adv_lbl_color);

    RECT rc_lbl_pre = { L.c3_x + scale_px(14, dpi), L.r12_y, L.c3_x + scale_px(136, dpi), L.r12_y + L.ctrl_h };
    DrawTextW(mem_dc, i18n::tr(i18n::StrId::SettingsLblPreWindow).data(), -1, &rc_lbl_pre, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX | DT_END_ELLIPSIS);

    RECT rc_lbl_post = { L.c3_x + scale_px(14, dpi), L.r13_y, L.c3_x + scale_px(136, dpi), L.r13_y + L.ctrl_h };
    DrawTextW(mem_dc, i18n::tr(i18n::StrId::SettingsLblPostWindow).data(), -1, &rc_lbl_post, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX | DT_END_ELLIPSIS);

    RECT rc_lbl_cd = { L.c3_x + scale_px(14, dpi), L.r14_y, L.c3_x + scale_px(136, dpi), L.r14_y + L.ctrl_h };
    DrawTextW(mem_dc, i18n::tr(i18n::StrId::SettingsLblCooldown).data(), -1, &rc_lbl_cd, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX | DT_END_ELLIPSIS);

    SelectObject(mem_dc, f_ui);
    SetTextColor(mem_dc, COLOR_TEXT_MUTED);
    RECT rc_lbl_pre_unit = { L.c3_x + scale_px(204, dpi), L.r12_y, L.c3_x + L.c3_w - scale_px(14, dpi), L.r12_y + L.ctrl_h };
    DrawTextW(mem_dc, L"50.0 \u2013 1000.0 ms", -1, &rc_lbl_pre_unit, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX | DT_END_ELLIPSIS);

    RECT rc_lbl_post_unit = { L.c3_x + scale_px(204, dpi), L.r13_y, L.c3_x + L.c3_w - scale_px(14, dpi), L.r13_y + L.ctrl_h };
    DrawTextW(mem_dc, L"0.0 \u2013 200.0 ms", -1, &rc_lbl_post_unit, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX | DT_END_ELLIPSIS);

    RECT rc_lbl_cd_unit = { L.c3_x + scale_px(204, dpi), L.r14_y, L.c3_x + L.c3_w - scale_px(14, dpi), L.r14_y + L.ctrl_h };
    DrawTextW(mem_dc, L"100 \u2013 10000 ms", -1, &rc_lbl_cd_unit, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX | DT_END_ELLIPSIS);

    // Card 2 Labels (Frame Pacing & Judder Triggers)
    SelectObject(mem_dc, f_ui_bold);

    RECT rc_lbl_preset = { L.c2_x + scale_px(14, dpi), L.p0_y, L.c2_x + scale_px(130, dpi), L.p0_y + L.ctrl_h };
    SetTextColor(mem_dc, COLOR_TEXT_LABEL);
    DrawTextW(mem_dc, i18n::tr(i18n::StrId::SettingsLblDetPreset).data(), -1, &rc_lbl_preset, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX | DT_END_ELLIPSIS);

    RECT rc_lbl_tm = { L.c2_x + scale_px(14, dpi), L.p1_y, L.c2_x + scale_px(130, dpi), L.p1_y + L.ctrl_h };
    SetTextColor(mem_dc, adv_lbl_color);
    DrawTextW(mem_dc, i18n::tr(i18n::StrId::SettingsLblTrigMode).data(), -1, &rc_lbl_tm, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX | DT_END_ELLIPSIS);

    int tm_sel_paint = static_cast<int>(SendMessageW(state->h_combo_trig_mode, CB_GETCURSEL, 0, 0));
    FrameTriggerMode mode_paint = (tm_sel_paint == 1) ? FrameTriggerMode::DYNAMIC_ONLY : ((tm_sel_paint == 2) ? FrameTriggerMode::STATIC_ONLY : FrameTriggerMode::HYBRID);

    COLORREF prof_lbl_color = (mode_paint != FrameTriggerMode::STATIC_ONLY) ? COLOR_TEXT_LABEL : COLOR_TEXT_MUTED;
    SetTextColor(mem_dc, prof_lbl_color);
    RECT rc_lbl_prof = { L.c2_x + scale_px(14, dpi), L.p2_y, L.c2_x + scale_px(130, dpi), L.p2_y + L.ctrl_h };
    DrawTextW(mem_dc, i18n::tr(i18n::StrId::SettingsLblSensProfile).data(), -1, &rc_lbl_prof, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX | DT_END_ELLIPSIS);

    SetTextColor(mem_dc, adv_lbl_color);
    RECT rc_lbl_fps = { L.c2_x + scale_px(14, dpi), L.p3_y, L.c2_x + scale_px(130, dpi), L.p3_y + L.ctrl_h };
    DrawTextW(mem_dc, i18n::tr(i18n::StrId::SettingsLblTargetFps).data(), -1, &rc_lbl_fps, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX | DT_END_ELLIPSIS);

    SelectObject(mem_dc, f_ui);
    RECT rc_lbl_fps_unit = { L.c2_x + scale_px(190, dpi), L.p3_y, L.c2_x + L.c2_w - scale_px(14, dpi), L.p3_y + L.ctrl_h };

    wchar_t fps_cur_buf[64]{};
    GetWindowTextW(state->h_edit_target_fps, fps_cur_buf, 64);
    std::wstring w_fps_cur(fps_cur_buf);
    size_t cur_start = w_fps_cur.find_first_not_of(L" \t\r\n");
    size_t cur_end = w_fps_cur.find_last_not_of(L" \t\r\n");
    if (cur_start == std::wstring::npos) {
        w_fps_cur.clear();
    } else {
        w_fps_cur = w_fps_cur.substr(cur_start, cur_end - cur_start + 1);
    }

    bool is_auto = (w_fps_cur.empty() || _wcsicmp(w_fps_cur.c_str(), L"Auto") == 0);
    if (is_auto) {
        SetTextColor(mem_dc, COLOR_TEXT_MUTED);
        int hz = (state->detected_display.refresh_rate_hz > 0.0 && !std::isnan(state->detected_display.refresh_rate_hz))
            ? static_cast<int>(std::round(state->detected_display.refresh_rate_hz))
            : 60;
        const std::wstring hint_str = i18n::tr_fmt(
            state->target_pid != 0
                ? i18n::StrId::SettingsHintTargetDisplayFmt
                : i18n::StrId::SettingsHintPrimaryDisplayFmt,
            { std::to_wstring(hz) });
        DrawTextW(mem_dc, hint_str.c_str(), -1, &rc_lbl_fps_unit, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX | DT_END_ELLIPSIS);
    } else {
        std::wstring w_fps_chk = w_fps_cur;
        std::replace(w_fps_chk.begin(), w_fps_chk.end(), L',', L'.');
        wchar_t* end_chk = nullptr;
        _locale_t c_locale = get_cached_c_locale();
        double target_fps_val = c_locale
            ? _wcstod_l(w_fps_chk.c_str(), &end_chk, c_locale)
            : wcstod(w_fps_chk.c_str(), &end_chk);
        SetTextColor(mem_dc, COLOR_TEXT_MUTED);
        DrawTextW(mem_dc,
            i18n::tr(target_fps_val > 83.0
                ? i18n::StrId::SettingsHintHighFpsFloor
                : i18n::StrId::SettingsHintManualFpsFloor).data(),
            -1, &rc_lbl_fps_unit, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX | DT_END_ELLIPSIS);
    }

    COLORREF spike_lbl_col = (state->advanced_unlocked && state->current_profile == PacingProfile::CUSTOM && mode_paint != FrameTriggerMode::STATIC_ONLY) ? COLOR_TEXT_LABEL : COLOR_TEXT_MUTED;
    SelectObject(mem_dc, f_ui_bold);
    SetTextColor(mem_dc, spike_lbl_col);

    RECT rc_lbl_sm = { L.c2_x + scale_px(14, dpi), L.p4_y, L.sm_edit_x - scale_px(4, dpi), L.p4_y + L.ctrl_h };
    DrawTextW(mem_dc, i18n::tr(i18n::StrId::SettingsLblSpikeMult).data(), -1, &rc_lbl_sm, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX | DT_END_ELLIPSIS);

    RECT rc_lbl_md = { L.c2_x + scale_px(234, dpi), L.p4_y, L.md_edit_x - scale_px(4, dpi), L.p4_y + L.ctrl_h };
    DrawTextW(mem_dc, i18n::tr(i18n::StrId::SettingsLblMinDelta).data(), -1, &rc_lbl_md, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX | DT_END_ELLIPSIS);

    SelectObject(mem_dc, f_ui);
    SetTextColor(mem_dc, COLOR_TEXT_MUTED);
    RECT rc_lbl_sm_unit = { L.sm_edit_x + L.th_pacing_w + scale_px(6, dpi), L.p4_y, L.c2_x + scale_px(228, dpi), L.p4_y + L.ctrl_h };
    DrawTextW(mem_dc, L"1.2\u201310x", -1, &rc_lbl_sm_unit, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX | DT_END_ELLIPSIS);

    RECT rc_lbl_md_unit = { L.md_edit_x + L.th_pacing_w + scale_px(6, dpi), L.p4_y, L.c2_x + L.c2_w - scale_px(10, dpi), L.p4_y + L.ctrl_h };
    DrawTextW(mem_dc, L"1\u201350ms", -1, &rc_lbl_md_unit, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX | DT_END_ELLIPSIS);

    SelectObject(mem_dc, f_ui_bold);
    SetTextColor(mem_dc, adv_lbl_color);
    DrawTextW(mem_dc, i18n::tr(i18n::StrId::SettingsChkJudder).data(), -1, &state->rc_lbl_judder, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX | DT_END_ELLIPSIS);

    COLORREF jud_lbl_col = (state->advanced_unlocked && state->current_preset == DetectionPreset::CUSTOM && (SendMessageW(state->h_chk_judder, BM_GETCHECK, 0, 0) == BST_CHECKED)) ? COLOR_TEXT_LABEL : COLOR_TEXT_MUTED;
    SelectObject(mem_dc, f_ui_bold);
    SetTextColor(mem_dc, jud_lbl_col);

    RECT rc_lbl_jalt = { L.c2_x + scale_px(234, dpi), L.p6_jud_y, L.j_edit_x - scale_px(4, dpi), L.p6_jud_y + L.ctrl_h };
    DrawTextW(mem_dc, i18n::tr(i18n::StrId::SettingsLblMinAlt).data(), -1, &rc_lbl_jalt, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX | DT_END_ELLIPSIS);

    SelectObject(mem_dc, f_ui);
    SetTextColor(mem_dc, COLOR_TEXT_MUTED);
    RECT rc_lbl_jalt_unit = { L.j_edit_x + L.th_pacing_w + scale_px(6, dpi), L.p6_jud_y, L.c2_x + L.c2_w - scale_px(10, dpi), L.p6_jud_y + L.ctrl_h };
    DrawTextW(mem_dc, L"1\u201350", -1, &rc_lbl_jalt_unit, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX | DT_END_ELLIPSIS);

    SelectObject(mem_dc, f_ui_bold);
    SetTextColor(mem_dc, COLOR_TEXT_LABEL);
    DrawTextW(mem_dc, i18n::tr(i18n::StrId::SettingsChkSuppressTrans).data(), -1, &state->rc_lbl_transition_salience, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX | DT_END_ELLIPSIS);

    // Card 4 Labels (Kernel & System Anomaly Thresholds)
    SelectObject(mem_dc, f_ui_sm_bold);
    SetTextColor(mem_dc, COLOR_TEXT_MUTED);

    RECT rc_sub_cpu = { L.c4_x + scale_px(14, dpi), L.c4_y + L.scale_y(30), L.c4_x + scale_px(220, dpi), L.c4_y + L.scale_y(46) };
    DrawTextW(mem_dc, i18n::tr(i18n::StrId::SettingsSubCpuGpu).data(), -1, &rc_sub_cpu, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);

    RECT rc_sub_mem = { L.c4_x + scale_px(234, dpi), L.c4_y + L.scale_y(30), L.c4_x + L.c4_w - scale_px(14, dpi), L.c4_y + L.scale_y(46) };
    DrawTextW(mem_dc, i18n::tr(i18n::StrId::SettingsSubMemStorage).data(), -1, &rc_sub_mem, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);

    SelectObject(mem_dc, f_ui_bold);
    SetTextColor(mem_dc, adv_lbl_color);

    // Left Sub-Column Labels (CPU & GPU Pipeline)
    int col1_lbl_x = L.c4_x + scale_px(14, dpi);
    int col1_lbl_w = scale_px(116, dpi);

    RECT rc_lbl_dpc = { col1_lbl_x, L.k1_y, col1_lbl_x + col1_lbl_w, L.k1_y + L.ctrl_h };
    DrawTextW(mem_dc, i18n::tr(i18n::StrId::SettingsLblDpcSpike).data(), -1, &rc_lbl_dpc, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX | DT_END_ELLIPSIS);

    RECT rc_lbl_isr = { col1_lbl_x, L.k2_y, col1_lbl_x + col1_lbl_w, L.k2_y + L.ctrl_h };
    DrawTextW(mem_dc, i18n::tr(i18n::StrId::SettingsLblIsrSpike).data(), -1, &rc_lbl_isr, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX | DT_END_ELLIPSIS);

    RECT rc_lbl_cs = { col1_lbl_x, L.k3_y, col1_lbl_x + col1_lbl_w, L.k3_y + L.ctrl_h };
    DrawTextW(mem_dc, i18n::tr(i18n::StrId::SettingsLblCswitchPreempt).data(), -1, &rc_lbl_cs, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX | DT_END_ELLIPSIS);

    RECT rc_lbl_smi = { col1_lbl_x, L.k4_y, col1_lbl_x + col1_lbl_w, L.k4_y + L.ctrl_h };
    DrawTextW(mem_dc, i18n::tr(i18n::StrId::SettingsLblSmiGap).data(), -1, &rc_lbl_smi, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX | DT_END_ELLIPSIS);

    RECT rc_lbl_d3d12 = { col1_lbl_x, L.k5_y, col1_lbl_x + col1_lbl_w, L.k5_y + L.ctrl_h };
    DrawTextW(mem_dc, i18n::tr(i18n::StrId::SettingsLblD3d12Pso).data(), -1, &rc_lbl_d3d12, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX | DT_END_ELLIPSIS);

    // Right Sub-Column Labels (Memory & Storage)
    int col2_lbl_x = L.c4_x + scale_px(234, dpi);
    int col2_lbl_w = scale_px(116, dpi);

    RECT rc_lbl_disk = { col2_lbl_x, L.k1_y, col2_lbl_x + col2_lbl_w, L.k1_y + L.ctrl_h };
    DrawTextW(mem_dc, i18n::tr(i18n::StrId::SettingsLblDiskIo).data(), -1, &rc_lbl_disk, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX | DT_END_ELLIPSIS);

    RECT rc_lbl_mem_alloc = { col2_lbl_x, L.k2_y, col2_lbl_x + col2_lbl_w, L.k2_y + L.ctrl_h };
    DrawTextW(mem_dc, i18n::tr(i18n::StrId::SettingsLblVirtualAlloc).data(), -1, &rc_lbl_mem_alloc, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX | DT_END_ELLIPSIS);

    RECT rc_lbl_mem_trim = { col2_lbl_x, L.k3_y, col2_lbl_x + col2_lbl_w, L.k3_y + L.ctrl_h };
    DrawTextW(mem_dc, i18n::tr(i18n::StrId::SettingsLblWsTrim).data(), -1, &rc_lbl_mem_trim, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX | DT_END_ELLIPSIS);

    RECT rc_lbl_mem_phys = { col2_lbl_x, L.k4_y, col2_lbl_x + col2_lbl_w, L.k4_y + L.ctrl_h };
    DrawTextW(mem_dc, i18n::tr(i18n::StrId::SettingsLblPhysMem).data(), -1, &rc_lbl_mem_phys, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX | DT_END_ELLIPSIS);

    RECT rc_lbl_vram = { col2_lbl_x, L.k5_y, col2_lbl_x + col2_lbl_w, L.k5_y + L.ctrl_h };
    DrawTextW(mem_dc, i18n::tr(i18n::StrId::SettingsLblVramEviction).data(), -1, &rc_lbl_vram, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX | DT_END_ELLIPSIS);

    // Unit Labels
    SelectObject(mem_dc, f_ui);
    SetTextColor(mem_dc, COLOR_TEXT_MUTED);

    int col1_unit_x = L.c4_x + scale_px(192, dpi);
    int col2_unit_x = L.c4_x + scale_px(412, dpi);

    RECT rc_u_dpc = { col1_unit_x, L.k1_y, col1_unit_x + scale_px(26, dpi), L.k1_y + L.ctrl_h };
    DrawTextW(mem_dc, L"\u00B5s", -1, &rc_u_dpc, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX | DT_END_ELLIPSIS);

    RECT rc_u_isr = { col1_unit_x, L.k2_y, col1_unit_x + scale_px(26, dpi), L.k2_y + L.ctrl_h };
    DrawTextW(mem_dc, L"\u00B5s", -1, &rc_u_isr, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX | DT_END_ELLIPSIS);

    RECT rc_u_cs = { col1_unit_x, L.k3_y, col1_unit_x + scale_px(26, dpi), L.k3_y + L.ctrl_h };
    DrawTextW(mem_dc, L"ms", -1, &rc_u_cs, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX | DT_END_ELLIPSIS);

    RECT rc_u_smi = { col1_unit_x, L.k4_y, col1_unit_x + scale_px(26, dpi), L.k4_y + L.ctrl_h };
    DrawTextW(mem_dc, L"ms", -1, &rc_u_smi, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX | DT_END_ELLIPSIS);

    RECT rc_u_pso = { col1_unit_x, L.k5_y, col1_unit_x + scale_px(26, dpi), L.k5_y + L.ctrl_h };
    DrawTextW(mem_dc, L"ms", -1, &rc_u_pso, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX | DT_END_ELLIPSIS);

    RECT rc_u_disk = { col2_unit_x, L.k1_y, col2_unit_x + scale_px(28, dpi), L.k1_y + L.ctrl_h };
    DrawTextW(mem_dc, L"ms", -1, &rc_u_disk, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX | DT_END_ELLIPSIS);

    RECT rc_u_alloc = { col2_unit_x, L.k2_y, col2_unit_x + scale_px(28, dpi), L.k2_y + L.ctrl_h };
    DrawTextW(mem_dc, L"MB", -1, &rc_u_alloc, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX | DT_END_ELLIPSIS);

    RECT rc_u_trim = { col2_unit_x, L.k3_y, col2_unit_x + scale_px(28, dpi), L.k3_y + L.ctrl_h };
    DrawTextW(mem_dc, L"MB", -1, &rc_u_trim, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX | DT_END_ELLIPSIS);

    RECT rc_u_phys = { col2_unit_x, L.k4_y, col2_unit_x + scale_px(28, dpi), L.k4_y + L.ctrl_h };
    DrawTextW(mem_dc, L"\u00B5s", -1, &rc_u_phys, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX | DT_END_ELLIPSIS);

    RECT rc_u_vram = { col2_unit_x, L.k5_y, col2_unit_x + scale_px(28, dpi), L.k5_y + L.ctrl_h };
    DrawTextW(mem_dc, L"MB", -1, &rc_u_vram, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX | DT_END_ELLIPSIS);
}

static void apply_content_scroll(HWND hwnd, SettingsDialogState* state, int new_scroll_y) {
    if (!state) return;
    new_scroll_y = std::clamp(new_scroll_y, 0, state->max_scroll_y);
    if (new_scroll_y == state->scroll_y) return;

    const int dy = state->scroll_y - new_scroll_y;
    state->scroll_y = new_scroll_y;

    SCROLLINFO si{};
    si.cbSize = sizeof(si);
    si.fMask = SIF_POS;
    si.nPos = state->scroll_y;
    SetScrollInfo(hwnd, SB_VERT, &si, TRUE);

    ScrollWindowEx(hwnd, 0, dy, NULL, NULL, NULL, NULL, SW_SCROLLCHILDREN | SW_INVALIDATE);
    UpdateWindow(hwnd);
}

static LRESULT CALLBACK SettingsContentWindowProc(HWND hwnd, UINT uMsg, WPARAM wParam, LPARAM lParam) {
    auto* state = reinterpret_cast<SettingsDialogState*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));

    switch (uMsg) {
        case WM_CREATE: {
            auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(cs->lpCreateParams));
            return 0;
        }

        case WM_COMMAND:
        case WM_DRAWITEM:
        case WM_MEASUREITEM:
        case WM_CTLCOLORSTATIC:
        case WM_CTLCOLOREDIT:
        case WM_CTLCOLORLISTBOX:
        case WM_CTLCOLORBTN: {
            return SendMessageW(GetParent(hwnd), uMsg, wParam, lParam);
        }

        case WM_VSCROLL: {
            if (!state || state->max_scroll_y <= 0) return 0;
            SCROLLINFO si{};
            si.cbSize = sizeof(si);
            si.fMask = SIF_ALL;
            GetScrollInfo(hwnd, SB_VERT, &si);

            int pos = state->scroll_y;
            const int line_step = scale_px(28, state->dpi);
            switch (LOWORD(wParam)) {
                case SB_TOP:        pos = 0; break;
                case SB_BOTTOM:     pos = state->max_scroll_y; break;
                case SB_LINEUP:     pos -= line_step; break;
                case SB_LINEDOWN:   pos += line_step; break;
                case SB_PAGEUP:     pos -= static_cast<int>(si.nPage); break;
                case SB_PAGEDOWN:   pos += static_cast<int>(si.nPage); break;
                case SB_THUMBTRACK:
                case SB_THUMBPOSITION:
                    pos = si.nTrackPos;
                    break;
                default: break;
            }
            apply_content_scroll(hwnd, state, pos);
            return 0;
        }

        case WM_MOUSEWHEEL: {
            if (!state || state->max_scroll_y <= 0) return 0;
            const int delta = GET_WHEEL_DELTA_WPARAM(wParam);
            const int step = (delta * scale_px(48, state->dpi)) / WHEEL_DELTA;
            apply_content_scroll(hwnd, state, state->scroll_y - step);
            return 0;
        }

        case WM_LBUTTONDOWN: {
            SetFocus(hwnd);
            if (state) {
                POINT pt = {
                    static_cast<LONG>(static_cast<short>(LOWORD(lParam))),
                    static_cast<LONG>(static_cast<short>(HIWORD(lParam))) + state->scroll_y
                };
                if (PtInRect(&state->rc_lbl_snd, pt)) {
                    BOOL cur = (SendMessageW(state->h_chk_sound, BM_GETCHECK, 0, 0) == BST_CHECKED);
                    SendMessageW(state->h_chk_sound, BM_SETCHECK, cur ? BST_UNCHECKED : BST_CHECKED, 0);
                } else if (PtInRect(&state->rc_lbl_rd, pt)) {
                    BOOL cur = (SendMessageW(state->h_chk_redact, BM_GETCHECK, 0, 0) == BST_CHECKED);
                    SendMessageW(state->h_chk_redact, BM_SETCHECK, cur ? BST_UNCHECKED : BST_CHECKED, 0);
                } else if (PtInRect(&state->rc_lbl_aud, pt)) {
                    BOOL cur = (SendMessageW(state->h_chk_audio, BM_GETCHECK, 0, 0) == BST_CHECKED);
                    SendMessageW(state->h_chk_audio, BM_SETCHECK, cur ? BST_UNCHECKED : BST_CHECKED, 0);
                } else if (PtInRect(&state->rc_lbl_auto_save, pt)) {
                    BOOL cur = (SendMessageW(state->h_chk_auto_save, BM_GETCHECK, 0, 0) == BST_CHECKED);
                    SendMessageW(state->h_chk_auto_save, BM_SETCHECK, cur ? BST_UNCHECKED : BST_CHECKED, 0);
                    update_settings_dependencies(state);
                    InvalidateRect(hwnd, NULL, TRUE);
                } else if (PtInRect(&state->rc_lbl_osd, pt)) {
                    BOOL cur = (SendMessageW(state->h_chk_osd, BM_GETCHECK, 0, 0) == BST_CHECKED);
                    SendMessageW(state->h_chk_osd, BM_SETCHECK, cur ? BST_UNCHECKED : BST_CHECKED, 0);
                    update_settings_dependencies(state);
                    InvalidateRect(hwnd, NULL, TRUE);
                } else if (PtInRect(&state->rc_lbl_judder, pt) && state->advanced_unlocked) {
                    BOOL cur = (SendMessageW(state->h_chk_judder, BM_GETCHECK, 0, 0) == BST_CHECKED);
                    SendMessageW(state->h_chk_judder, BM_SETCHECK, cur ? BST_UNCHECKED : BST_CHECKED, 0);
                    update_settings_dependencies(state);
                    InvalidateRect(hwnd, NULL, TRUE);
                } else if (PtInRect(&state->rc_lbl_transition_salience, pt)) {
                    BOOL cur = (SendMessageW(state->h_chk_transition_salience, BM_GETCHECK, 0, 0) == BST_CHECKED);
                    SendMessageW(state->h_chk_transition_salience, BM_SETCHECK, cur ? BST_UNCHECKED : BST_CHECKED, 0);
                } else if (PtInRect(&state->rc_lbl_prewarm, pt)) {
                    BOOL cur = (SendMessageW(state->h_chk_prewarm, BM_GETCHECK, 0, 0) == BST_CHECKED);
                    SendMessageW(state->h_chk_prewarm, BM_SETCHECK, cur ? BST_UNCHECKED : BST_CHECKED, 0);
                }
            }
            return 0;
        }

        case WM_ERASEBKGND: {
            return 1;
        }

        case WM_PAINT: {
            PAINTSTRUCT ps;
            HDC hdc = BeginPaint(hwnd, &ps);

            RECT client_rc{};
            GetClientRect(hwnd, &client_rc);
            int width = client_rc.right;
            int height = client_rc.bottom;

            MemoryPaintDC mem_dc(hdc, width, height);
            HBRUSH old_br = static_cast<HBRUSH>(SelectObject(mem_dc, g_theme.br_card));
            HPEN old_pen = static_cast<HPEN>(SelectObject(mem_dc, g_theme.pen_card_border));
            HFONT old_font = static_cast<HFONT>(GetCurrentObject(mem_dc, OBJ_FONT));

            FillRect(mem_dc, &client_rc, g_theme.br_bg);
            SetBkMode(mem_dc, TRANSPARENT);

            if (state) {
                const SettingsLayout L = compute_settings_layout(GetParent(hwnd), state->dpi, width);
                POINT old_org{};
                SetViewportOrgEx(mem_dc, 0, -state->scroll_y, &old_org);
                paint_settings_cards(mem_dc, L, state);
                SetViewportOrgEx(mem_dc, old_org.x, old_org.y, nullptr);
            }

            mem_dc.blit();
            SelectObject(mem_dc, old_br);
            SelectObject(mem_dc, old_pen);
            SelectObject(mem_dc, old_font);

            EndPaint(hwnd, &ps);
            return 0;
        }

        case WM_DESTROY: {
            EnumChildWindows(hwnd, [](HWND child, LPARAM) -> BOOL {
                RemovePropW(child, L"OnCard");
                RemovePropW(child, L"OnHeader");
                return TRUE;
            }, 0);
            return 0;
        }
    }
    return DefWindowProcW(hwnd, uMsg, wParam, lParam);
}

static LRESULT CALLBACK SettingsWindowProc(HWND hwnd, UINT uMsg, WPARAM wParam, LPARAM lParam) {
    auto* state = reinterpret_cast<SettingsDialogState*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));

    switch (uMsg) {
        case WM_CLOSE: {
            dismiss_modal_dialog(hwnd);
            return 0;
        }
        case WM_CREATE: {
            state = new SettingsDialogState();
            UINT dlg_dpi = GetDpiForWindow(hwnd);
            if (dlg_dpi == 0) dlg_dpi = g_current_dpi ? g_current_dpi : 96;
            state->dpi = dlg_dpi;
            SettingsDialogFonts init_fonts = create_settings_dialog_fonts(state->dpi);
            state->font_ui_scale = g_ui_scale;
            state->font_ui = init_fonts.ui;
            state->font_ui_bold = init_fonts.ui_bold;
            state->font_ui_sm_bold = init_fonts.ui_sm_bold;
            HFONT f_ui = state->font_ui ? state->font_ui : g_font_ui;
            HFONT f_ui_bold = state->font_ui_bold ? state->font_ui_bold : g_font_ui_bold;

            HWND hContent = hwnd;
            {
                ScopedNotificationSuppressor suppress_guard(state->suppress_change_notification);
                GuiConfig active_cfg = read_gui_config();
                state->target_pid = active_cfg.target_pid;
                state->detected_display = query_display_refresh_info(state->target_pid);
                state->smi_threshold_manual = g_settings_config.smi_threshold_manual;
                state->smi_edited_by_user = false;
                state->min_report_severity = g_settings_config.min_report_severity;
                state->judder_swing_ratio = g_settings_config.judder_swing_ratio;
                state->dwm_min_missed_vblanks = g_settings_config.dwm_min_missed_vblanks;
                state->kernel_frame_stall_min_missed_vblanks = g_settings_config.kernel_frame_stall_min_missed_vblanks;
                state->hotkey_vk = g_hotkey_vk;
                state->hotkey_mods = g_hotkey_mods;
                state->advanced_unlocked = g_advanced_unlocked;
                state->osd_duration_ms = g_settings_config.osd_duration_ms;
                SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(state));

                HINSTANCE hInst = reinterpret_cast<HINSTANCE>(GetWindowLongPtrW(hwnd, GWLP_HINSTANCE));
                state->h_content = CreateWindowExW(
                    WS_EX_CONTROLPARENT,
                    L"StuttometerSettingsContentClass",
                    L"",
                    WS_CHILD | WS_VISIBLE | WS_VSCROLL | WS_CLIPCHILDREN | WS_CLIPSIBLINGS,
                    0, 0, 0, 0,
                    hwnd, NULL, hInst, state
                );
                if (state->h_content) {
                    apply_control_dark_theme(state->h_content);
                    hContent = state->h_content;
                }

            // Preferences Controls
            std::wstring hk_str = format_hotkey_display(state->hotkey_mods, state->hotkey_vk);
            state->h_hotkey_edit = CreateWindowExW(0, L"EDIT", hk_str.c_str(), WS_CHILD | WS_VISIBLE | WS_TABSTOP | ES_CENTER | ES_READONLY, 0, 0, 0, 0, hContent, (HMENU)(INT_PTR)IDC_SET_HOTKEY_EDIT, NULL, NULL);
            SendMessageW(state->h_hotkey_edit, WM_SETFONT, (WPARAM)f_ui_bold, TRUE);
            SetWindowSubclass(state->h_hotkey_edit, SettingsHotkeySubclassProc, IDC_SET_HOTKEY_EDIT, reinterpret_cast<DWORD_PTR>(state));

            int scale_idx = (g_settings_config.ui_scale >= 1.375) ? 2 : ((g_settings_config.ui_scale >= 1.125) ? 1 : 0);
            state->h_combo_ui_scale = create_dropdown(hContent, IDC_SET_COMBO_UI_SCALE,
                { i18n::tr(i18n::StrId::SettingsComboScaleSmall).data(),
                  i18n::tr(i18n::StrId::SettingsComboScaleMedium).data(),
                  i18n::tr(i18n::StrId::SettingsComboScaleLarge).data() }, scale_idx);

            int lang_idx = 0;
            if (g_settings_config.ui_language == "en") lang_idx = 1;
            else if (g_settings_config.ui_language == "ru") lang_idx = 2;
            else if (g_settings_config.ui_language == "zh-CN") lang_idx = 3;
            state->h_combo_language = create_dropdown(hContent, IDC_SET_COMBO_LANGUAGE,
                { i18n::tr(i18n::StrId::LangAuto).data(),
                  i18n::tr(i18n::StrId::LangEn).data(),
                  i18n::tr(i18n::StrId::LangRu).data(),
                  i18n::tr(i18n::StrId::LangZhCn).data() }, lang_idx);

            state->h_chk_sound     = create_checkbox(hContent, IDC_SET_CHK_SOUND,     g_sound_cues_enabled);
            state->h_chk_redact    = create_checkbox(hContent, IDC_SET_CHK_REDACT,    g_settings_config.redact);
            state->h_chk_audio     = create_checkbox(hContent, IDC_SET_CHK_AUDIO,     g_settings_config.enable_audio);
            state->h_chk_auto_save = create_checkbox(hContent, IDC_SET_CHK_AUTO_SAVE, !g_settings_config.output_dir.empty());

            int as_mode_idx = (g_settings_config.auto_save_mode == AutoSaveMode::SESSION_BUNDLE) ? 1 : 0;
            state->h_combo_auto_save_mode = create_dropdown(hContent, IDC_SET_COMBO_AUTO_SAVE_MODE,
                { i18n::tr(i18n::StrId::SettingsComboAutoSavePerTrigger).data(),
                  i18n::tr(i18n::StrId::SettingsComboAutoSaveBundle).data() },
                as_mode_idx);

            state->h_edit_auto_save = CreateWindowExW(0, L"EDIT", g_settings_config.output_dir.c_str(),
                WS_CHILD | WS_VISIBLE | WS_TABSTOP | ES_AUTOHSCROLL | ES_LEFT,
                0, 0, 0, 0, hContent, (HMENU)(INT_PTR)IDC_SET_EDIT_AUTO_SAVE, NULL, NULL);
            SendMessageW(state->h_edit_auto_save, WM_SETFONT, (WPARAM)f_ui, TRUE);
            SetWindowSubclass(state->h_edit_auto_save, EditCenteredSubclassProc, IDC_SET_EDIT_AUTO_SAVE, 0);
            SendMessageW(state->h_edit_auto_save, EM_SETCUEBANNER, (WPARAM)FALSE, (LPARAM)L"Default: %LOCALAPPDATA%\\Stuttometer\\Reports");

            state->h_btn_browse_auto_save = create_owner_button(hContent, IDC_SET_BTN_BROWSE_AUTO_SAVE, i18n::tr(i18n::StrId::BtnBrowseShort).data(), BtnStyle::QuickAction, true);

            state->h_chk_osd = create_checkbox(hContent, IDC_SET_CHK_OSD, g_settings_config.enable_osd);

            int osd_pos_idx = static_cast<int>(g_settings_config.osd_position);
            state->h_combo_osd_pos = create_dropdown(hContent, IDC_SET_COMBO_OSD_POS,
                { i18n::tr(i18n::StrId::SettingsComboOsdTopRight).data(),
                  i18n::tr(i18n::StrId::SettingsComboOsdBottomRight).data(),
                  i18n::tr(i18n::StrId::SettingsComboOsdTopLeft).data(),
                  i18n::tr(i18n::StrId::SettingsComboOsdBottomLeft).data() },
                (osd_pos_idx >= 0 && osd_pos_idx <= 3) ? osd_pos_idx : 0);

            int osd_sev_idx = static_cast<int>(g_settings_config.min_osd_severity);
            state->h_combo_osd_severity = create_dropdown(hContent, IDC_SET_COMBO_OSD_SEVERITY,
                { i18n::tr(i18n::StrId::FilterAll).data(),
                  i18n::tr(i18n::StrId::FilterWarningDanger).data(),
                  i18n::tr(i18n::StrId::FilterDangerOnly).data() },
                (osd_sev_idx >= 0 && osd_sev_idx <= 2) ? osd_sev_idx : 2);

            state->h_chk_advanced = create_checkbox(hwnd, IDC_SET_CHK_ADVANCED, state->advanced_unlocked);

            // ETW Trace & Buffer Controls
            state->h_combo_tier = CreateWindowExW(0, L"COMBOBOX", L"", WS_CHILD | WS_VISIBLE | WS_TABSTOP | CBS_DROPDOWNLIST | WS_VSCROLL, 0, 0, 0, 0, hContent, (HMENU)(INT_PTR)IDC_SET_COMBO_TIER, NULL, NULL);
            SendMessageW(state->h_combo_tier, WM_SETFONT, (WPARAM)f_ui, TRUE);
            SendMessageW(state->h_combo_tier, CB_SETITEMHEIGHT, (WPARAM)-1, (LPARAM)scale_px(20, state->dpi));
            SendMessageW(state->h_combo_tier, CB_SETITEMHEIGHT, (WPARAM)0, (LPARAM)scale_px(22, state->dpi));
            SendMessageW(state->h_combo_tier, CB_ADDSTRING, 0, (LPARAM)i18n::tr(i18n::StrId::SettingsComboTierStandard).data());
            SendMessageW(state->h_combo_tier, CB_ADDSTRING, 0, (LPARAM)i18n::tr(i18n::StrId::SettingsComboTierFull).data());
            SendMessageW(state->h_combo_tier, CB_ADDSTRING, 0, (LPARAM)i18n::tr(i18n::StrId::SettingsComboTierMinimal).data());
            // Legacy "extended" is normalized to canonical "full" on settings load.
            int tier_sel = stuttometer::is_full_provider_tier(g_settings_config.provider_tier)
                ? 1
                : (stuttometer::is_minimal_provider_tier(g_settings_config.provider_tier) ? 2 : 0);
            SendMessageW(state->h_combo_tier, CB_SETCURSEL, tier_sel, 0);
            apply_control_dark_theme(state->h_combo_tier);
            SetWindowSubclass(state->h_combo_tier, DarkComboSubclassProc, IDC_SET_COMBO_TIER, 0);

            const NumericEditDef window_edits[] = {
                { IDC_SET_EDIT_PRE_WIN,  g_settings_config.window_pre_ms,  L"%.1f" },
                { IDC_SET_EDIT_POST_WIN, g_settings_config.window_post_ms, L"%.1f" },
                { IDC_SET_EDIT_COOLDOWN, g_settings_config.cooldown_ms,    L"%.0f" },
            };
            HWND* window_handles[] = { &state->h_edit_pre_win, &state->h_edit_post_win, &state->h_edit_cooldown };
            for (size_t i = 0; i < std::size(window_edits); ++i) {
                *window_handles[i] = create_numeric_edit(hContent, window_edits[i], f_ui_bold);
            }

            state->h_combo_buffer = CreateWindowExW(0, L"COMBOBOX", L"", WS_CHILD | WS_VISIBLE | WS_TABSTOP | CBS_DROPDOWNLIST | WS_VSCROLL, 0, 0, 0, 0, hContent, (HMENU)(INT_PTR)IDC_SET_COMBO_BUFFER, NULL, NULL);
            SendMessageW(state->h_combo_buffer, WM_SETFONT, (WPARAM)f_ui, TRUE);
            SendMessageW(state->h_combo_buffer, CB_SETITEMHEIGHT, (WPARAM)-1, (LPARAM)scale_px(20, state->dpi));
            SendMessageW(state->h_combo_buffer, CB_SETITEMHEIGHT, (WPARAM)0, (LPARAM)scale_px(22, state->dpi));

            struct BufOption { const wchar_t* label; uint32_t slots; };
            BufOption buf_opts[] = {
                { L"65,536 slots (~4 MB RAM)", MIN_BUFFER_SLOTS },
                { L"131,072 slots (~8 MB RAM)", 131072 },
                { L"262,144 slots (~16 MB RAM) [Default]", DEFAULT_BUFFER_SLOTS },
                { L"524,288 slots (~33 MB RAM)", 524288 },
                { L"1,048,576 slots (~67 MB RAM)", MAX_BUFFER_SLOTS }
            };
            int buf_sel_idx = 2;
            for (int i = 0; i < 5; ++i) {
                int idx = static_cast<int>(SendMessageW(state->h_combo_buffer, CB_ADDSTRING, 0, (LPARAM)buf_opts[i].label));
                SendMessageW(state->h_combo_buffer, CB_SETITEMDATA, idx, (LPARAM)buf_opts[i].slots);
                if (buf_opts[i].slots == g_settings_config.buffer_slots) buf_sel_idx = idx;
            }
            SendMessageW(state->h_combo_buffer, CB_SETCURSEL, buf_sel_idx, 0);
            apply_control_dark_theme(state->h_combo_buffer);
            SetWindowSubclass(state->h_combo_buffer, DarkComboSubclassProc, IDC_SET_COMBO_BUFFER, 0);

            // 3. Correlation Cutoff Section
            const NumericEditDef cutoff_edits[] = {
                { IDC_SET_EDIT_DPC,          static_cast<double>(g_settings_config.dpc_threshold_us),         L"%u" },
                { IDC_SET_EDIT_ISR,          static_cast<double>(g_settings_config.isr_threshold_us),         L"%u" },
                { IDC_SET_EDIT_DISK,         static_cast<double>(g_settings_config.disk_threshold_ms),        L"%u" },
                { IDC_SET_EDIT_CSWITCH,      static_cast<double>(g_settings_config.cswitch_preempt_ms),       L"%u" },
                { IDC_SET_EDIT_SMI,          g_settings_config.smi_severity_threshold_ms,                     L"%.1f" },
                { IDC_SET_EDIT_MEM_ALLOC,    static_cast<double>(g_settings_config.mem_alloc_threshold_mb),   L"%u" },
                { IDC_SET_EDIT_MEM_TRIM,     static_cast<double>(g_settings_config.mem_trim_threshold_mb),    L"%u" },
                { IDC_SET_EDIT_MEM_PHYS,     static_cast<double>(g_settings_config.mem_physical_latency_us),  L"%u" },
                { IDC_SET_EDIT_D3D12_PSO,    static_cast<double>(g_settings_config.d3d12_pso_threshold_ms),   L"%u" },
                { IDC_SET_EDIT_VRAM_DEMOTED, static_cast<double>(g_settings_config.vram_demoted_threshold_mb), L"%u" },
            };
            HWND* cutoff_handles[] = {
                &state->h_edit_dpc, &state->h_edit_isr, &state->h_edit_disk,
                &state->h_edit_cswitch, &state->h_edit_smi, &state->h_edit_mem_alloc,
                &state->h_edit_mem_trim, &state->h_edit_mem_phys, &state->h_edit_d3d12_pso,
                &state->h_edit_vram_demoted
            };
            for (size_t i = 0; i < std::size(cutoff_edits); ++i) {
                *cutoff_handles[i] = create_numeric_edit(hContent, cutoff_edits[i], f_ui_bold);
            }

            // Frame Pacing & Dynamic Relative Trigger Controls
            state->h_combo_preset = CreateWindowExW(0, L"COMBOBOX", L"", WS_CHILD | WS_VISIBLE | WS_TABSTOP | CBS_DROPDOWNLIST | WS_VSCROLL, 0, 0, 0, 0, hContent, (HMENU)(INT_PTR)IDC_SET_COMBO_PRESET, NULL, NULL);
            SendMessageW(state->h_combo_preset, WM_SETFONT, (WPARAM)f_ui, TRUE);
            SendMessageW(state->h_combo_preset, CB_SETITEMHEIGHT, (WPARAM)-1, (LPARAM)scale_px(20, state->dpi));
            SendMessageW(state->h_combo_preset, CB_SETITEMHEIGHT, (WPARAM)0, (LPARAM)scale_px(22, state->dpi));
            SendMessageW(state->h_combo_preset, CB_ADDSTRING, 0, (LPARAM)i18n::tr(i18n::StrId::SettingsComboPresetBalanced).data());
            SendMessageW(state->h_combo_preset, CB_ADDSTRING, 0, (LPARAM)i18n::tr(i18n::StrId::SettingsComboPresetCompetitive).data());
            SendMessageW(state->h_combo_preset, CB_ADDSTRING, 0, (LPARAM)i18n::tr(i18n::StrId::SettingsComboPresetConservative).data());
            SendMessageW(state->h_combo_preset, CB_ADDSTRING, 0, (LPARAM)i18n::tr(i18n::StrId::SettingsComboPresetForensic).data());
            SendMessageW(state->h_combo_preset, CB_ADDSTRING, 0, (LPARAM)i18n::tr(i18n::StrId::SettingsComboPresetCustom).data());

            state->current_preset = g_settings_config.detection_preset;
            int preset_idx = static_cast<int>(state->current_preset);
            if (preset_idx < 0 || preset_idx > 4) preset_idx = 0;
            SendMessageW(state->h_combo_preset, CB_SETCURSEL, preset_idx, 0);
            apply_control_dark_theme(state->h_combo_preset);
            SetWindowSubclass(state->h_combo_preset, DarkComboSubclassProc, IDC_SET_COMBO_PRESET, 0);

            state->h_combo_trig_mode = CreateWindowExW(0, L"COMBOBOX", L"", WS_CHILD | WS_VISIBLE | WS_TABSTOP | CBS_DROPDOWNLIST | WS_VSCROLL, 0, 0, 0, 0, hContent, (HMENU)(INT_PTR)IDC_SET_COMBO_TRIG_MODE, NULL, NULL);
            SendMessageW(state->h_combo_trig_mode, WM_SETFONT, (WPARAM)f_ui, TRUE);
            SendMessageW(state->h_combo_trig_mode, CB_SETITEMHEIGHT, (WPARAM)-1, (LPARAM)scale_px(20, state->dpi));
            SendMessageW(state->h_combo_trig_mode, CB_SETITEMHEIGHT, (WPARAM)0, (LPARAM)scale_px(22, state->dpi));
            SendMessageW(state->h_combo_trig_mode, CB_ADDSTRING, 0, (LPARAM)i18n::tr(i18n::StrId::SettingsComboModeHybrid).data());
            SendMessageW(state->h_combo_trig_mode, CB_ADDSTRING, 0, (LPARAM)i18n::tr(i18n::StrId::SettingsComboModeDynamic).data());
            SendMessageW(state->h_combo_trig_mode, CB_ADDSTRING, 0, (LPARAM)i18n::tr(i18n::StrId::SettingsComboModeStatic).data());
            int tm_sel = (g_settings_config.frame_trigger_mode == FrameTriggerMode::DYNAMIC_ONLY) ? 1 : ((g_settings_config.frame_trigger_mode == FrameTriggerMode::STATIC_ONLY) ? 2 : 0);
            SendMessageW(state->h_combo_trig_mode, CB_SETCURSEL, tm_sel, 0);
            apply_control_dark_theme(state->h_combo_trig_mode);
            SetWindowSubclass(state->h_combo_trig_mode, DarkComboSubclassProc, IDC_SET_COMBO_TRIG_MODE, 0);

            state->h_combo_pacing_profile = CreateWindowExW(0, L"COMBOBOX", L"", WS_CHILD | WS_VISIBLE | WS_TABSTOP | CBS_DROPDOWNLIST | WS_VSCROLL, 0, 0, 0, 0, hContent, (HMENU)(INT_PTR)IDC_SET_COMBO_PACING_PROFILE, NULL, NULL);
            SendMessageW(state->h_combo_pacing_profile, WM_SETFONT, (WPARAM)f_ui, TRUE);
            SendMessageW(state->h_combo_pacing_profile, CB_SETITEMHEIGHT, (WPARAM)-1, (LPARAM)scale_px(20, state->dpi));
            SendMessageW(state->h_combo_pacing_profile, CB_SETITEMHEIGHT, (WPARAM)0, (LPARAM)scale_px(22, state->dpi));
            wchar_t hr_m[16]{}, hr_d[16]{}, cons_m[16]{}, cons_d[16]{};
            swprintf_s(hr_m, L"%.1f", HIGH_REFRESH_SPIKE_MULTIPLIER);
            swprintf_s(hr_d, L"%.1f", HIGH_REFRESH_MIN_DELTA_MS);
            swprintf_s(cons_m, L"%.1f", CONSERVATIVE_SPIKE_MULTIPLIER);
            swprintf_s(cons_d, L"%.1f", CONSERVATIVE_MIN_DELTA_MS);
            const std::wstring hr_label = i18n::tr_fmt(i18n::StrId::SettingsComboProfHighRefreshFmt, { hr_m, hr_d });
            const std::wstring cons_label = i18n::tr_fmt(i18n::StrId::SettingsComboProfConservativeFmt, { cons_m, cons_d });
            SendMessageW(state->h_combo_pacing_profile, CB_ADDSTRING, 0, (LPARAM)i18n::tr(i18n::StrId::SettingsComboProfAuto).data());
            SendMessageW(state->h_combo_pacing_profile, CB_ADDSTRING, 0, (LPARAM)hr_label.c_str());
            SendMessageW(state->h_combo_pacing_profile, CB_ADDSTRING, 0, (LPARAM)cons_label.c_str());
            SendMessageW(state->h_combo_pacing_profile, CB_ADDSTRING, 0, (LPARAM)i18n::tr(i18n::StrId::SettingsComboProfCustom).data());

            state->current_profile = g_settings_config.pacing_profile;
            state->previous_preset = (g_settings_config.pacing_profile == PacingProfile::CUSTOM)
                                        ? PacingProfile::AUTO_ADAPTIVE
                                        : g_settings_config.pacing_profile;
            state->custom_spike_mult = g_settings_config.spike_multiplier;
            state->custom_min_delta = g_settings_config.min_spike_delta_ms;

            const int prof_idx = profile_to_combo_index(state->current_profile);
            SendMessageW(state->h_combo_pacing_profile, CB_SETCURSEL, prof_idx, 0);
            apply_control_dark_theme(state->h_combo_pacing_profile);
            SetWindowSubclass(state->h_combo_pacing_profile, DarkComboSubclassProc, IDC_SET_COMBO_PACING_PROFILE, 0);

            wchar_t num_buf[64]{};
            if (!g_settings_config.present_threshold_manual) {
                wcscpy_s(num_buf, L"Auto");
            } else {
                double fps = (g_settings_config.present_threshold_ms > 0.0 && !std::isnan(g_settings_config.present_threshold_ms))
                    ? (1000.0 / g_settings_config.present_threshold_ms)
                    : 60.0;
                if (std::abs(fps - std::round(fps)) < 0.05) {
                    swprintf_s(num_buf, L"%.0f", fps);
                } else {
                    swprintf_s(num_buf, L"%.2f", fps);
                }
            }
            state->h_edit_target_fps = CreateWindowExW(0, L"EDIT", num_buf, WS_CHILD | WS_VISIBLE | WS_TABSTOP | ES_CENTER | ES_AUTOHSCROLL, 0, 0, 0, 0, hContent, (HMENU)(INT_PTR)IDC_SET_EDIT_TARGET_FPS, NULL, NULL);
            SetWindowSubclass(state->h_edit_target_fps, EditCenteredSubclassProc, IDC_SET_EDIT_TARGET_FPS, 0);
            SendMessageW(state->h_edit_target_fps, WM_SETFONT, (WPARAM)f_ui_bold, TRUE);

            if (state->current_profile == PacingProfile::AUTO_ADAPTIVE) {
                wcscpy_s(num_buf, L"Auto");
            } else if (state->current_profile == PacingProfile::HIGH_REFRESH) {
                swprintf_s(num_buf, L"%.1f", HIGH_REFRESH_SPIKE_MULTIPLIER);
            } else if (state->current_profile == PacingProfile::CONSERVATIVE) {
                swprintf_s(num_buf, L"%.1f", CONSERVATIVE_SPIKE_MULTIPLIER);
            } else {
                swprintf_s(num_buf, L"%.1f", state->custom_spike_mult);
            }
            state->h_edit_spike_mult = CreateWindowExW(0, L"EDIT", num_buf, WS_CHILD | WS_VISIBLE | WS_TABSTOP | ES_CENTER | ES_AUTOHSCROLL, 0, 0, 0, 0, hContent, (HMENU)(INT_PTR)IDC_SET_EDIT_SPIKE_MULT, NULL, NULL);
            SetWindowSubclass(state->h_edit_spike_mult, EditCenteredSubclassProc, IDC_SET_EDIT_SPIKE_MULT, 0);
            SendMessageW(state->h_edit_spike_mult, WM_SETFONT, (WPARAM)f_ui_bold, TRUE);

            if (state->current_profile == PacingProfile::AUTO_ADAPTIVE) {
                wcscpy_s(num_buf, L"Auto");
            } else if (state->current_profile == PacingProfile::HIGH_REFRESH) {
                swprintf_s(num_buf, L"%.1f", HIGH_REFRESH_MIN_DELTA_MS);
            } else if (state->current_profile == PacingProfile::CONSERVATIVE) {
                swprintf_s(num_buf, L"%.1f", CONSERVATIVE_MIN_DELTA_MS);
            } else {
                swprintf_s(num_buf, L"%.1f", state->custom_min_delta);
            }
            state->h_edit_min_delta = CreateWindowExW(0, L"EDIT", num_buf, WS_CHILD | WS_VISIBLE | WS_TABSTOP | ES_CENTER | ES_AUTOHSCROLL, 0, 0, 0, 0, hContent, (HMENU)(INT_PTR)IDC_SET_EDIT_MIN_DELTA, NULL, NULL);
            SetWindowSubclass(state->h_edit_min_delta, EditCenteredSubclassProc, IDC_SET_EDIT_MIN_DELTA, 0);
            SendMessageW(state->h_edit_min_delta, WM_SETFONT, (WPARAM)f_ui_bold, TRUE);

            state->h_lbl_profile_hint = CreateWindowExW(0, L"STATIC", L"", WS_CHILD | WS_VISIBLE | SS_LEFT, 0, 0, 0, 0, hContent, (HMENU)(INT_PTR)IDC_SET_LBL_PROFILE_HINT, NULL, NULL);
            SendMessageW(state->h_lbl_profile_hint, WM_SETFONT, (WPARAM)f_ui, TRUE);
            apply_control_dark_theme(state->h_lbl_profile_hint);

            state->h_chk_judder = create_checkbox(hContent, IDC_SET_CHK_JUDDER, g_settings_config.enable_judder_detection);
            state->h_chk_transition_salience = create_checkbox(hContent, IDC_SET_CHK_TRANSITION_SALIENCE, g_settings_config.enable_transition_salience);
            state->h_chk_prewarm = create_checkbox(hContent, IDC_SET_CHK_PREWARM, g_settings_config.prewarm_etw_sessions);

            wchar_t jud_buf[16]{};
            swprintf_s(jud_buf, L"%u", static_cast<unsigned>(g_settings_config.judder_min_alternations));
            state->h_edit_judder_min_alt = CreateWindowExW(0, L"EDIT", jud_buf, WS_CHILD | WS_VISIBLE | WS_TABSTOP | ES_CENTER | ES_AUTOHSCROLL | ES_NUMBER, 0, 0, 0, 0, hContent, (HMENU)(INT_PTR)IDC_SET_EDIT_JUDDER_MIN_ALT, NULL, NULL);
            SetWindowSubclass(state->h_edit_judder_min_alt, EditCenteredSubclassProc, IDC_SET_EDIT_JUDDER_MIN_ALT, 0);
            SendMessageW(state->h_edit_judder_min_alt, WM_SETFONT, (WPARAM)f_ui_bold, TRUE);
            state->custom_judder_min_alt = g_settings_config.judder_min_alternations;

            // 5. Action Buttons Section
            state->h_btn_reset  = create_owner_button(hwnd, IDC_SET_BTN_RESET,  i18n::tr(i18n::StrId::ResetDefaults).data(), BtnStyle::SecondarySlate);
            state->h_btn_cancel = create_owner_button(hwnd, IDC_SET_BTN_CANCEL, i18n::tr(i18n::StrId::Cancel).data(),        BtnStyle::SecondarySlate);
            state->h_btn_save   = create_owner_button(hwnd, IDC_SET_BTN_SAVE,   i18n::tr(i18n::StrId::Save).data(),          BtnStyle::PrimaryEmerald);
            }

            if (!state->h_content || !state->h_hotkey_edit || !state->h_chk_sound || !state->h_chk_redact ||
                !state->h_chk_audio || !state->h_btn_save || !state->h_btn_cancel || !state->h_combo_pacing_profile) {
                OutputDebugStringA("[GUI] Error: Failed to allocate essential controls for Settings dialog.\n");
                return -1;
            }

            settings_dialog_apply_fonts(hwnd);
            layout_settings_controls(hwnd, state);
            update_settings_dependencies(state);

            HWND hwnd_tt = CreateWindowExW(WS_EX_TOPMOST, TOOLTIPS_CLASSW, NULL,
                                           WS_POPUP | TTS_NOPREFIX | TTS_ALWAYSTIP,
                                           CW_USEDEFAULT, CW_USEDEFAULT,
                                           CW_USEDEFAULT, CW_USEDEFAULT,
                                           hwnd, NULL, (HINSTANCE)GetWindowLongPtrW(hwnd, GWLP_HINSTANCE), NULL);
            if (hwnd_tt) {
                state->h_tooltip = hwnd_tt;
                SetWindowPos(hwnd_tt, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
                SendMessageW(hwnd_tt, TTM_SETMAXTIPWIDTH, 0, static_cast<LPARAM>(scale_px(360, state->dpi)));
                auto add_hwnd_tool = [&](HWND hCtrl, const wchar_t* tip_text) {
                    if (!hCtrl || !tip_text) return;
                    TOOLINFOW ti{};
                    ti.cbSize = sizeof(ti);
                    ti.uFlags = TTF_SUBCLASS | TTF_IDISHWND;
                    ti.hwnd = hContent;
                    ti.uId = reinterpret_cast<UINT_PTR>(hCtrl);
                    ti.lpszText = const_cast<LPWSTR>(tip_text);
                    SendMessageW(hwnd_tt, TTM_ADDTOOLW, 0, reinterpret_cast<LPARAM>(&ti));
                };

                add_hwnd_tool(state->h_combo_buffer,       i18n::tr(i18n::StrId::SettingsTipBuffer).data());
                add_hwnd_tool(state->h_combo_tier,         i18n::tr(i18n::StrId::SettingsTipTier).data());
                add_hwnd_tool(state->h_chk_prewarm,        i18n::tr(i18n::StrId::SettingsPrewarmEtwHint).data());
                add_hwnd_tool(state->h_combo_language,     i18n::tr(i18n::StrId::SettingsLanguageHint).data());
                add_hwnd_tool(state->h_edit_dpc,           i18n::tr(i18n::StrId::SettingsTipDpc).data());
                add_hwnd_tool(state->h_edit_isr,           i18n::tr(i18n::StrId::SettingsTipIsr).data());
                add_hwnd_tool(state->h_edit_disk,          i18n::tr(i18n::StrId::SettingsTipDisk).data());
                add_hwnd_tool(state->h_edit_cswitch,       i18n::tr(i18n::StrId::SettingsTipCswitch).data());
                add_hwnd_tool(state->h_edit_smi,           i18n::tr(i18n::StrId::SettingsTipSmi).data());
                add_hwnd_tool(state->h_edit_mem_alloc,     i18n::tr(i18n::StrId::SettingsTipMemAlloc).data());
                add_hwnd_tool(state->h_edit_mem_trim,      i18n::tr(i18n::StrId::SettingsTipMemTrim).data());
                add_hwnd_tool(state->h_edit_mem_phys,      i18n::tr(i18n::StrId::SettingsTipMemPhys).data());
                add_hwnd_tool(state->h_edit_d3d12_pso,     i18n::tr(i18n::StrId::SettingsTipD3d12Pso).data());
                add_hwnd_tool(state->h_edit_vram_demoted,  i18n::tr(i18n::StrId::SettingsTipVramDemoted).data());
                add_hwnd_tool(state->h_edit_spike_mult,    i18n::tr(i18n::StrId::SettingsTipSpikeMult).data());
                add_hwnd_tool(state->h_edit_min_delta,     i18n::tr(i18n::StrId::SettingsTipMinDelta).data());
                add_hwnd_tool(state->h_edit_judder_min_alt,i18n::tr(i18n::StrId::SettingsTipJudderAlt).data());
                add_hwnd_tool(state->h_chk_sound,          i18n::tr(i18n::StrId::SettingsTipSound).data());
                add_hwnd_tool(state->h_chk_redact,         i18n::tr(i18n::StrId::SettingsTipRedact).data());
                add_hwnd_tool(state->h_chk_audio,          i18n::tr(i18n::StrId::SettingsTipAudio).data());
                add_hwnd_tool(state->h_chk_osd,            i18n::tr(i18n::StrId::SettingsTipOsd).data());
            }

            if (state && state->h_content) {
                EnumChildWindows(state->h_content, [](HWND child, LPARAM) -> BOOL {
                    SetPropW(child, L"OnCard", reinterpret_cast<HANDLE>(1));
                    return TRUE;
                }, 0);
            }

            return 0;
        }

        case WM_SIZE: {
            layout_settings_controls(hwnd, state);
            InvalidateRect(hwnd, NULL, TRUE);
            return 0;
        }

        case WM_MOUSEWHEEL: {
            if (state && state->h_content && state->max_scroll_y > 0) {
                return SendMessageW(state->h_content, WM_MOUSEWHEEL, wParam, lParam);
            }
            break;
        }

        case WM_LBUTTONDOWN: {
            SetFocus(hwnd);
            POINT pt = { static_cast<LONG>(static_cast<short>(LOWORD(lParam))), static_cast<LONG>(static_cast<short>(HIWORD(lParam))) };
            if (state && PtInRect(&state->rc_lbl_adv, pt)) {
                toggle_advanced_settings(hwnd, state);
            }
            break;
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
            HBRUSH old_br = static_cast<HBRUSH>(SelectObject(mem_dc, g_theme.br_card));
            HPEN old_pen = static_cast<HPEN>(SelectObject(mem_dc, g_theme.pen_card_border));
            HFONT old_font = static_cast<HFONT>(GetCurrentObject(mem_dc, OBJ_FONT));

            FillRect(mem_dc, &client_rc, g_theme.br_bg);
            SetBkMode(mem_dc, TRANSPARENT);

            if (state) {
                // Footer: Advanced unlock label
                SelectObject(mem_dc, state->font_ui_bold ? state->font_ui_bold : g_font_ui_bold);
                SetTextColor(mem_dc, COLOR_TEXT_LABEL);
                DrawTextW(mem_dc, i18n::tr(i18n::StrId::SettingsUnlockAdvanced).data(), -1, &state->rc_lbl_adv, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
            }

            mem_dc.blit();
            SelectObject(mem_dc, old_br);
            SelectObject(mem_dc, old_pen);
            SelectObject(mem_dc, old_font);

            EndPaint(hwnd, &ps);
            return 0;
        }

        case WM_CTLCOLORSTATIC: {
            HDC hdcStatic = (HDC)wParam;
            HWND hCtl = (HWND)lParam;
            if (state && hCtl == state->h_chk_advanced) {
                SetBkColor(hdcStatic, COLOR_BG);
                SetTextColor(hdcStatic, COLOR_TEXT_LABEL);
                return (LRESULT)g_theme.br_bg;
            }
            if (state && hCtl == state->h_lbl_profile_hint) {
                SetBkColor(hdcStatic, COLOR_CARD_BG);
                SetTextColor(hdcStatic, COLOR_TEXT_MUTED);
                return (LRESULT)g_theme.br_card;
            }

            if (state && hCtl == state->h_hotkey_edit) {
                SetBkColor(hdcStatic, COLOR_INPUT_BG);
                SetTextColor(hdcStatic, IsWindowEnabled(hCtl) ? COLOR_TEXT_BRIGHT : COLOR_TEXT_MUTED);
                return (LRESULT)g_theme.br_input;
            }

            wchar_t cls_name[32]{};
            GetClassNameW(hCtl, cls_name, 32);
            if (_wcsicmp(cls_name, L"EDIT") == 0) {
                SetBkColor(hdcStatic, COLOR_INPUT_BG);
                SetTextColor(hdcStatic, COLOR_TEXT_MUTED);
                return (LRESULT)g_theme.br_input;
            }

            SetBkColor(hdcStatic, COLOR_CARD_BG);
            SetTextColor(hdcStatic, COLOR_TEXT_PRI);
            return (LRESULT)g_theme.br_card;
        }

        case WM_CTLCOLOREDIT: {
            HDC hdcEdit = (HDC)wParam;
            HWND hCtl = (HWND)lParam;
            SetBkColor(hdcEdit, COLOR_INPUT_BG);
            if (!IsWindowEnabled(hCtl)) {
                SetTextColor(hdcEdit, COLOR_TEXT_MUTED);
            } else {
                SetTextColor(hdcEdit, COLOR_TEXT_BRIGHT);
            }
            return (LRESULT)g_theme.br_input;
        }

        case WM_CTLCOLORLISTBOX: {
            HDC hdcListBox = (HDC)wParam;
            SetBkColor(hdcListBox, COLOR_INPUT_BG);
            SetTextColor(hdcListBox, COLOR_TEXT_PRI);
            return (LRESULT)g_theme.br_input;
        }

        case WM_CTLCOLORBTN: {
            HWND hCtl = (HWND)lParam;
            SetBkMode((HDC)wParam, TRANSPARENT);
            if (state && hCtl == state->h_chk_advanced) {
                return (LRESULT)g_theme.br_bg;
            }
            return (LRESULT)g_theme.br_card;
        }

        case WM_DPICHANGED: {
            UINT new_dpi = LOWORD(wParam);
            if (new_dpi == 0) new_dpi = 96;
            if (state) {
                state->dpi = new_dpi;
                SettingsDialogFonts old_fonts{ state->font_ui, state->font_ui_bold, state->font_ui_sm_bold };
                SettingsDialogFonts new_fonts = create_settings_dialog_fonts(new_dpi);
                state->font_ui_scale = g_ui_scale;
                state->font_ui = new_fonts.ui;
                state->font_ui_bold = new_fonts.ui_bold;
                state->font_ui_sm_bold = new_fonts.ui_sm_bold;
                settings_dialog_apply_fonts(hwnd);
                destroy_settings_dialog_fonts(old_fonts);
                if (state->h_tooltip) {
                    SendMessageW(state->h_tooltip, TTM_SETMAXTIPWIDTH, 0, static_cast<LPARAM>(scale_px(360, state->dpi)));
                }
            }
            const RECT* prcNewWindow = reinterpret_cast<const RECT*>(lParam);
            SetWindowPos(hwnd, NULL,
                prcNewWindow->left,
                prcNewWindow->top,
                prcNewWindow->right - prcNewWindow->left,
                prcNewWindow->bottom - prcNewWindow->top,
                SWP_NOZORDER | SWP_NOACTIVATE);
            layout_settings_controls(hwnd, state);
            InvalidateRect(hwnd, NULL, TRUE);
            return 0;
        }

        case WM_COMMAND: {
            if (HIWORD(wParam) == CBN_DROPDOWN) {
                HWND h_combo = (HWND)lParam;
                apply_combo_popup_border(h_combo, COLOR_TEXT_LABEL);
                return 0;
            }

            int wmId = LOWORD(wParam);

            if (wmId == IDC_SET_CHK_ADVANCED) {
                toggle_advanced_settings(hwnd, state);
                return 0;
            }

            if (wmId == IDC_SET_COMBO_PRESET && HIWORD(wParam) == CBN_SELCHANGE) {
                int sel = static_cast<int>(SendMessageW(state->h_combo_preset, CB_GETCURSEL, 0, 0));
                DetectionPreset p = DetectionPreset::BALANCED;
                if (sel == 1) p = DetectionPreset::COMPETITIVE;
                else if (sel == 2) p = DetectionPreset::CONSERVATIVE;
                else if (sel == 3) p = DetectionPreset::FORENSIC;
                else if (sel == 4) p = DetectionPreset::CUSTOM;

                const DetectionPreset prev_preset = state->current_preset;
                state->current_preset = p;
                if (p != DetectionPreset::CUSTOM) {
                    TriggerConfig tc;
                    GuiConfig gc;
                    apply_detection_preset(p, tc, gc);

                    state->current_profile = gc.pacing_profile;
                    state->previous_preset = gc.pacing_profile;
                    state->min_report_severity = gc.min_report_severity;
                    state->judder_swing_ratio = gc.judder_swing_ratio;
                    state->dwm_min_missed_vblanks = gc.dwm_min_missed_vblanks;
                    state->kernel_frame_stall_min_missed_vblanks = gc.kernel_frame_stall_min_missed_vblanks;
                    state->custom_spike_mult = gc.spike_multiplier;
                    state->custom_min_delta = gc.min_spike_delta_ms;
                    state->custom_judder_min_alt = gc.judder_min_alternations;
                    SendMessageW(state->h_combo_pacing_profile, CB_SETCURSEL, profile_to_combo_index(gc.pacing_profile), 0);

                    apply_profile_edit_texts(state, gc.pacing_profile);
                    SetWindowTextW(state->h_edit_judder_min_alt, std::to_wstring(gc.judder_min_alternations).c_str());
                } else {
                    if (!state->advanced_unlocked) {
                        int res = show_centered_message_box(hwnd,
                            i18n::tr(i18n::StrId::SettingsSafeguardCustomPresetBody).data(),
                            i18n::tr(i18n::StrId::SettingsSafeguardTitle).data(),
                            MB_YESNO | MB_ICONWARNING | MB_DEFBUTTON2);
                        if (!IsWindow(hwnd)) return 0;
                        state = reinterpret_cast<SettingsDialogState*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
                        if (!state) return 0;
                        if (res == IDYES) {
                            state->advanced_unlocked = true;
                            SendMessageW(state->h_chk_advanced, BM_SETCHECK, BST_CHECKED, 0);
                        } else {
                            state->current_preset = prev_preset;
                            SendMessageW(state->h_combo_preset, CB_SETCURSEL, static_cast<WPARAM>(prev_preset), 0);
                            return 0;
                        }
                    }
                    state->current_profile = PacingProfile::CUSTOM;
                    SendMessageW(state->h_combo_pacing_profile, CB_SETCURSEL, 3, 0);
                    apply_profile_edit_texts(state, PacingProfile::CUSTOM);
                    SetWindowTextW(state->h_edit_judder_min_alt, std::to_wstring(state->custom_judder_min_alt).c_str());
                }
                update_settings_dependencies(state);
                if (state->h_content) InvalidateRect(state->h_content, NULL, TRUE);
                InvalidateRect(hwnd, NULL, TRUE);
                return 0;
            }

            if (wmId == IDC_SET_COMBO_TRIG_MODE && HIWORD(wParam) == CBN_SELCHANGE) {
                update_settings_dependencies(state);
                if (state->h_content) InvalidateRect(state->h_content, NULL, TRUE);
                InvalidateRect(hwnd, NULL, TRUE);
                return 0;
            }

            if (wmId == IDC_SET_COMBO_PACING_PROFILE && HIWORD(wParam) == CBN_SELCHANGE) {
                int sel = static_cast<int>(SendMessageW(state->h_combo_pacing_profile, CB_GETCURSEL, 0, 0));
                PacingProfile new_profile = combo_index_to_profile(sel);

                if (new_profile == PacingProfile::CUSTOM) {
                    const DetectionPreset prev_preset = state->current_preset;
                    if (!state->advanced_unlocked) {
                        int res = show_centered_message_box(hwnd,
                            i18n::tr(i18n::StrId::SettingsSafeguardCustomProfileBody).data(),
                            i18n::tr(i18n::StrId::SettingsSafeguardTitle).data(),
                            MB_YESNO | MB_ICONWARNING | MB_DEFBUTTON2);
                        if (!IsWindow(hwnd)) return 0;
                        state = reinterpret_cast<SettingsDialogState*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
                        if (!state) return 0;
                        if (res == IDYES) {
                            state->advanced_unlocked = true;
                            SendMessageW(state->h_chk_advanced, BM_SETCHECK, BST_CHECKED, 0);
                            state->current_preset = DetectionPreset::CUSTOM;
                            SendMessageW(state->h_combo_preset, CB_SETCURSEL, 4, 0);
                            state->current_profile = PacingProfile::CUSTOM;
                            apply_profile_edit_texts(state, PacingProfile::CUSTOM);
                            SetWindowTextW(state->h_edit_judder_min_alt, std::to_wstring(state->custom_judder_min_alt).c_str());
                        } else {
                            // Revert to previous preset and profile
                            state->current_preset = prev_preset;
                            SendMessageW(state->h_combo_preset, CB_SETCURSEL, static_cast<WPARAM>(prev_preset), 0);
                            SendMessageW(state->h_combo_pacing_profile, CB_SETCURSEL, profile_to_combo_index(state->previous_preset), 0);
                            state->current_profile = state->previous_preset;
                        }
                    } else {
                        state->current_preset = DetectionPreset::CUSTOM;
                        SendMessageW(state->h_combo_preset, CB_SETCURSEL, 4, 0);
                        state->current_profile = PacingProfile::CUSTOM;
                        apply_profile_edit_texts(state, PacingProfile::CUSTOM);
                        SetWindowTextW(state->h_edit_judder_min_alt, std::to_wstring(state->custom_judder_min_alt).c_str());
                    }
                } else {
                    // Non-custom profile selected: check if it diverges from current preset
                    TriggerConfig exp_tc;
                    GuiConfig exp_gc;
                    apply_detection_preset(state->current_preset, exp_tc, exp_gc);
                    if (state->current_preset != DetectionPreset::CUSTOM && exp_gc.pacing_profile != new_profile) {
                        state->current_preset = DetectionPreset::CUSTOM;
                        SendMessageW(state->h_combo_preset, CB_SETCURSEL, 4, 0);
                    }

                    if (state->current_profile == PacingProfile::CUSTOM) {
                        wchar_t cbuf[64]{};
                        GetWindowTextW(state->h_edit_spike_mult, cbuf, 64);
                        std::wstring w_sm(cbuf); std::replace(w_sm.begin(), w_sm.end(), L',', L'.');
                        double v_sm = _wtof(w_sm.c_str());
                        if (v_sm >= 1.2 && v_sm <= 10.0) state->custom_spike_mult = v_sm;

                        GetWindowTextW(state->h_edit_min_delta, cbuf, 64);
                        std::wstring w_md(cbuf); std::replace(w_md.begin(), w_md.end(), L',', L'.');
                        double v_md = _wtof(w_md.c_str());
                        if (v_md >= 1.0 && v_md <= 50.0) state->custom_min_delta = v_md;

                        GetWindowTextW(state->h_edit_judder_min_alt, cbuf, 64);
                        int v_j = _wtoi(cbuf);
                        if (v_j >= 1 && v_j <= 50) state->custom_judder_min_alt = static_cast<uint8_t>(v_j);
                    }
                    state->previous_preset = new_profile;
                    state->current_profile = new_profile;
                    apply_profile_edit_texts(state, new_profile);
                    if (state->current_preset != DetectionPreset::CUSTOM) {
                        TriggerConfig dummy_tc;
                        GuiConfig cur_gc;
                        apply_detection_preset(state->current_preset, dummy_tc, cur_gc);
                        SetWindowTextW(state->h_edit_judder_min_alt, std::to_wstring(cur_gc.judder_min_alternations).c_str());
                    }
                }
                update_settings_dependencies(state);
                if (state->h_content) InvalidateRect(state->h_content, NULL, TRUE);
                InvalidateRect(hwnd, NULL, TRUE);
                return 0;
            }

            if (wmId == IDC_SET_EDIT_TARGET_FPS && HIWORD(wParam) == EN_CHANGE) {
                if (state->h_content) InvalidateRect(state->h_content, NULL, FALSE);
                InvalidateRect(hwnd, NULL, FALSE);
                return 0;
            }

            if (wmId == IDC_SET_EDIT_SMI && HIWORD(wParam) == EN_CHANGE) {
                if (!state->suppress_change_notification) {
                    state->smi_edited_by_user = true;
                }
                if (state->h_content) InvalidateRect(state->h_content, NULL, FALSE);
                InvalidateRect(hwnd, NULL, FALSE);
                return 0;
            }

            if (wmId == IDC_SET_CHK_AUTO_SAVE || wmId == IDC_SET_CHK_OSD || wmId == IDC_SET_CHK_JUDDER) {
                update_settings_dependencies(state);
                if (state->h_content) InvalidateRect(state->h_content, NULL, TRUE);
                InvalidateRect(hwnd, NULL, TRUE);
                return 0;
            }

            if (wmId == IDC_SET_BTN_BROWSE_AUTO_SAVE) {
                IFileOpenDialog* pFileOpen = nullptr;
                HRESULT hr = CoCreateInstance(CLSID_FileOpenDialog, NULL, CLSCTX_ALL, IID_IFileOpenDialog, reinterpret_cast<void**>(&pFileOpen));
                if (SUCCEEDED(hr)) {
                    DWORD dwOptions = 0;
                    if (SUCCEEDED(pFileOpen->GetOptions(&dwOptions))) {
                        pFileOpen->SetOptions(dwOptions | FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM | FOS_PATHMUSTEXIST);
                    }
                    pFileOpen->SetTitle(i18n::tr(i18n::StrId::SettingsBrowseAutoSaveTitle).data());
                    if (SUCCEEDED(pFileOpen->Show(hwnd))) {
                        if (!IsWindow(hwnd)) {
                            pFileOpen->Release();
                            return 0;
                        }
                        state = reinterpret_cast<SettingsDialogState*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
                        if (!state) {
                            pFileOpen->Release();
                            return 0;
                        }
                        IShellItem* pItem = nullptr;
                        if (SUCCEEDED(pFileOpen->GetResult(&pItem))) {
                            PWSTR pszFilePath = nullptr;
                            if (SUCCEEDED(pItem->GetDisplayName(SIGDN_FILESYSPATH, &pszFilePath))) {
                                SetWindowTextW(state->h_edit_auto_save, pszFilePath);
                                SendMessageW(state->h_chk_auto_save, BM_SETCHECK, BST_CHECKED, 0);
                                update_settings_dependencies(state);
                                CoTaskMemFree(pszFilePath);
                            }
                            pItem->Release();
                        }
                    }
                    pFileOpen->Release();
                }
                return 0;
            }

            if (wmId == IDC_SET_BTN_RESET) {
                ScopedNotificationSuppressor suppress_guard(state->suppress_change_notification);
                state->defaults_reset = true;
                state->smi_threshold_manual = false;
                state->smi_edited_by_user = false;

                state->hotkey_vk = VK_F11;
                state->hotkey_mods = MOD_CONTROL;
                state->original_hotkey_vk = VK_F11;
                state->original_hotkey_mods = MOD_CONTROL;
                std::wstring hk_str = format_hotkey_display(state->hotkey_mods, state->hotkey_vk);
                SetWindowTextW(state->h_hotkey_edit, hk_str.c_str());

                SendMessageW(state->h_chk_sound, BM_SETCHECK, BST_CHECKED, 0);
                SendMessageW(state->h_chk_redact, BM_SETCHECK, BST_UNCHECKED, 0);
                SendMessageW(state->h_chk_audio, BM_SETCHECK, BST_CHECKED, 0);
                SendMessageW(state->h_chk_auto_save, BM_SETCHECK, BST_UNCHECKED, 0);
                SendMessageW(state->h_combo_auto_save_mode, CB_SETCURSEL, 0, 0);
                SetWindowTextW(state->h_edit_auto_save, L"");
                SendMessageW(state->h_chk_osd, BM_SETCHECK, BST_UNCHECKED, 0);
                SendMessageW(state->h_chk_transition_salience, BM_SETCHECK, BST_UNCHECKED, 0);
                SendMessageW(state->h_combo_osd_pos, CB_SETCURSEL, 0, 0);
                SendMessageW(state->h_combo_osd_severity, CB_SETCURSEL, 2, 0);
                state->osd_duration_ms = 3500;
                SendMessageW(state->h_combo_tier, CB_SETCURSEL, 0, 0);

                SetWindowTextW(state->h_edit_pre_win, L"250.0");
                SetWindowTextW(state->h_edit_post_win, L"30.0");
                SetWindowTextW(state->h_edit_cooldown, L"1000");
                SendMessageW(state->h_combo_buffer, CB_SETCURSEL, 2, 0);

                SetWindowTextW(state->h_edit_dpc, L"1000");
                SetWindowTextW(state->h_edit_isr, L"500");
                SetWindowTextW(state->h_edit_disk, L"20");
                SetWindowTextW(state->h_edit_cswitch, L"5");
                SetWindowTextW(state->h_edit_smi, L"33.3");
                SetWindowTextW(state->h_edit_mem_alloc, L"16");
                SetWindowTextW(state->h_edit_mem_trim, L"4");
                SetWindowTextW(state->h_edit_mem_phys, L"1000");
                SetWindowTextW(state->h_edit_d3d12_pso, L"5");
                SetWindowTextW(state->h_edit_vram_demoted, L"8");

                SendMessageW(state->h_combo_trig_mode, CB_SETCURSEL, 0, 0);

                SetWindowTextW(state->h_edit_target_fps, L"Auto");
                GuiConfig active_cfg = read_gui_config();
                state->target_pid = active_cfg.target_pid;
                state->detected_display = query_display_refresh_info(state->target_pid);

                state->current_preset = DetectionPreset::BALANCED;
                {
                    TriggerConfig def_tc;
                    GuiConfig def_gc;
                    apply_detection_preset(DetectionPreset::BALANCED, def_tc, def_gc);
                    state->min_report_severity = def_gc.min_report_severity;
                    state->judder_swing_ratio = def_gc.judder_swing_ratio;
                    state->dwm_min_missed_vblanks = def_gc.dwm_min_missed_vblanks;
                    state->kernel_frame_stall_min_missed_vblanks = def_gc.kernel_frame_stall_min_missed_vblanks;
                }
                SendMessageW(state->h_combo_preset, CB_SETCURSEL, 0, 0);
                state->current_profile = PacingProfile::AUTO_ADAPTIVE;
                state->previous_preset = PacingProfile::AUTO_ADAPTIVE;
                state->custom_spike_mult = 2.0;
                state->custom_min_delta = 4.0;
                SendMessageW(state->h_combo_pacing_profile, CB_SETCURSEL, 0, 0);
                SetWindowTextW(state->h_edit_spike_mult, L"Auto");
                SetWindowTextW(state->h_edit_min_delta, L"Auto");
                SetWindowTextW(state->h_edit_judder_min_alt, L"5");
                state->custom_judder_min_alt = 5;
                SendMessageW(state->h_chk_judder, BM_SETCHECK, BST_CHECKED, 0);

                SendMessageW(state->h_chk_advanced, BM_SETCHECK, BST_UNCHECKED, 0);
                if (state->h_chk_prewarm) {
                    SendMessageW(state->h_chk_prewarm, BM_SETCHECK, BST_CHECKED, 0);
                }
                SendMessageW(state->h_combo_ui_scale, CB_SETCURSEL, 0, 0);
                if (state->h_combo_language) {
                    SendMessageW(state->h_combo_language, CB_SETCURSEL, 0, 0);
                }
                state->advanced_unlocked = false;
                update_settings_dependencies(state);
                RedrawWindow(hwnd, NULL, NULL, RDW_INVALIDATE | RDW_ERASE | RDW_ALLCHILDREN | RDW_UPDATENOW);
                return 0;
            }

            if (wmId == IDC_SET_BTN_CANCEL || wmId == IDCANCEL) {
                dismiss_modal_dialog(hwnd);
                return 0;
            }

            if (wmId == IDC_SET_BTN_SAVE) {
                bool new_present_manual = state->defaults_reset ? false : g_settings_config.present_threshold_manual;
                double new_present_threshold_ms = state->defaults_reset ? stuttometer::DEFAULT_60HZ_VBLANK_MS : g_settings_config.present_threshold_ms;

                if (IsWindowEnabled(state->h_edit_target_fps)) {
                    wchar_t fps_raw_buf[64]{};
                    GetWindowTextW(state->h_edit_target_fps, fps_raw_buf, 64);
                    std::wstring w_fps_input(fps_raw_buf);
                    size_t start = w_fps_input.find_first_not_of(L" \t\r\n");
                    size_t end = w_fps_input.find_last_not_of(L" \t\r\n");
                    if (start == std::wstring::npos) {
                        w_fps_input.clear();
                    } else {
                        w_fps_input = w_fps_input.substr(start, end - start + 1);
                    }
                    std::replace(w_fps_input.begin(), w_fps_input.end(), L',', L'.');

                    if (w_fps_input.empty() || _wcsicmp(w_fps_input.c_str(), L"Auto") == 0) {
                        new_present_manual = false;
                        new_present_threshold_ms = stuttometer::DEFAULT_60HZ_VBLANK_MS;
                    } else {
                        wchar_t* end_ptr = nullptr;
                        _locale_t c_locale = get_cached_c_locale();
                        double v_fps = c_locale
                            ? _wcstod_l(w_fps_input.c_str(), &end_ptr, c_locale)
                            : wcstod(w_fps_input.c_str(), &end_ptr);
                        if (end_ptr == w_fps_input.c_str() || *end_ptr != L'\0' || std::isnan(v_fps) || std::isinf(v_fps) || v_fps < 10.0 || v_fps > 500.0) {
                            show_centered_message_box(hwnd, i18n::tr(i18n::StrId::SettingsInvalidTargetFps).data(), i18n::tr(i18n::StrId::SettingsInvalidValueTitle).data(), MB_OK | MB_ICONWARNING);
                            return 0;
                        }
                        new_present_manual = true;
                        new_present_threshold_ms = fps_to_present_threshold_ms(v_fps);
                    }
                }

                // Strictly validate enabled custom pacing / judder / SMI inputs before mutating g_settings_config
                double new_custom_spike_mult = g_settings_config.spike_multiplier;
                double new_custom_min_delta = g_settings_config.min_spike_delta_ms;
                uint8_t new_custom_judder_alt = g_settings_config.judder_min_alternations;
                double new_smi_threshold_ms = state->defaults_reset ? 33.3 : g_settings_config.smi_severity_threshold_ms;
                bool smi_parsed_ok = false;
                const bool effective_custom_preset =
                    (state->current_preset == DetectionPreset::CUSTOM || state->current_profile == PacingProfile::CUSTOM);
                {
                    _locale_t c_loc = get_cached_c_locale();
                    auto parse_strict_double = [c_loc](HWND h_edit, double min_v, double max_v, double& out_v) -> bool {
                        wchar_t buf[64]{};
                        if (GetWindowTextW(h_edit, buf, 64) <= 0) return false;
                        std::wstring s(buf);
                        size_t a = s.find_first_not_of(L" \t\r\n");
                        if (a == std::wstring::npos) return false;
                        size_t b = s.find_last_not_of(L" \t\r\n");
                        s = s.substr(a, b - a + 1);
                        std::replace(s.begin(), s.end(), L',', L'.');
                        wchar_t* end_p = nullptr;
                        const double v = c_loc ? _wcstod_l(s.c_str(), &end_p, c_loc) : wcstod(s.c_str(), &end_p);
                        if (end_p == s.c_str() || *end_p != L'\0' || std::isnan(v) || std::isinf(v) || v < min_v || v > max_v) {
                            return false;
                        }
                        out_v = v;
                        return true;
                    };
                    auto parse_strict_int = [c_loc](HWND h_edit, long long min_v, long long max_v, long long& out_v) -> bool {
                        wchar_t buf[64]{};
                        if (GetWindowTextW(h_edit, buf, 64) <= 0) return false;
                        std::wstring s(buf);
                        size_t a = s.find_first_not_of(L" \t\r\n");
                        if (a == std::wstring::npos) return false;
                        size_t b = s.find_last_not_of(L" \t\r\n");
                        s = s.substr(a, b - a + 1);
                        wchar_t* end_p = nullptr;
                        const long long v = c_loc ? _wcstoll_l(s.c_str(), &end_p, 10, c_loc) : wcstoll(s.c_str(), &end_p, 10);
                        if (end_p == s.c_str() || *end_p != L'\0' || v < min_v || v > max_v) {
                            return false;
                        }
                        out_v = v;
                        return true;
                    };

                    auto is_auto_text = [](HWND h_edit) -> bool {
                        if (!h_edit) return true;
                        wchar_t buf[64]{};
                        if (GetWindowTextW(h_edit, buf, 64) <= 0) return true;
                        std::wstring s(buf);
                        size_t a = s.find_first_not_of(L" \t\r\n");
                        if (a == std::wstring::npos) return true;
                        size_t b = s.find_last_not_of(L" \t\r\n");
                        s = s.substr(a, b - a + 1);
                        return _wcsicmp(s.c_str(), L"Auto") == 0;
                    };

                    if (state->current_profile == PacingProfile::CUSTOM) {
                        if (!is_auto_text(state->h_edit_spike_mult)) {
                            if (!parse_strict_double(state->h_edit_spike_mult, 1.2, 10.0, new_custom_spike_mult)) {
                                show_centered_message_box(hwnd, i18n::tr(i18n::StrId::SettingsInvalidSpikeMult).data(), i18n::tr(i18n::StrId::SettingsInvalidValueTitle).data(), MB_OK | MB_ICONWARNING);
                                return 0;
                            }
                        }
                        if (!is_auto_text(state->h_edit_min_delta)) {
                            if (!parse_strict_double(state->h_edit_min_delta, 1.0, 50.0, new_custom_min_delta)) {
                                show_centered_message_box(hwnd, i18n::tr(i18n::StrId::SettingsInvalidMinDelta).data(), i18n::tr(i18n::StrId::SettingsInvalidValueTitle).data(), MB_OK | MB_ICONWARNING);
                                return 0;
                            }
                        }
                    }
                    if (effective_custom_preset && !is_auto_text(state->h_edit_judder_min_alt)) {
                        long long parsed_alt = 0;
                        if (!parse_strict_int(state->h_edit_judder_min_alt, 1, 50, parsed_alt)) {
                            show_centered_message_box(hwnd, i18n::tr(i18n::StrId::SettingsInvalidJudderAlt).data(), i18n::tr(i18n::StrId::SettingsInvalidValueTitle).data(), MB_OK | MB_ICONWARNING);
                            return 0;
                        }
                        new_custom_judder_alt = static_cast<uint8_t>(parsed_alt);
                    }
                    if (!is_auto_text(state->h_edit_smi)) {
                        smi_parsed_ok = read_clamped_edit<double>(state->h_edit_smi, 10.0, 100.0, new_smi_threshold_ms);
                    }
                }

                const bool saved_adv_unlocked = state->advanced_unlocked;
                s_settings_saved = true;
                g_hotkey_vk = state->hotkey_vk;
                g_hotkey_mods = state->hotkey_mods;

                g_sound_cues_enabled = (SendMessageW(state->h_chk_sound, BM_GETCHECK, 0, 0) == BST_CHECKED);
                g_settings_config.redact = (SendMessageW(state->h_chk_redact, BM_GETCHECK, 0, 0) == BST_CHECKED);
                g_settings_config.enable_audio = (SendMessageW(state->h_chk_audio, BM_GETCHECK, 0, 0) == BST_CHECKED);
                g_settings_config.enable_osd = (SendMessageW(state->h_chk_osd, BM_GETCHECK, 0, 0) == BST_CHECKED);
                g_settings_config.osd_duration_ms = state->osd_duration_ms;
                int pos_sel = static_cast<int>(SendMessageW(state->h_combo_osd_pos, CB_GETCURSEL, 0, 0));
                if (pos_sel >= 0 && pos_sel <= 3) {
                    g_settings_config.osd_position = static_cast<OsdPosition>(pos_sel);
                }
                int osd_sev_sel = static_cast<int>(SendMessageW(state->h_combo_osd_severity, CB_GETCURSEL, 0, 0));
                if (osd_sev_sel >= 0 && osd_sev_sel <= 2) {
                    g_settings_config.min_osd_severity = static_cast<ReportSeverity>(osd_sev_sel);
                }

                bool auto_save_checked = (SendMessageW(state->h_chk_auto_save, BM_GETCHECK, 0, 0) == BST_CHECKED);
                int as_mode_sel = static_cast<int>(SendMessageW(state->h_combo_auto_save_mode, CB_GETCURSEL, 0, 0));
                g_settings_config.auto_save_mode = (as_mode_sel == 1)
                    ? AutoSaveMode::SESSION_BUNDLE
                    : AutoSaveMode::PER_TRIGGER;
                if (auto_save_checked) {
                    int len = GetWindowTextLengthW(state->h_edit_auto_save);
                    std::wstring dir_w;
                    if (len > 0) {
                        dir_w.resize(static_cast<size_t>(len) + 1, L'\0');
                        GetWindowTextW(state->h_edit_auto_save, dir_w.data(), len + 1);
                        dir_w.resize(static_cast<size_t>(len));
                        size_t first = dir_w.find_first_not_of(L" \t\r\n");
                        if (first == std::wstring::npos) {
                            dir_w.clear();
                        } else {
                            size_t last = dir_w.find_last_not_of(L" \t\r\n");
                            dir_w = dir_w.substr(first, last - first + 1);
                        }
                    }
                    if (dir_w.empty()) {
                        dir_w = resolve_default_reports_dir();
                    } else {
                        auto is_drive_root = [](const std::wstring& s) -> bool {
                            return s.size() == 3 && iswalpha(s[0]) && s[1] == L':' && (s[2] == L'\\' || s[2] == L'/');
                        };
                        while (!dir_w.empty() && (dir_w.back() == L'\\' || dir_w.back() == L'/') && !is_drive_root(dir_w)) {
                            dir_w.pop_back();
                        }
                    }
                    g_settings_config.output_dir = dir_w;
                } else {
                    g_settings_config.output_dir.clear();
                }

                int t_idx = static_cast<int>(SendMessageW(state->h_combo_tier, CB_GETCURSEL, 0, 0));
                if (t_idx == 1) g_settings_config.provider_tier = "full";
                else if (t_idx == 2) g_settings_config.provider_tier = "minimal";
                else g_settings_config.provider_tier = "standard";

                read_clamped_edit<double>  (state->h_edit_pre_win,       50.0,   1000.0,  g_settings_config.window_pre_ms);
                read_clamped_edit<double>  (state->h_edit_post_win,      0.0,    200.0,   g_settings_config.window_post_ms);
                read_clamped_edit<double>  (state->h_edit_cooldown,      100.0,  10000.0, g_settings_config.cooldown_ms);

                int b_sel = static_cast<int>(SendMessageW(state->h_combo_buffer, CB_GETCURSEL, 0, 0));
                LRESULT b_data = SendMessageW(state->h_combo_buffer, CB_GETITEMDATA, b_sel, 0);
                if (b_data >= MIN_BUFFER_SLOTS && b_data <= MAX_BUFFER_SLOTS) {
                    g_settings_config.buffer_slots = static_cast<uint32_t>(b_data);
                }

                {
                    uint32_t tmp = 0;
                    if (read_clamped_edit<uint32_t>(state->h_edit_dpc,          100u, 50000u, tmp)) g_settings_config.dpc_threshold_us = tmp;
                    if (read_clamped_edit<uint32_t>(state->h_edit_isr,          50u,  50000u, tmp)) g_settings_config.isr_threshold_us = tmp;
                    if (read_clamped_edit<uint32_t>(state->h_edit_disk,         1u,   1000u,  tmp)) g_settings_config.disk_threshold_ms = tmp;
                    if (read_clamped_edit<uint32_t>(state->h_edit_cswitch,      1u,   500u,   tmp)) g_settings_config.cswitch_preempt_ms = tmp;
                    g_settings_config.smi_severity_threshold_ms = new_smi_threshold_ms;
                    if (read_clamped_edit<uint32_t>(state->h_edit_mem_alloc,    1u,   1024u,  tmp)) g_settings_config.mem_alloc_threshold_mb = tmp;
                    if (read_clamped_edit<uint32_t>(state->h_edit_mem_trim,     1u,   1024u,  tmp)) g_settings_config.mem_trim_threshold_mb = tmp;
                    if (read_clamped_edit<uint32_t>(state->h_edit_mem_phys,     50u,  50000u, tmp)) g_settings_config.mem_physical_latency_us = tmp;
                    if (read_clamped_edit<uint32_t>(state->h_edit_d3d12_pso,    1u,   500u,   tmp)) g_settings_config.d3d12_pso_threshold_ms = tmp;
                    if (read_clamped_edit<uint32_t>(state->h_edit_vram_demoted, 1u,   1024u,  tmp)) g_settings_config.vram_demoted_threshold_mb = tmp;
                }

                int tm_idx = static_cast<int>(SendMessageW(state->h_combo_trig_mode, CB_GETCURSEL, 0, 0));
                if (tm_idx == 1) g_settings_config.frame_trigger_mode = FrameTriggerMode::DYNAMIC_ONLY;
                else if (tm_idx == 2) g_settings_config.frame_trigger_mode = FrameTriggerMode::STATIC_ONLY;
                else g_settings_config.frame_trigger_mode = FrameTriggerMode::HYBRID;

                g_settings_config.present_threshold_ms = new_present_threshold_ms;
                g_settings_config.present_threshold_manual = new_present_manual;
                if (state->smi_edited_by_user && smi_parsed_ok) {
                    g_settings_config.smi_threshold_manual = true;
                } else {
                    g_settings_config.smi_threshold_manual = state->smi_threshold_manual;
                }

                g_settings_config.detection_preset = state->current_preset;
                if (state->current_profile == PacingProfile::CUSTOM) {
                    g_settings_config.detection_preset = DetectionPreset::CUSTOM;
                }
                if (g_settings_config.detection_preset != DetectionPreset::CUSTOM) {
                    TriggerConfig dummy_tc;
                    apply_detection_preset(g_settings_config.detection_preset, dummy_tc, g_settings_config);
                } else {
                    g_settings_config.min_report_severity = state->min_report_severity;
                    g_settings_config.judder_swing_ratio = state->judder_swing_ratio;
                    g_settings_config.dwm_min_missed_vblanks = state->dwm_min_missed_vblanks;
                    g_settings_config.kernel_frame_stall_min_missed_vblanks = state->kernel_frame_stall_min_missed_vblanks;
                }

                g_settings_config.pacing_profile = state->current_profile;
                if (state->current_profile == PacingProfile::CUSTOM) {
                    g_settings_config.spike_multiplier = new_custom_spike_mult;
                    g_settings_config.min_spike_delta_ms = new_custom_min_delta;
                } else if (state->current_profile == PacingProfile::HIGH_REFRESH) {
                    g_settings_config.spike_multiplier = HIGH_REFRESH_SPIKE_MULTIPLIER;
                    g_settings_config.min_spike_delta_ms = HIGH_REFRESH_MIN_DELTA_MS;
                } else if (state->current_profile == PacingProfile::CONSERVATIVE) {
                    g_settings_config.spike_multiplier = CONSERVATIVE_SPIKE_MULTIPLIER;
                    g_settings_config.min_spike_delta_ms = CONSERVATIVE_MIN_DELTA_MS;
                } else {
                    g_settings_config.spike_multiplier = DEFAULT_SPIKE_MULTIPLIER;
                    g_settings_config.min_spike_delta_ms = DEFAULT_MIN_SPIKE_DELTA_MS;
                }
                if (g_settings_config.detection_preset == DetectionPreset::CUSTOM) {
                    g_settings_config.judder_min_alternations = new_custom_judder_alt;
                }

                g_settings_config.enable_judder_detection = (SendMessageW(state->h_chk_judder, BM_GETCHECK, 0, 0) == BST_CHECKED);
                g_settings_config.enable_transition_salience = (SendMessageW(state->h_chk_transition_salience, BM_GETCHECK, 0, 0) == BST_CHECKED);
                if (state->h_chk_prewarm) {
                    g_settings_config.prewarm_etw_sessions = (SendMessageW(state->h_chk_prewarm, BM_GETCHECK, 0, 0) == BST_CHECKED);
                }

                int scale_sel = static_cast<int>(SendMessageW(state->h_combo_ui_scale, CB_GETCURSEL, 0, 0));
                g_settings_config.ui_scale = (scale_sel == 2) ? 1.5 : ((scale_sel == 1) ? 1.25 : 1.0);

                if (state->h_combo_language) {
                    const i18n::UiLanguage prev_lang = i18n::active_language();
                    const int lang_sel = static_cast<int>(SendMessageW(state->h_combo_language, CB_GETCURSEL, 0, 0));
                    switch (lang_sel) {
                        case 1:  g_settings_config.ui_language = "en"; break;
                        case 2:  g_settings_config.ui_language = "ru"; break;
                        case 3:  g_settings_config.ui_language = "zh-CN"; break;
                        case 0:
                        default: g_settings_config.ui_language = "auto"; break;
                    }
                    const i18n::UiLanguage next_lang = i18n::apply_config_language(g_settings_config.ui_language);
                    if (next_lang != prev_lang && g_hwnd_main && IsWindow(g_hwnd_main)) {
                        PostMessageW(g_hwnd_main, WM_STUTTO_LANGUAGE_CHANGED, 0, 0);
                    }
                }

                if (g_hwnd_main && IsWindow(g_hwnd_main)) {
                    UnregisterHotKey(g_hwnd_main, ID_HOTKEY_TOGGLE_CAPTURE);
                    bool hotkey_conflict = false;
                    if (!RegisterHotKey(g_hwnd_main, ID_HOTKEY_TOGGLE_CAPTURE, g_hotkey_mods | MOD_NOREPEAT, g_hotkey_vk)) {
                        append_engine_log(L"[WARN] Hotkey " + format_hotkey_display(g_hotkey_mods, g_hotkey_vk) + L" is in use by another application.");
                        hotkey_conflict = true;
                    }

                    {
                        UINT main_dpi = GetDpiForWindow(g_hwnd_main);
                        if (main_dpi == 0) main_dpi = 96;
                        RECT work_area{};
                        HMONITOR hMon = MonitorFromWindow(g_hwnd_main, MONITOR_DEFAULTTONEAREST);
                        MONITORINFO mi{};
                        mi.cbSize = sizeof(mi);
                        if (hMon && GetMonitorInfoW(hMon, &mi)) {
                            work_area = mi.rcWork;
                        } else {
                            SystemParametersInfoW(SPI_GETWORKAREA, 0, &work_area, 0);
                        }
                        apply_effective_ui_scale(g_settings_config.ui_scale, main_dpi, work_area, MAIN_WINDOW_STYLE);
                        create_theme_fonts(main_dpi);
                        apply_fonts_to_main_controls();
                        g_osd_toast.hide();

                        RECT rc_outer = { 0, 0, scale_px(MAIN_BASE_CLIENT_W, main_dpi), scale_px(MAIN_BASE_CLIENT_H, main_dpi) };
                        DWORD dwStyle = static_cast<DWORD>(GetWindowLongPtrW(g_hwnd_main, GWL_STYLE));
                        DWORD dwExStyle = static_cast<DWORD>(GetWindowLongPtrW(g_hwnd_main, GWL_EXSTYLE));
                        AdjustWindowRectExForDpi(&rc_outer, dwStyle, FALSE, dwExStyle, main_dpi);
                        int win_w = rc_outer.right - rc_outer.left;
                        int win_h = rc_outer.bottom - rc_outer.top;

                        RECT rc_cur{};
                        GetWindowRect(g_hwnd_main, &rc_cur);
                        const int cur_w = rc_cur.right - rc_cur.left;
                        const int cur_h = rc_cur.bottom - rc_cur.top;
                        int pos_x = rc_cur.left;
                        int pos_y = rc_cur.top;
                        if (work_area.right > work_area.left && work_area.bottom > work_area.top) {
                            if (win_w != cur_w || win_h != cur_h) {
                                pos_x = work_area.left + ((work_area.right - work_area.left) - win_w) / 2;
                                pos_y = work_area.top + ((work_area.bottom - work_area.top) - win_h) / 2;
                            }
                            if (pos_x + win_w > work_area.right)  pos_x = work_area.right - win_w;
                            if (pos_y + win_h > work_area.bottom) pos_y = work_area.bottom - win_h;
                            if (pos_x < work_area.left) pos_x = work_area.left;
                            if (pos_y < work_area.top)  pos_y = work_area.top;
                        }
                        SetWindowPos(g_hwnd_main, NULL, pos_x, pos_y, win_w, win_h, SWP_NOZORDER | SWP_NOACTIVATE);

                        update_metrics_text();
                        relayout_main_window();
                        if (g_h_list_stutters) InvalidateRect(g_h_list_stutters, NULL, TRUE);
                        InvalidateRect(g_hwnd_main, NULL, TRUE);
                    }

                    g_advanced_unlocked = saved_adv_unlocked;
                    save_user_settings();

                    if (hotkey_conflict && IsWindow(hwnd)) {
                        const std::wstring msg = i18n::tr_fmt(i18n::StrId::SettingsHotkeyConflictBodyFmt, { format_hotkey_display(g_hotkey_mods, g_hotkey_vk) });
                        show_centered_message_box(hwnd, msg.c_str(), i18n::tr(i18n::StrId::SettingsHotkeyConflictTitle).data(), MB_OK | MB_ICONWARNING);
                        if (!IsWindow(hwnd)) return 0;
                    }
                    dismiss_modal_dialog(hwnd);
                    return 0;
                }

                g_advanced_unlocked = saved_adv_unlocked;
                save_user_settings();
                dismiss_modal_dialog(hwnd);
                return 0;
            }
            break;
        }

        case WM_NCDESTROY: {
            g_h_settings_dlg = nullptr;
            if (state) {
                SettingsDialogFonts fonts{ state->font_ui, state->font_ui_bold, state->font_ui_sm_bold };
                destroy_settings_dialog_fonts(fonts);
                state->font_ui = nullptr;
                state->font_ui_bold = nullptr;
                state->font_ui_sm_bold = nullptr;
                delete state;
                SetWindowLongPtrW(hwnd, GWLP_USERDATA, 0);
            }
            break;
        }
    }
    return DefWindowProcW(hwnd, uMsg, wParam, lParam);
}

static std::atomic<bool> s_settings_dialog_open{false};

void ShowSettingsDialog(HWND hParent) {
    if (!hParent || !IsWindow(hParent)) return;

    bool expected = false;
    if (!s_settings_dialog_open.compare_exchange_strong(expected, true)) {
        return;
    }
    struct DialogOpenGuard {
        ~DialogOpenGuard() noexcept {
            s_settings_dialog_open.store(false, std::memory_order_release);
        }
    } dialog_open_guard;

    // Temporarily unregister global hotkey while settings dialog is active to allow re-assignment
    UnregisterHotKey(hParent, ID_HOTKEY_TOGGLE_CAPTURE);
    s_settings_saved = false;

    HINSTANCE hInstance = (HINSTANCE)GetWindowLongPtrW(hParent, GWLP_HINSTANCE);

    static bool s_class_registered = false;
    register_window_class_once(s_class_registered, L"StuttometerSettingsWindowClass", SettingsWindowProc, hInstance);
    static bool s_content_class_registered = false;
    register_window_class_once(s_content_class_registered, L"StuttometerSettingsContentClass", SettingsContentWindowProc, hInstance);

    const DWORD dwStyle = WS_POPUP | WS_CAPTION | WS_SYSMENU | WS_CLIPCHILDREN | WS_CLIPSIBLINGS;
    const DWORD dwExStyle = WS_EX_DLGMODALFRAME;
    const RECT rc = compute_centered_dialog_rect(hParent, 960, 620, dwStyle, dwExStyle);

    HWND hSettingsDlg = CreateWindowExW(
        dwExStyle,
        L"StuttometerSettingsWindowClass",
        i18n::tr(i18n::StrId::SettingsWindowTitle).data(),
        dwStyle,
        rc.left, rc.top,
        rc.right - rc.left, rc.bottom - rc.top,
        hParent, NULL, hInstance, NULL
    );

    if (!hSettingsDlg) {
        if (!RegisterHotKey(hParent, ID_HOTKEY_TOGGLE_CAPTURE, g_hotkey_mods | MOD_NOREPEAT, g_hotkey_vk)) {
            append_engine_log(L"[WARN] Hotkey " + format_hotkey_display(g_hotkey_mods, g_hotkey_vk) + L" is in use by another application.");
        }
        return;
    }
    g_h_settings_dlg = hSettingsDlg;

    const auto quit_code = run_modal_message_loop(hSettingsDlg, hParent);

    if (!quit_code.has_value() && hParent && IsWindow(hParent)) {
        UINT parent_dpi = GetDpiForWindow(hParent);
        if (parent_dpi == 0) parent_dpi = 96;
        if (g_current_dpi != parent_dpi) {
            create_theme_fonts(parent_dpi);
            apply_fonts_to_main_controls();
        }

        if (!s_settings_saved) {
            UnregisterHotKey(hParent, ID_HOTKEY_TOGGLE_CAPTURE);
            if (!RegisterHotKey(hParent, ID_HOTKEY_TOGGLE_CAPTURE, g_hotkey_mods | MOD_NOREPEAT, g_hotkey_vk)) {
                append_engine_log(L"[WARN] Hotkey " + format_hotkey_display(g_hotkey_mods, g_hotkey_vk) + L" is in use by another application.");
            }
            update_metrics_text();
            if (g_h_list_stutters) InvalidateRect(g_h_list_stutters, NULL, TRUE);
            InvalidateRect(hParent, NULL, TRUE);
        }
    }

    if (quit_code.has_value()) {
        PostQuitMessage(*quit_code);
    }
}


void settings_dialog_apply_fonts(HWND hDlg) {
    if (!hDlg || !IsWindow(hDlg)) return;
    auto* state = reinterpret_cast<SettingsDialogState*>(GetWindowLongPtrW(hDlg, GWLP_USERDATA));
    if (!state) return;

    const UINT dpi = state->dpi;
    SettingsDialogFonts old_fonts{};
    bool recreated_fonts = false;
    if (std::abs(state->font_ui_scale - g_ui_scale) > 1e-6) {
        old_fonts = { state->font_ui, state->font_ui_bold, state->font_ui_sm_bold };
        SettingsDialogFonts new_fonts = create_settings_dialog_fonts(dpi);
        state->font_ui = new_fonts.ui;
        state->font_ui_bold = new_fonts.ui_bold;
        state->font_ui_sm_bold = new_fonts.ui_sm_bold;
        state->font_ui_scale = g_ui_scale;
        recreated_fonts = true;
    }

    HFONT f_ui = state->font_ui ? state->font_ui : g_font_ui;
    HFONT f_ui_bold = state->font_ui_bold ? state->font_ui_bold : g_font_ui_bold;

    struct FontEntry { HWND* handle; HFONT font; bool is_combo; };
    const FontEntry entries[] = {
        { &state->h_hotkey_edit,          f_ui_bold, false },
        { &state->h_combo_ui_scale,       f_ui,      true  },
        { &state->h_combo_language,       f_ui,      true  },
        { &state->h_chk_sound,            f_ui,      false },
        { &state->h_chk_redact,           f_ui,      false },
        { &state->h_chk_audio,            f_ui,      false },
        { &state->h_chk_auto_save,        f_ui,      false },
        { &state->h_combo_auto_save_mode, f_ui,      true  },
        { &state->h_edit_auto_save,       f_ui,      false },
        { &state->h_btn_browse_auto_save, f_ui_bold, false },
        { &state->h_chk_osd,              f_ui,      false },
        { &state->h_combo_osd_pos,        f_ui,      true  },
        { &state->h_combo_osd_severity,   f_ui,      true  },
        { &state->h_chk_advanced,         f_ui,      false },
        { &state->h_combo_tier,           f_ui,      true  },
        { &state->h_edit_pre_win,         f_ui_bold, false },
        { &state->h_edit_post_win,        f_ui_bold, false },
        { &state->h_edit_cooldown,        f_ui_bold, false },
        { &state->h_combo_buffer,         f_ui,      true  },
        { &state->h_chk_prewarm,          f_ui,      false },
        { &state->h_edit_dpc,             f_ui_bold, false },
        { &state->h_edit_isr,             f_ui_bold, false },
        { &state->h_edit_disk,            f_ui_bold, false },
        { &state->h_edit_cswitch,         f_ui_bold, false },
        { &state->h_edit_smi,             f_ui_bold, false },
        { &state->h_edit_mem_alloc,       f_ui_bold, false },
        { &state->h_edit_mem_trim,        f_ui_bold, false },
        { &state->h_edit_mem_phys,        f_ui_bold, false },
        { &state->h_edit_d3d12_pso,       f_ui_bold, false },
        { &state->h_edit_vram_demoted,    f_ui_bold, false },
        { &state->h_combo_preset,         f_ui,      true  },
        { &state->h_combo_trig_mode,      f_ui,      true  },
        { &state->h_combo_pacing_profile, f_ui,      true  }, // FIXED: Now scaled on DPI change
        { &state->h_edit_target_fps,      f_ui_bold, false },
        { &state->h_edit_spike_mult,      f_ui_bold, false },
        { &state->h_edit_min_delta,       f_ui_bold, false },
        { &state->h_lbl_profile_hint,     f_ui,      false },
        { &state->h_chk_judder,               f_ui,      false },
        { &state->h_chk_transition_salience,  f_ui,      false },
        { &state->h_edit_judder_min_alt,      f_ui_bold, false },
        { &state->h_btn_reset,            f_ui_bold, false },
        { &state->h_btn_cancel,           f_ui_bold, false },
        { &state->h_btn_save,             f_ui_bold, false },
    };

    for (const auto& e : entries) {
        if (*e.handle) {
            SendMessageW(*e.handle, WM_SETFONT, (WPARAM)e.font, TRUE);
            if (e.is_combo) {
                SendMessageW(*e.handle, CB_SETITEMHEIGHT, (WPARAM)-1, (LPARAM)scale_px(20, dpi));
                SendMessageW(*e.handle, CB_SETITEMHEIGHT, (WPARAM)0,  (LPARAM)scale_px(22, dpi));
            }
        }
    }

    if (recreated_fonts) {
        destroy_settings_dialog_fonts(old_fonts);
    }
}

} // namespace stuttometer::gui
