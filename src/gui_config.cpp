#include "stuttometer/gui_config.hpp"
#include "stuttometer/privilege_utils.hpp"
#include "stuttometer/trigger_engine.hpp"

#include <cmath>
#include <algorithm>
#include <limits>
#include <string_view>

namespace stuttometer {

namespace {

bool read_u32_bounded(const nlohmann::json& j, const char* key, uint32_t& out,
                      uint32_t min_v = 0, uint32_t max_v = (std::numeric_limits<uint32_t>::max)()) {
    if (!j.contains(key)) return false;
    const auto& node = j[key];
    if (!node.is_number_integer()) return false;
    uint64_t val = 0;
    if (node.is_number_unsigned()) {
        val = node.get<uint64_t>();
    } else {
        const int64_t sval = node.get<int64_t>();
        if (sval < 0) return false;
        val = static_cast<uint64_t>(sval);
    }
    if (val > static_cast<uint64_t>(max_v) || val < static_cast<uint64_t>(min_v)) {
        return false;
    }
    out = static_cast<uint32_t>(val);
    return true;
}

bool is_valid_ui_language(std::string_view lang) noexcept {
    return lang == "auto" || lang == "en" || lang == "ru" || lang == "zh-CN";
}

void promote_divergent_pacing_profile(
    GuiConfig& cfg,
    bool has_pacing_profile,
    bool has_spike_mult,
    bool has_min_delta,
    bool spike_mult_diverges,
    bool min_delta_diverges
) noexcept {
    if (!has_pacing_profile) {
        if (spike_mult_diverges || min_delta_diverges) {
            cfg.pacing_profile = PacingProfile::CUSTOM;
        }
        return;
    }
    if (cfg.pacing_profile != PacingProfile::CUSTOM && (has_spike_mult || has_min_delta)) {
        double prof_mult = DEFAULT_SPIKE_MULTIPLIER;
        double prof_delta = DEFAULT_MIN_SPIKE_DELTA_MS;
        if (cfg.pacing_profile == PacingProfile::HIGH_REFRESH) {
            prof_mult = HIGH_REFRESH_SPIKE_MULTIPLIER;
            prof_delta = HIGH_REFRESH_MIN_DELTA_MS;
        } else if (cfg.pacing_profile == PacingProfile::CONSERVATIVE) {
            prof_mult = CONSERVATIVE_SPIKE_MULTIPLIER;
            prof_delta = CONSERVATIVE_MIN_DELTA_MS;
        }
        const bool prof_mult_diverges = has_spike_mult && (std::abs(cfg.spike_multiplier - prof_mult) >= 1e-9);
        const bool prof_delta_diverges = has_min_delta && (std::abs(cfg.min_spike_delta_ms - prof_delta) >= 1e-9);
        if (prof_mult_diverges || prof_delta_diverges) {
            cfg.pacing_profile = PacingProfile::CUSTOM;
        }
    }
}

} // namespace

static std::wstring utf8_to_wstring_helper(std::string_view str) {
    return utf8_to_utf16(str);
}

static std::string wstring_to_utf8_helper(const std::wstring& wstr) {
    return utf16_to_utf8(wstr);
}

double fps_to_present_threshold_ms(double fps) noexcept {
    if (std::isnan(fps) || fps <= 0.0) return DEFAULT_60HZ_VBLANK_MS;
    return std::clamp(1000.0 / fps, 2.0, 200.0);
}

nlohmann::json serialize_gui_settings_to_json(
    const GuiConfig& config,
    uint32_t hotkey_vk,
    uint32_t hotkey_mods,
    bool sound_cues,
    bool advanced_unlocked,
    const std::string& last_target_process,
    const std::string& browsed_target_process_name
) {
    nlohmann::json j;
    j["settings_version"] = CURRENT_SETTINGS_VERSION;
    j["hotkey_vk"] = hotkey_vk;
    j["hotkey_modifiers"] = hotkey_mods;
    j["sound_cues_enabled"] = sound_cues;
    j["advanced_unlocked"] = advanced_unlocked;

    j["present_threshold_manual"] = config.present_threshold_manual;
    if (config.present_threshold_manual) {
        double fps = (config.present_threshold_ms > 0.0 && !std::isnan(config.present_threshold_ms))
            ? (1000.0 / config.present_threshold_ms)
            : 60.0;
        j["min_fps_threshold"] = std::clamp(fps, 10.0, 500.0);
    } else {
        j["min_fps_threshold"] = nullptr;
    }

    j["smi_threshold_manual"] = config.smi_threshold_manual;
    j["provider_tier"] = config.provider_tier;
    j["enable_audio_glitch"] = config.enable_audio;
    j["enable_pii_redaction"] = config.redact;
    j["enable_osd"] = config.enable_osd;
    j["osd_duration_ms"] = config.osd_duration_ms;

    std::string pos_str = "top_right";
    switch (config.osd_position) {
        case OsdPosition::BOTTOM_RIGHT: pos_str = "bottom_right"; break;
        case OsdPosition::TOP_LEFT:     pos_str = "top_left"; break;
        case OsdPosition::BOTTOM_LEFT:  pos_str = "bottom_left"; break;
        case OsdPosition::TOP_RIGHT:
        default:                        pos_str = "top_right"; break;
    }
    j["osd_position"] = pos_str;

    j["window_pre_ms"] = config.window_pre_ms;
    j["window_post_ms"] = config.window_post_ms;
    j["cooldown_ms"] = config.cooldown_ms;
    j["buffer_slots"] = config.buffer_slots;
    j["dpc_threshold_us"] = config.dpc_threshold_us;
    j["isr_threshold_us"] = config.isr_threshold_us;
    j["disk_threshold_ms"] = config.disk_threshold_ms;
    j["cswitch_preempt_ms"] = config.cswitch_preempt_ms;
    j["smi_severity_threshold_ms"] = config.smi_severity_threshold_ms;
    j["d3d12_pso_threshold_ms"] = config.d3d12_pso_threshold_ms;
    j["vram_demoted_threshold_mb"] = config.vram_demoted_threshold_mb;
    j["mem_alloc_threshold_mb"] = config.mem_alloc_threshold_mb;
    j["mem_trim_threshold_mb"] = config.mem_trim_threshold_mb;
    j["mem_physical_latency_us"] = config.mem_physical_latency_us;
    j["frame_trigger_mode"] = std::string(frame_trigger_mode_to_string(config.frame_trigger_mode));
    j["pacing_profile"] = std::string(pacing_profile_to_string(config.pacing_profile));
    j["spike_multiplier"] = config.spike_multiplier;
    j["min_spike_delta_ms"] = config.min_spike_delta_ms;
    j["enable_judder_detection"] = config.enable_judder_detection;
    j["judder_swing_ratio"] = config.judder_swing_ratio;
    j["judder_min_alternations"] = config.judder_min_alternations;
    j["enable_transition_salience"] = config.enable_transition_salience;

    j["detection_preset"] = std::string(detection_preset_to_string(config.detection_preset));
    j["min_report_severity"] = std::string(report_severity_to_string(config.min_report_severity));
    j["min_osd_severity"] = std::string(report_severity_to_string(config.min_osd_severity));
    j["list_severity_filter"] = std::string(report_severity_to_string(config.list_severity_filter));
    j["dwm_min_missed_vblanks"] = config.dwm_min_missed_vblanks;
    j["kernel_frame_stall_min_missed_vblanks"] = config.kernel_frame_stall_min_missed_vblanks;

    j["auto_save_dir"] = wstring_to_utf8_helper(config.output_dir);
    j["auto_save_mode"] = (config.auto_save_mode == AutoSaveMode::SESSION_BUNDLE)
        ? "session_bundle" : "per_trigger";
    j["last_target_process"] = last_target_process;
    j["browsed_target_process_name"] = browsed_target_process_name;
    j["ui_scale"] = config.ui_scale;
    j["ui_language"] = is_valid_ui_language(config.ui_language) ? config.ui_language : std::string("auto");
    j["prewarm_etw_sessions"] = config.prewarm_etw_sessions;

    return j;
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
) {
    try {
        read_u32_bounded(j, "hotkey_vk", out_hotkey_vk);
        read_u32_bounded(j, "hotkey_modifiers", out_hotkey_mods);
        if (j.contains("sound_cues_enabled") && j["sound_cues_enabled"].is_boolean()) {
            out_sound_cues = j["sound_cues_enabled"].get<bool>();
        }
        if (j.contains("advanced_unlocked") && j["advanced_unlocked"].is_boolean()) {
            out_advanced_unlocked = j["advanced_unlocked"].get<bool>();
        } else {
            out_advanced_unlocked = false; // Explicit fallback for v2/v1 files
        }

        bool manual = false;
        if (j.contains("present_threshold_manual") && j["present_threshold_manual"].is_boolean()) {
            manual = j["present_threshold_manual"].get<bool>();
        }

        if (!manual) {
            out_config.present_threshold_manual = false;
            out_config.present_threshold_ms = DEFAULT_60HZ_VBLANK_MS;
        } else {
            if (j.contains("min_fps_threshold") && j["min_fps_threshold"].is_number()) {
                double fps = j["min_fps_threshold"].get<double>();
                if (fps >= 10.0 && fps <= 500.0) {
                    out_config.present_threshold_manual = true;
                    out_config.present_threshold_ms = fps_to_present_threshold_ms(fps);
                } else {
                    out_config.present_threshold_manual = false;
                    out_config.present_threshold_ms = DEFAULT_60HZ_VBLANK_MS;
                }
            } else {
                out_config.present_threshold_manual = false;
                out_config.present_threshold_ms = DEFAULT_60HZ_VBLANK_MS;
            }
        }

        if (j.contains("smi_severity_threshold_ms") && j["smi_severity_threshold_ms"].is_number()) {
            double v = j["smi_severity_threshold_ms"].get<double>();
            if (v >= 10.0 && v <= 100.0) out_config.smi_severity_threshold_ms = v;
        }

        if (j.contains("smi_threshold_manual") && j["smi_threshold_manual"].is_boolean()) {
            out_config.smi_threshold_manual = j["smi_threshold_manual"].get<bool>();
        } else if (j.contains("smi_severity_threshold_ms") && j["smi_severity_threshold_ms"].is_number()) {
            double v = j["smi_severity_threshold_ms"].get<double>();
            out_config.smi_threshold_manual = (v >= 10.0 && v <= 100.0) && (std::abs(v - 33.3) > 0.1);
        } else {
            out_config.smi_threshold_manual = false;
        }

        if (j.contains("provider_tier") && j["provider_tier"].is_string()) {
            std::string tier = j["provider_tier"].get<std::string>();
            if (tier == "extended") {
                tier = "full";
            }
            if (tier == "full" || tier == "standard" || tier == "minimal") {
                out_config.provider_tier = tier;
            }
        }

        if (j.contains("enable_audio_glitch") && j["enable_audio_glitch"].is_boolean()) {
            out_config.enable_audio = j["enable_audio_glitch"].get<bool>();
        }

        if (j.contains("enable_pii_redaction") && j["enable_pii_redaction"].is_boolean()) {
            out_config.redact = j["enable_pii_redaction"].get<bool>();
        }

        if (j.contains("window_pre_ms") && j["window_pre_ms"].is_number()) {
            double v = j["window_pre_ms"].get<double>();
            if (v >= 50.0 && v <= 1000.0) out_config.window_pre_ms = v;
        }

        if (j.contains("window_post_ms") && j["window_post_ms"].is_number()) {
            double v = j["window_post_ms"].get<double>();
            if (v >= 0.0 && v <= 200.0) out_config.window_post_ms = v;
        }

        if (j.contains("cooldown_ms") && j["cooldown_ms"].is_number()) {
            double v = j["cooldown_ms"].get<double>();
            if (v >= 100.0 && v <= 10000.0) out_config.cooldown_ms = v;
        }

        read_u32_bounded(j, "buffer_slots", out_config.buffer_slots, MIN_BUFFER_SLOTS, MAX_BUFFER_SLOTS);
        read_u32_bounded(j, "dpc_threshold_us", out_config.dpc_threshold_us, 100, 50000);
        read_u32_bounded(j, "isr_threshold_us", out_config.isr_threshold_us, 50, 50000);
        read_u32_bounded(j, "disk_threshold_ms", out_config.disk_threshold_ms, 1, 1000);
        read_u32_bounded(j, "cswitch_preempt_ms", out_config.cswitch_preempt_ms, 1, 500);
        read_u32_bounded(j, "d3d12_pso_threshold_ms", out_config.d3d12_pso_threshold_ms, 1, 500);
        read_u32_bounded(j, "vram_demoted_threshold_mb", out_config.vram_demoted_threshold_mb, 1, 1024);
        read_u32_bounded(j, "mem_alloc_threshold_mb", out_config.mem_alloc_threshold_mb, 1, 1024);
        read_u32_bounded(j, "mem_trim_threshold_mb", out_config.mem_trim_threshold_mb, 1, 1024);
        read_u32_bounded(j, "mem_physical_latency_us", out_config.mem_physical_latency_us, 50, 50000);

        if (j.contains("frame_trigger_mode") && j["frame_trigger_mode"].is_string()) {
            std::string m = j["frame_trigger_mode"].get<std::string>();
            if (m == "dynamic") out_config.frame_trigger_mode = FrameTriggerMode::DYNAMIC_ONLY;
            else if (m == "static") out_config.frame_trigger_mode = FrameTriggerMode::STATIC_ONLY;
            else out_config.frame_trigger_mode = FrameTriggerMode::HYBRID;
        }

        // Preset & Severity Settings (Schema 2 & 3)
        int version = 1;
        if (j.contains("settings_version") && j["settings_version"].is_number_integer()) {
            version = j["settings_version"].get<int>();
        }

        if (version < 2) {
            // Migration for v1 settings:
            double sm = 2.0;
            if (j.contains("spike_multiplier") && j["spike_multiplier"].is_number()) {
                sm = j["spike_multiplier"].get<double>();
            }
            double md = 4.0;
            if (j.contains("min_spike_delta_ms") && j["min_spike_delta_ms"].is_number()) {
                md = j["min_spike_delta_ms"].get<double>();
            }
            double jr = 0.35;
            if (j.contains("judder_swing_ratio") && j["judder_swing_ratio"].is_number()) {
                jr = j["judder_swing_ratio"].get<double>();
            }
            std::string prof_str;
            if (j.contains("pacing_profile") && j["pacing_profile"].is_string()) {
                prof_str = j["pacing_profile"].get<std::string>();
            }

            if (std::abs(sm - 2.0) < 1e-6 && std::abs(md - 4.0) < 1e-6 && std::abs(jr - 0.35) < 1e-6 &&
                (prof_str.empty() || pacing_profile_from_string(prof_str) == PacingProfile::AUTO_ADAPTIVE)) {
                out_config.detection_preset = DetectionPreset::BALANCED;
            } else {
                out_config.detection_preset = DetectionPreset::CUSTOM;
            }
            out_config.min_osd_severity = ReportSeverity::DANGER;
            out_config.list_severity_filter = ReportSeverity::WARNING;
        } else {
            // Version < 3 files: no active migration needed; explicit fallbacks above (advanced_unlocked=false,
            // judder_min_alternations struct default 5) are correct.
            if (j.contains("detection_preset") && j["detection_preset"].is_string()) {
                out_config.detection_preset = detection_preset_from_string(j["detection_preset"].get<std::string>());
            }
            if (j.contains("min_osd_severity") && j["min_osd_severity"].is_string()) {
                out_config.min_osd_severity = report_severity_from_string(j["min_osd_severity"].get<std::string>());
            }
            if (j.contains("list_severity_filter") && j["list_severity_filter"].is_string()) {
                out_config.list_severity_filter = report_severity_from_string(j["list_severity_filter"].get<std::string>());
            }
        }

        // Read user-tunable pacing and judder fields from JSON (only mark has_* when valid)
        bool has_spike_mult = false;
        if (j.contains("spike_multiplier") && j["spike_multiplier"].is_number()) {
            double v = j["spike_multiplier"].get<double>();
            if (std::isfinite(v) && v >= 1.2 && v <= 10.0) {
                out_config.spike_multiplier = v;
                has_spike_mult = true;
            }
        }
        bool has_min_delta = false;
        if (j.contains("min_spike_delta_ms") && j["min_spike_delta_ms"].is_number()) {
            double v = j["min_spike_delta_ms"].get<double>();
            if (std::isfinite(v) && v >= 1.0 && v <= 50.0) {
                out_config.min_spike_delta_ms = v;
                has_min_delta = true;
            }
        }
        bool has_pacing_profile = false;
        if (j.contains("pacing_profile") && j["pacing_profile"].is_string()) {
            std::string p_str = j["pacing_profile"].get<std::string>();
            if (p_str == "auto" || p_str == "auto_adaptive" || p_str == "high_refresh" ||
                p_str == "high-refresh" || p_str == "conservative" || p_str == "custom") {
                out_config.pacing_profile = pacing_profile_from_string(p_str);
                has_pacing_profile = true;
            }
        }
        bool has_judder_swing_ratio = false;
        if (j.contains("judder_swing_ratio") && j["judder_swing_ratio"].is_number()) {
            double v = j["judder_swing_ratio"].get<double>();
            if (std::isfinite(v) && v >= 0.1 && v <= 1.0) {
                out_config.judder_swing_ratio = v;
                has_judder_swing_ratio = true;
            }
        }
        bool has_judder_alt = false;
        if (j.contains("judder_min_alternations") && j["judder_min_alternations"].is_number_integer()) {
            int64_t v = j["judder_min_alternations"].get<int64_t>();
            if (v >= 1 && v <= 50) {
                out_config.judder_min_alternations = static_cast<uint8_t>(v);
                has_judder_alt = true;
            }
        }
        bool has_min_report_sev = false;
        if (j.contains("min_report_severity") && j["min_report_severity"].is_string()) {
            std::string s = j["min_report_severity"].get<std::string>();
            if (s == "all" || s == "warning" || s == "danger") {
                out_config.min_report_severity = report_severity_from_string(s);
                has_min_report_sev = true;
            }
        }
        bool has_dwm_vblanks = false;
        if (j.contains("dwm_min_missed_vblanks") && j["dwm_min_missed_vblanks"].is_number_integer()) {
            int64_t v = j["dwm_min_missed_vblanks"].get<int64_t>();
            if (v >= 1 && v <= 50) {
                out_config.dwm_min_missed_vblanks = static_cast<uint8_t>(v);
                has_dwm_vblanks = true;
            }
        }
        bool has_kernel_vblanks = false;
        if (j.contains("kernel_frame_stall_min_missed_vblanks") && j["kernel_frame_stall_min_missed_vblanks"].is_number_integer()) {
            int64_t v = j["kernel_frame_stall_min_missed_vblanks"].get<int64_t>();
            if (v >= 1 && v <= 50) {
                out_config.kernel_frame_stall_min_missed_vblanks = static_cast<uint8_t>(v);
                has_kernel_vblanks = true;
            }
        }
        if (j.contains("ui_scale") && j["ui_scale"].is_number()) {
            double v = j["ui_scale"].get<double>();
            if (v >= 1.375) out_config.ui_scale = 1.5;
            else if (v >= 1.125) out_config.ui_scale = 1.25;
            else out_config.ui_scale = 1.0;
        } else {
            out_config.ui_scale = 1.0;
        }

        if (j.contains("ui_language") && j["ui_language"].is_string()) {
            std::string lang = j["ui_language"].get<std::string>();
            out_config.ui_language = is_valid_ui_language(lang) ? std::move(lang) : std::string("auto");
        } else {
            out_config.ui_language = "auto";
        }

        if (j.contains("prewarm_etw_sessions") && j["prewarm_etw_sessions"].is_boolean()) {
            out_config.prewarm_etw_sessions = j["prewarm_etw_sessions"].get<bool>();
        } else {
            out_config.prewarm_etw_sessions = true;
        }

        // Authoritative preset evaluation and demotion
        if (version >= 2 && out_config.detection_preset != DetectionPreset::CUSTOM) {
            TriggerConfig expected_tc{};
            GuiConfig expected_gc{};
            apply_detection_preset(out_config.detection_preset, expected_tc, expected_gc);

            const bool spike_mult_diverges =
                has_spike_mult && (std::abs(out_config.spike_multiplier - expected_gc.spike_multiplier) >= 1e-9);
            const bool min_delta_diverges =
                has_min_delta && (std::abs(out_config.min_spike_delta_ms - expected_gc.min_spike_delta_ms) >= 1e-9);

            const bool preset_intact =
                (!has_pacing_profile || out_config.pacing_profile == expected_gc.pacing_profile) &&
                !spike_mult_diverges &&
                !min_delta_diverges &&
                (!has_judder_swing_ratio || std::abs(out_config.judder_swing_ratio - expected_gc.judder_swing_ratio) < 1e-9) &&
                (!has_judder_alt || out_config.judder_min_alternations == expected_gc.judder_min_alternations) &&
                (!has_min_report_sev || out_config.min_report_severity == expected_gc.min_report_severity) &&
                (!has_dwm_vblanks || out_config.dwm_min_missed_vblanks == expected_gc.dwm_min_missed_vblanks) &&
                (!has_kernel_vblanks || out_config.kernel_frame_stall_min_missed_vblanks == expected_gc.kernel_frame_stall_min_missed_vblanks);

            if (preset_intact) {
                apply_detection_preset(out_config.detection_preset, expected_tc, out_config);
            } else {
                out_config.detection_preset = DetectionPreset::CUSTOM;
                promote_divergent_pacing_profile(
                    out_config, has_pacing_profile, has_spike_mult, has_min_delta,
                    spike_mult_diverges, min_delta_diverges);
            }
        } else if (version < 2 && out_config.detection_preset != DetectionPreset::CUSTOM) {
            // v1 migration already classified the preset authoritatively.
            // Force current preset values so the config is self-consistent.
            TriggerConfig forced_tc{};
            apply_detection_preset(out_config.detection_preset, forced_tc, out_config);
        } else {
            const bool spike_mult_diverges = has_spike_mult && (std::abs(out_config.spike_multiplier - 2.0) >= 1e-9);
            const bool min_delta_diverges = has_min_delta && (std::abs(out_config.min_spike_delta_ms - 4.0) >= 1e-9);
            promote_divergent_pacing_profile(
                out_config, has_pacing_profile, has_spike_mult, has_min_delta,
                spike_mult_diverges, min_delta_diverges);
        }

        if (j.contains("enable_judder_detection") && j["enable_judder_detection"].is_boolean()) {
            out_config.enable_judder_detection = j["enable_judder_detection"].get<bool>();
        }
        if (j.contains("enable_transition_salience") && j["enable_transition_salience"].is_boolean()) {
            out_config.enable_transition_salience = j["enable_transition_salience"].get<bool>();
        }

        if (j.contains("auto_save_dir") && j["auto_save_dir"].is_string()) {
            out_config.output_dir = utf8_to_wstring_helper(j["auto_save_dir"].get<std::string>());
        }

        if (j.contains("auto_save_mode") && j["auto_save_mode"].is_string()) {
            const std::string mode = j["auto_save_mode"].get<std::string>();
            out_config.auto_save_mode = (mode == "session_bundle")
                ? AutoSaveMode::SESSION_BUNDLE
                : AutoSaveMode::PER_TRIGGER;
        } else {
            out_config.auto_save_mode = AutoSaveMode::PER_TRIGGER;
        }

        if (j.contains("enable_osd") && j["enable_osd"].is_boolean()) {
            out_config.enable_osd = j["enable_osd"].get<bool>();
        }

        read_u32_bounded(j, "osd_duration_ms", out_config.osd_duration_ms, 500, 10000);

        if (j.contains("osd_position") && j["osd_position"].is_string()) {
            std::string pos = j["osd_position"].get<std::string>();
            if (pos == "bottom_right") out_config.osd_position = OsdPosition::BOTTOM_RIGHT;
            else if (pos == "top_left") out_config.osd_position = OsdPosition::TOP_LEFT;
            else if (pos == "bottom_left") out_config.osd_position = OsdPosition::BOTTOM_LEFT;
            else out_config.osd_position = OsdPosition::TOP_RIGHT;
        }

        if (j.contains("last_target_process") && j["last_target_process"].is_string()) {
            out_last_target_process = j["last_target_process"].get<std::string>();
        }

        out_browsed_target_process_name.clear();
        if (j.contains("browsed_target_process_name") && j["browsed_target_process_name"].is_string()) {
            std::string name = j["browsed_target_process_name"].get<std::string>();
            if (name.length() <= 260) {
                out_browsed_target_process_name = std::move(name);
            }
        }
        out_config.browsed_target_process_name = out_browsed_target_process_name;
    } catch (...) {
        // Non-fatal, retain defaults
    }
}

} // namespace stuttometer
