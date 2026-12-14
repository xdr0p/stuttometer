#include "stuttometer/json_reporter.hpp"
#include "stuttometer/internal/redaction_utils.hpp"
#include "stuttometer/internal/stream_utils.hpp"
#include "stuttometer/version.hpp"
#include <fstream>
#include <iomanip>
#include <sstream>
#include <thread>
#include <cmath>
#include <algorithm>
#include <filesystem>
#ifdef _WIN32
#include <windows.h>
#endif

namespace stuttometer {

namespace {

bool is_token_ident_char(unsigned char c) noexcept {
    return std::isalnum(c) || c == '_';
}

bool is_driver_token_char(unsigned char c) noexcept {
    return std::isalnum(c) || c == '_' || c == '-' || c == '.';
}

bool iequals_sv(std::string_view a, std::string_view b) noexcept {
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); ++i) {
        if (std::tolower(static_cast<unsigned char>(a[i])) !=
            std::tolower(static_cast<unsigned char>(b[i]))) {
            return false;
        }
    }
    return true;
}

std::string replace_token_ci(std::string_view text, std::string_view needle, std::string_view replacement) {
    if (text.empty() || needle.empty() || text.size() < needle.size()) {
        return std::string(text);
    }
    std::string out;
    out.reserve(text.size());
    size_t i = 0;
    while (i < text.size()) {
        if (i + needle.size() <= text.size() &&
            iequals_sv(text.substr(i, needle.size()), needle)) {
            const bool prev_ok = (i == 0) || !is_token_ident_char(static_cast<unsigned char>(text[i - 1]));
            const bool next_ok = (i + needle.size() == text.size()) ||
                                 !is_token_ident_char(static_cast<unsigned char>(text[i + needle.size()]));
            if (prev_ok && next_ok) {
                out.append(replacement);
                i += needle.size();
                continue;
            }
        }
        out.push_back(text[i]);
        ++i;
    }
    return out;
}

std::string mask_sys_tokens_in_text(std::string_view text) {
    if (text.size() < 5) return std::string(text);
    std::string out;
    out.reserve(text.size());
    size_t i = 0;
    while (i < text.size()) {
        if (is_driver_token_char(static_cast<unsigned char>(text[i]))) {
            size_t end = i;
            while (end < text.size() && is_driver_token_char(static_cast<unsigned char>(text[end]))) {
                ++end;
            }
            // Trim trailing dots that are sentence punctuation, not part of ".sys"
            size_t tok_end = end;
            while (tok_end > i && text[tok_end - 1] == '.') {
                --tok_end;
            }
            std::string_view tok = text.substr(i, tok_end - i);
            if (tok.size() > 4 && iequals_sv(tok.substr(tok.size() - 4), ".sys")) {
                out.append("driver_REDACTED.sys");
                out.append(text.substr(tok_end, end - tok_end));
            } else {
                out.append(text.substr(i, end - i));
            }
            i = end;
        } else {
            out.push_back(text[i]);
            ++i;
        }
    }
    return out;
}

std::string scrub_base_hex_addresses(std::string_view text) {
    if (text.size() < 9) return std::string(text);
    constexpr std::string_view kPrefix = "(Base 0";
    std::string out;
    out.reserve(text.size());
    size_t i = 0;
    while (i < text.size()) {
        if (i + kPrefix.size() + 2 <= text.size() &&
            text.compare(i, kPrefix.size(), kPrefix) == 0 &&
            (text[i + kPrefix.size()] == 'x' || text[i + kPrefix.size()] == 'X')) {
            size_t hex_start = i + kPrefix.size() + 1;
            size_t hex_end = hex_start;
            while (hex_end < text.size() && std::isxdigit(static_cast<unsigned char>(text[hex_end]))) {
                ++hex_end;
            }
            if (hex_end > hex_start && hex_end < text.size() && text[hex_end] == ')') {
                out.append("(Base 0x0000000000000000)");
                i = hex_end + 1;
                continue;
            }
        }
        out.push_back(text[i]);
        ++i;
    }
    return out;
}

} // namespace

nlohmann::json JsonReporter::to_json(const DiagnosticReport& report, bool redact, IdRemapper* remapper) const {
    nlohmann::json root;

    // Note: DiagnosticReport uses Schema 1.6.
    root["schema_version"] = report.schema_version.empty() ? "1.6" : report.schema_version;
    root["tool_version"]   = report.tool_version.empty() ? std::string(TOOL_VERSION) : report.tool_version;
    root["timestamp_utc"]  = report.timestamp_utc;

    IdRemapper local_remapper;
    IdRemapper* active_remapper = nullptr;
    if (redact) {
        active_remapper = remapper ? remapper : &local_remapper;
        active_remapper->seed_from_report(report);
    }

    auto sanitize_prose = [&](std::string_view text) -> std::string {
        if (!redact) return std::string(text);
        return active_remapper->remap_text(redact_paths_and_usernames_in_text(text));
    };

    // Environment info
    unsigned int cores = std::thread::hardware_concurrency();
    if (cores == 0) cores = 1;
    root["environment"] = {
        {"cpu_cores", cores},
        {"qpc_frequency_hz", report.qpc_frequency != 0 ? report.qpc_frequency : get_qpc_frequency()}
    };

    // Configuration snapshot
    root["configuration"] = {
        {"window_pre_ms", report.window_pre_ms},
        {"window_post_ms", report.window_post_ms},
        {"present_threshold_ms", report.present_threshold_ms},
        {"hardware_vblank_ms", report.hardware_vblank_ms},
        {"provider_tier", report.provider_tier},
        {"redacted", redact},
        {"thresholds", {
            {"dpc_threshold_us", report.thresholds.dpc_threshold_us},
            {"isr_threshold_us", report.thresholds.isr_threshold_us},
            {"disk_threshold_ms", report.thresholds.disk_threshold_ms},
            {"cswitch_preempt_ms", report.thresholds.cswitch_preempt_ms},
            {"smi_severity_threshold_ms", report.thresholds.smi_severity_threshold_ms},
            {"d3d12_pso_threshold_ms", report.thresholds.d3d12_pso_threshold_ms},
            {"vram_demoted_threshold_mb", report.thresholds.vram_demoted_threshold_mb},
            {"mem_alloc_threshold_mb", report.thresholds.mem_alloc_threshold_mb},
            {"mem_trim_threshold_mb", report.thresholds.mem_trim_threshold_mb},
            {"mem_physical_latency_us", report.thresholds.mem_physical_latency_us}
        }},
        {"active_providers", {
            {"kernel_dpc", report.provider_context.kernel_dpc_active},
            {"kernel_disk", report.provider_context.kernel_disk_active},
            {"kernel_cswitch", report.provider_context.kernel_cswitch_active},
            {"user_dxgi", report.provider_context.user_dxgi_active},
            {"user_audio", report.provider_context.user_audio_active},
            {"user_dxgkrnl", report.provider_context.user_dxgkrnl_active},
            {"user_dwm", report.provider_context.user_dwm_active},
            {"kernel_pagefault", report.provider_context.kernel_pagefault_active},
            {"user_processor_power", report.provider_context.user_processor_power_active},
            {"user_antimalware", report.provider_context.user_antimalware_active},
            {"user_d3d12", report.provider_context.user_d3d12_active},
            {"user_vram_paging", report.provider_context.user_vram_paging_active},
            {"kernel_memory", report.provider_context.kernel_memory_active}
        }}
    };

    // Trigger metadata (numeric IDs deterministically remapped; game/process name scrubbed for paths/usernames)
    nlohmann::json trig_obj = {
        {"source", trigger_source_to_string(report.trigger.source)},
        {"reason", trigger_reason_to_string(report.trigger.reason)},
        {"trigger_timestamp_qpc", report.trigger.trigger_timestamp_qpc},
        {"target_pid", redact ? active_remapper->map_id(report.trigger.target_pid) : report.trigger.target_pid},
        {"target_tid", redact ? active_remapper->map_id(report.trigger.target_tid) : report.trigger.target_tid},
        {"cpu_index", report.trigger.cpu_index},
        {"target_process", sanitize_prose(report.target_process)},
        {"baseline_avg_ms", report.trigger.baseline_avg_ms},
        {"baseline_fps", report.trigger.baseline_fps},
        {"spike_ratio", report.trigger.spike_ratio},
        {"judder_alternations", report.trigger.judder_alternations},
        {"judder_max_swing_q100", report.trigger.judder_max_swing_q100}
    };
    if (report.trigger.source == TriggerSource::AUDIO_GLITCH) {
        trig_obj["glitch_count"] = report.trigger.glitch_count;
        trig_obj["duration_ms"] = 0.0;
        trig_obj["audio_origin_pid"] = redact
            ? active_remapper->map_id(report.trigger.audio_origin_pid)
            : report.trigger.audio_origin_pid;
    } else if (report.trigger.source == TriggerSource::DWM_GLITCH) {
        trig_obj["duration_ms"] = report.trigger.duration_ms;
        trig_obj["glitch_count"] = report.trigger.glitch_count;
    } else {
        trig_obj["duration_ms"] = report.trigger.duration_ms;
        trig_obj["glitch_count"] = 0;
    }
    root["trigger"] = std::move(trig_obj);

    // Root-level Attribution (v1.1)
    root["attribution"] = {
        {"tag", attribution_to_std_string(report.attribution)},
        {"pid", redact ? active_remapper->map_id(report.attribution_pid) : report.attribution_pid},
        {"process", sanitize_prose(report.attribution_process)}
    };

    // Diagnoses list
    nlohmann::json diag_array = nlohmann::json::array();
    for (const auto& diag : report.diagnoses) {
        nlohmann::json d_obj;
        d_obj["rank"] = diag.rank;
        d_obj["hypothesis"] = diag.hypothesis;
        d_obj["confidence"] = diag.confidence;
        d_obj["summary"] = sanitize_prose(diag.summary);

        nlohmann::json factors_obj = {
            {"duration_severity", diag.factors.duration_severity},
            {"core_affinity_match", diag.factors.core_affinity_match},
            {"temporal_proximity", diag.factors.temporal_proximity}
        };
        d_obj["factors"] = std::move(factors_obj);

        nlohmann::json ev_array = nlohmann::json::array();
        for (const auto& ev : diag.evidence) {
            nlohmann::json ev_obj = {
                {"event_type", ev.event_type},
                {"driver_module", ev.driver_module},
                {"routine_address", redact_addresses_ ? std::string("0x0000000000000000") : ev.routine_address},
                {"duration_us", ev.duration_us},
                {"cpu_core", ev.cpu_core},
                {"offset_from_trigger_ms", ev.offset_from_trigger_ms},
                {"pid", redact ? active_remapper->map_id(ev.pid) : ev.pid}
            };
            if (!ev.extra_info.empty()) {
                std::string extra = sanitize_prose(ev.extra_info);
                if (redact_addresses_) {
                    extra = scrub_base_hex_addresses(extra);
                }
                ev_obj["extra_info"] = std::move(extra);
            }
            ev_array.push_back(std::move(ev_obj));
        }
        d_obj["evidence"] = std::move(ev_array);
        diag_array.push_back(std::move(d_obj));
    }
    root["diagnoses"] = std::move(diag_array);

    // Frame Timeline (v1.3)
    nlohmann::json timeline_arr = nlohmann::json::array();
    for (const auto& pt : report.frame_timeline) {
        timeline_arr.push_back({
            {"frame_index", pt.frame_index},
            {"relative_index", pt.relative_index},
            {"qpc_timestamp", pt.qpc_timestamp},
            {"duration_ms", pt.duration_ms},
            {"offset_from_trigger_ms", pt.offset_from_trigger_ms},
            {"is_trigger_frame", pt.is_trigger_frame},
            {"is_pacing_stall", pt.is_pacing_stall},
            {"is_relative_spike", pt.is_relative_spike}
        });
    }
    root["frame_timeline"] = std::move(timeline_arr);

    // Event Context Classification (v1.5)
    root["event_context"] = {
        {"classification", event_context_class_to_string(report.event_context.classification)},
        {"confidence", report.event_context.confidence},
        {"policy_applied", report.event_context.policy_applied},
        {"signals", {
            {"post_frame_samples", report.event_context.post_frame_samples},
            {"post_median_ms", report.event_context.post_median_ms},
            {"post_dispersion", report.event_context.post_dispersion},
            {"pre_baseline_ms", report.event_context.pre_baseline_ms},
            {"disk_event_count", report.event_context.disk_event_count},
            {"disk_total_bytes", report.event_context.disk_total_bytes},
            {"disk_post_count", report.event_context.disk_post_count},
            {"disk_post_bytes", report.event_context.disk_post_bytes},
            {"voluntary_wait_fraction", report.event_context.voluntary_wait_fraction},
            {"voluntary_available", report.event_context.voluntary_available},
            {"present_mode_changed", report.event_context.present_mode_changed},
            {"impulse_confirmed", report.event_context.impulse_confirmed},
            {"stutter_evidence_dominant", report.event_context.stutter_evidence_dominant}
        }}
    };

    // Statistics and telemetry
    root["statistics"] = {
        {"total_events_in_snapshot", report.total_events},
        {"events_by_category", {
            {"DXGI", report.event_counts.dxgi},
            {"AUDIO", report.event_counts.audio},
            {"DPC", report.event_counts.dpc},
            {"ISR", report.event_counts.isr},
            {"DISK", report.event_counts.disk},
            {"CSWITCH", report.event_counts.cswitch},
            {"PROFILE", report.event_counts.profile},
            {"DXGKRNL_MMIOFLIP", report.event_counts.dxgkrnl_mmioflip},
            {"DXGKRNL_PRESENT", report.event_counts.dxgkrnl_present},
            {"DXGKRNL_VSYNCDPC", report.event_counts.dxgkrnl_vsyncdpc},
            {"DWM_GLITCH", report.event_counts.dwm_glitch},
            {"PAGE_FAULT", report.event_counts.page_fault},
            {"THERMAL_THROTTLE", report.event_counts.thermal_throttle},
            {"ANTIMALWARE_SCAN", report.event_counts.antimalware_scan},
            {"D3D12_PSO_CREATE", report.event_counts.d3d12_pso_create},
            {"DXGKRNL_VRAM_PAGING", report.event_counts.dxgkrnl_vram_paging},
            {"MEM_VIRTUAL_ALLOC", report.event_counts.mem_virtual_alloc},
            {"MEM_WORKING_SET_TRIM", report.event_counts.mem_working_set_trim},
            {"MEM_PHYSICAL_ALLOC", report.event_counts.mem_physical_alloc}
        }},
        {"ring_buffer_dropped_events", report.dropped_events + report.producer_dropped_events},
        {"ring_buffer_extraction_drops", report.dropped_events},
        {"ring_buffer_producer_drops", report.producer_dropped_events},
        {"in_flight_unpaired_evictions", report.unpaired_evictions},
        {"in_flight_insertion_failures", report.insertion_failures},
        {"etw_events_lost_upstream", report.etw_events_lost},
        {"etw_buffers_lost_upstream", report.etw_buffers_lost},
        {"etw_events_lost_since_last_trigger", report.provider_context.etw_events_lost_delta},
        {"etw_buffers_lost_since_last_trigger", report.provider_context.etw_buffers_lost_delta}
    };

    return root;
}

std::string JsonReporter::to_json_string(const DiagnosticReport& report, bool redact, int indent, IdRemapper* remapper) const {
    return to_json(report, redact, remapper).dump(indent, ' ', false, nlohmann::json::error_handler_t::replace);
}

bool JsonReporter::save_to_file(const DiagnosticReport& report, const std::filesystem::path& file_path, bool redact, IdRemapper* remapper) const {
    if (file_path.has_parent_path()) {
        std::error_code ec;
        std::filesystem::create_directories(file_path.parent_path(), ec);
    }
    std::ofstream out(file_path);
    if (!out.is_open()) {
        return false;
    }
    out << to_json_string(report, redact, 2, remapper);
    out.flush();
    return out.good();
}

bool JsonReporter::save_to_file(const DiagnosticReport& report, const std::string& file_path, bool redact, IdRemapper* remapper) const {
#if defined(_WIN32)
    int num_chars = MultiByteToWideChar(CP_UTF8, 0, file_path.c_str(), static_cast<int>(file_path.length()), NULL, 0);
    if (num_chars > 0) {
        std::wstring wpath(num_chars, 0);
        MultiByteToWideChar(CP_UTF8, 0, file_path.c_str(), static_cast<int>(file_path.length()), wpath.data(), num_chars);
        return save_to_file(report, std::filesystem::path(wpath), redact, remapper);
    }
#endif
    return save_to_file(report, std::filesystem::path(file_path), redact, remapper);
}

void JsonReporter::print_console_summary(const DiagnosticReport& report, std::ostream& out, bool redact) const {
    StreamStateRestorer restorer(out);

    const std::string proc_name = redact ? "Process_REDACTED" : report.target_process;

    out << "\n================================================================================\n";
    out << " [STUTTOMETER REPORT] Stutter Anomaly Detected at " << report.timestamp_utc << "\n";
    out << "================================================================================\n";
    out << " Trigger Source : " << trigger_source_to_string(report.trigger.source)
        << " (" << trigger_reason_to_string(report.trigger.reason) << ")\n";
    if (report.trigger.baseline_avg_ms > 0.0) {
        out << " Baseline FPS   : " << std::fixed << std::setprecision(1) << report.trigger.baseline_fps 
            << " FPS (" << report.trigger.baseline_avg_ms << " ms/frame, " << report.trigger.spike_ratio << "x spike)\n";
    }
    if (redact) {
        out << " Process        : Process_REDACTED\n";
    } else {
        out << " Process        : " << proc_name << " (PID " << report.trigger.target_pid << ", TID " << report.trigger.target_tid << ")\n";
    }
    if (report.trigger.source == TriggerSource::AUDIO_GLITCH) {
        out << " Glitch Count   : " << report.trigger.glitch_count << " buffer underrun(s)\n";
    } else {
        out << " Duration       : " << std::fixed << std::setprecision(2) << report.trigger.duration_ms << " ms\n";
    }
    out << " Captured Events: " << report.total_events << " events (Drops: " << report.dropped_events 
        << ", Upstream ETW Loss: " << report.etw_events_lost << ")\n";
    out << " Attribution    : " << attribution_to_string(report.attribution);
    if (redact || report.attribution_redacted) {
        out << " (REDACTED)\n";
    } else if (report.attribution_pid != 0) {
        out << " (" << report.attribution_process << " PID " << report.attribution_pid << ")\n";
    } else {
        out << " (" << report.attribution_process << ")\n";
    }
    out << "--------------------------------------------------------------------------------\n";
    out << " RANKED ROOT CAUSE HYPOTHESES:\n";

    const std::vector<uint32_t> ids_to_redact = redact ? collect_report_ids(report) : std::vector<uint32_t>{};

    for (const auto& diag : report.diagnoses) {
        std::string summary_str = redact ? redact_text_with_ids(diag.summary, ids_to_redact) : diag.summary;
        if (redact) {
            for (const auto& ev : diag.evidence) {
                if (!ev.driver_module.empty()) {
                    summary_str = replace_token_ci(
                        summary_str,
                        ev.driver_module,
                        get_redacted_module_name(ev.driver_module, true));
                }
            }
            summary_str = mask_sys_tokens_in_text(summary_str);
        }

        out << "  #" << diag.rank << " [" << std::fixed << std::setprecision(0) << std::round(diag.confidence * 100.0) << "% Conf] "
            << diag.hypothesis << "\n";
        out << "     Summary: " << summary_str << "\n";
        if (!diag.evidence.empty()) {
            out << "     Top Evidence:\n";
            for (size_t i = 0; i < std::min<size_t>(3, diag.evidence.size()); ++i) {
                const auto& ev = diag.evidence[i];
                const std::string mod_str = get_redacted_module_name(ev.driver_module, redact);
                const std::string addr_str = redact ? "0xREDACTED" : ev.routine_address;
                out << "       - " << ev.event_type << ": " << mod_str 
                    << " (" << addr_str << ") duration=" << std::fixed << std::setprecision(2) << (ev.duration_us / 1000.0) 
                    << "ms on Core " << static_cast<int>(ev.cpu_core)
                    << " (offset: " << std::fixed << std::setprecision(1) << ev.offset_from_trigger_ms << "ms)\n";
            }
        }
    }
    out << "================================================================================\n\n";
}

} // namespace stuttometer
