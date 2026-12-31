#pragma once

#include <cstdint>
#include <string>
#include <nlohmann/json.hpp>
#include <stuttometer/frame_pacing_tracker.hpp>
#include <stuttometer/constants.hpp>

namespace stuttometer {

enum class DetectionPreset : uint8_t {
    BALANCED     = 0,
    COMPETITIVE  = 1,
    CONSERVATIVE = 2,
    FORENSIC     = 3,
    CUSTOM       = 4
};

inline std::string_view detection_preset_to_string(DetectionPreset p) noexcept {
    switch (p) {
        case DetectionPreset::BALANCED:     return "balanced";
        case DetectionPreset::COMPETITIVE:  return "competitive";
        case DetectionPreset::CONSERVATIVE: return "conservative";
        case DetectionPreset::FORENSIC:     return "forensic";
        case DetectionPreset::CUSTOM:       return "custom";
    }
    return "balanced";
}

inline DetectionPreset detection_preset_from_string(std::string_view s) noexcept {
    if (s == "balanced")     return DetectionPreset::BALANCED;
    if (s == "competitive")  return DetectionPreset::COMPETITIVE;
    if (s == "conservative") return DetectionPreset::CONSERVATIVE;
    if (s == "forensic")     return DetectionPreset::FORENSIC;
    if (s == "custom")       return DetectionPreset::CUSTOM;
    return DetectionPreset::BALANCED;
}

enum class OsdPosition : uint32_t {
    TOP_RIGHT = 0,
    BOTTOM_RIGHT = 1,
    TOP_LEFT = 2,
    BOTTOM_LEFT = 3
};

enum class AutoSaveMode : uint8_t {
    PER_TRIGGER = 0,
    SESSION_BUNDLE = 1
};

struct TriggerConfig;

inline constexpr int CURRENT_SETTINGS_VERSION = 6;

struct GuiConfig {
    // Detection Preset & Severity Gate
    DetectionPreset detection_preset{DetectionPreset::BALANCED};
    ReportSeverity  min_report_severity{ReportSeverity::WARNING};
    ReportSeverity  min_osd_severity{ReportSeverity::DANGER};
    ReportSeverity  list_severity_filter{ReportSeverity::WARNING};
    uint8_t         dwm_min_missed_vblanks{2};
    uint8_t         kernel_frame_stall_min_missed_vblanks{2};

    // Window & Timing
    double window_pre_ms{250.0};
    double window_post_ms{30.0};
    double present_threshold_ms{DEFAULT_60HZ_VBLANK_MS};
    double cooldown_ms{1000.0};
    bool enable_audio{true};
    std::string provider_tier{"standard"};
    uint32_t buffer_slots{DEFAULT_BUFFER_SLOTS};

    // Correlation Diagnostic Thresholds
    uint32_t dpc_threshold_us{1000};
    uint32_t isr_threshold_us{500};
    uint32_t disk_threshold_ms{20};
    uint32_t cswitch_preempt_ms{5};
    double smi_severity_threshold_ms{33.3};
    uint32_t d3d12_pso_threshold_ms{5};
    uint32_t vram_demoted_threshold_mb{8};
    uint32_t mem_alloc_threshold_mb{16};
    uint32_t mem_trim_threshold_mb{4};
    uint32_t mem_physical_latency_us{1000};

    // Session Filters & Redaction & Auto-Save
    uint32_t target_pid{0};
    std::string target_process_name;
    std::string browsed_target_process_name;
    bool redact{false};
    std::wstring output_dir;
    AutoSaveMode auto_save_mode{AutoSaveMode::PER_TRIGGER};

    // Frame Pacing & Dynamic Relative Trigger configuration
    FrameTriggerMode frame_trigger_mode{FrameTriggerMode::HYBRID};
    PacingProfile pacing_profile{PacingProfile::AUTO_ADAPTIVE};
    double spike_multiplier{2.0};
    double min_spike_delta_ms{4.0};
    bool enable_judder_detection{true};
    double judder_swing_ratio{0.50};
    uint8_t judder_min_alternations{5};
    bool enable_transition_salience{false};

    // In-Game OSD Toast Configuration
    bool enable_osd{false};
    uint32_t osd_duration_ms{3500};
    OsdPosition osd_position{OsdPosition::TOP_RIGHT};

    // Manual threshold override tracking
    bool present_threshold_manual{false};
    bool smi_threshold_manual{false};

    // Global UI Scale Factor (1.0 = Small, 1.25 = Medium, 1.5 = Large)
    double ui_scale{1.0};

    // UI Language ("auto", "en", "ru", "zh-CN") - additive schema v6 field
    std::string ui_language{"auto"};

    // Pre-warm idle ETW sessions on GUI launch (additive schema v6 field)
    bool prewarm_etw_sessions{true};

    bool operator==(const GuiConfig& other) const = default;
};

double fps_to_present_threshold_ms(double fps) noexcept;

nlohmann::json serialize_gui_settings_to_json(
    const GuiConfig& config,
    uint32_t hotkey_vk,
    uint32_t hotkey_mods,
    bool sound_cues,
    bool advanced_unlocked,
    const std::string& last_target_process = "",
    const std::string& browsed_target_process_name = ""
);

// 5-parameter overload preserving backwards compatibility with call sites passing last_target_process as 5th argument
inline nlohmann::json serialize_gui_settings_to_json(
    const GuiConfig& config,
    uint32_t hotkey_vk,
    uint32_t hotkey_mods,
    bool sound_cues,
    const std::string& last_target_process
) {
    return serialize_gui_settings_to_json(config, hotkey_vk, hotkey_mods, sound_cues, false, last_target_process, "");
}

// Explicit const char* overload prevents string literals (e.g. "Game.exe") from converting to bool advanced_unlocked (M-18)
inline nlohmann::json serialize_gui_settings_to_json(
    const GuiConfig& config,
    uint32_t hotkey_vk,
    uint32_t hotkey_mods,
    bool sound_cues,
    const char* last_target_process
) {
    return serialize_gui_settings_to_json(
        config, hotkey_vk, hotkey_mods, sound_cues, false,
        last_target_process ? std::string(last_target_process) : std::string{}, "");
}

// 4-parameter overload preserving backwards compatibility
inline nlohmann::json serialize_gui_settings_to_json(
    const GuiConfig& config,
    uint32_t hotkey_vk,
    uint32_t hotkey_mods,
    bool sound_cues
) {
    return serialize_gui_settings_to_json(config, hotkey_vk, hotkey_mods, sound_cues, false, "", "");
}

void deserialize_gui_settings_from_json(
    const nlohmann::json& j,
    GuiConfig& out_config,
    uint32_t& out_hotkey_vk,
    uint32_t& out_hotkey_mods,
    bool& out_sound_cues,
    bool& out_advanced_unlocked,
    std::string& out_last_target_process,
    std::string& out_browsed_target_process_name
);

// 7-parameter overload preserving backwards compatibility with call sites passing 7 arguments
inline void deserialize_gui_settings_from_json(
    const nlohmann::json& j,
    GuiConfig& out_config,
    uint32_t& out_hotkey_vk,
    uint32_t& out_hotkey_mods,
    bool& out_sound_cues,
    bool& out_advanced_unlocked,
    std::string& out_last_target_process
) {
    std::string dummy_browsed;
    deserialize_gui_settings_from_json(
        j, out_config, out_hotkey_vk, out_hotkey_mods, out_sound_cues,
        out_advanced_unlocked, out_last_target_process, dummy_browsed
    );
}

// 6-parameter overload preserving backwards compatibility with existing call sites
inline void deserialize_gui_settings_from_json(
    const nlohmann::json& j,
    GuiConfig& out_config,
    uint32_t& out_hotkey_vk,
    uint32_t& out_hotkey_mods,
    bool& out_sound_cues,
    std::string& out_last_target_process
) {
    bool dummy_adv = false;
    std::string dummy_browsed;
    deserialize_gui_settings_from_json(
        j, out_config, out_hotkey_vk, out_hotkey_mods, out_sound_cues,
        dummy_adv, out_last_target_process, dummy_browsed
    );
}

void apply_detection_preset(DetectionPreset p, TriggerConfig& trig, GuiConfig& gui) noexcept;

} // namespace stuttometer
