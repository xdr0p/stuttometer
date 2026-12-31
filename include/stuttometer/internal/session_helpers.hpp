#pragma once

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <iostream>
#include <string>
#include <string_view>
#include <syncstream>
#include <thread>
#include <vector>

#include "stuttometer/constants.hpp"
#include "stuttometer/correlator.hpp"
#include "stuttometer/csv_exporter.hpp"
#include "stuttometer/etw_session.hpp"
#include "stuttometer/flight_recorder.hpp"
#include "stuttometer/json_reporter.hpp"
#include "stuttometer/ndjson_writer.hpp"
#include "stuttometer/privilege_utils.hpp"
#include "stuttometer/trigger_engine.hpp"

namespace stuttometer::session_helpers {

[[nodiscard]] inline EtwSessionConfig make_etw_config(std::string_view tier, bool enable_audio) noexcept {
    const bool minimal = is_minimal_provider_tier(tier);
    EtwSessionConfig etw_config;
    etw_config.enable_dxgi = true;
    etw_config.enable_audio = enable_audio && !minimal;
    etw_config.enable_kernel_dpc = !minimal;
    etw_config.enable_kernel_disk = !minimal;
    etw_config.enable_kernel_cswitch = is_full_provider_tier(tier);
    etw_config.enable_dxgkrnl = !minimal;
    etw_config.enable_dwm_core = !minimal;
    etw_config.enable_kernel_pagefault = !minimal;
    etw_config.enable_processor_power = !minimal;
    etw_config.enable_antimalware = !minimal;
    etw_config.enable_d3d12 = !minimal;
    etw_config.enable_kernel_memory = !minimal;
    return etw_config;
}

template <typename ConfigT>
[[nodiscard]] inline CorrelatorThresholds make_correlator_thresholds(const ConfigT& cfg) noexcept {
    CorrelatorThresholds thresholds;
    thresholds.dpc_threshold_us = cfg.dpc_threshold_us;
    thresholds.isr_threshold_us = cfg.isr_threshold_us;
    thresholds.disk_threshold_ms = cfg.disk_threshold_ms;
    thresholds.cswitch_preempt_ms = cfg.cswitch_preempt_ms;
    thresholds.smi_severity_threshold_ms = cfg.smi_severity_threshold_ms;
    thresholds.d3d12_pso_threshold_ms = cfg.d3d12_pso_threshold_ms;
    thresholds.vram_demoted_threshold_mb = cfg.vram_demoted_threshold_mb;
    thresholds.mem_alloc_threshold_mb = cfg.mem_alloc_threshold_mb;
    thresholds.mem_trim_threshold_mb = cfg.mem_trim_threshold_mb;
    thresholds.mem_physical_latency_us = cfg.mem_physical_latency_us;
    thresholds.dwm_min_missed_vblanks = cfg.dwm_min_missed_vblanks;
    if (cfg.smi_threshold_manual || cfg.smi_severity_threshold_ms != 33.3) {
        thresholds.auto_scale_smi = false;
    }
    return thresholds;
}

[[nodiscard]] inline ProviderContext build_provider_context(
    bool user_active,
    bool kernel_active,
    const ProviderStatus& status,
    const EtwSessionConfig& etw_config,
    uint32_t events_lost = 0,
    uint32_t buffers_lost = 0) noexcept
{
    ProviderContext p_ctx;
    p_ctx.kernel_dpc_active = kernel_active && etw_config.enable_kernel_dpc && status.kernel_dpc_enabled;
    p_ctx.kernel_disk_active = kernel_active && etw_config.enable_kernel_disk && status.kernel_disk_enabled;
    p_ctx.kernel_cswitch_active = kernel_active && etw_config.enable_kernel_cswitch && status.kernel_cswitch_enabled;
    p_ctx.user_dxgi_active = user_active && etw_config.enable_dxgi && status.dxgi_enabled;
    p_ctx.user_audio_active = user_active && etw_config.enable_audio && status.audio_enabled;
    p_ctx.user_dxgkrnl_active = user_active && etw_config.enable_dxgkrnl && status.dxgkrnl_enabled;
    p_ctx.user_dwm_active = user_active && etw_config.enable_dwm_core && status.dwm_core_enabled;
    p_ctx.kernel_pagefault_active = kernel_active && etw_config.enable_kernel_pagefault && status.kernel_pagefault_enabled;
    p_ctx.user_processor_power_active = user_active && etw_config.enable_processor_power && status.processor_power_enabled;
    p_ctx.user_antimalware_active = user_active && etw_config.enable_antimalware && status.antimalware_enabled;
    p_ctx.user_d3d12_active = user_active && etw_config.enable_d3d12 && status.d3d12_enabled;
    p_ctx.user_vram_paging_active = user_active && etw_config.enable_dxgkrnl && status.dxgkrnl_enabled;
    // Note: Kernel-Memory provider runs on the user trace session, not the NT Kernel Logger
    p_ctx.kernel_memory_active = user_active && etw_config.enable_kernel_memory && status.kernel_memory_enabled;
    p_ctx.etw_events_lost = events_lost;
    p_ctx.etw_buffers_lost = buffers_lost;
    return p_ctx;
}

[[nodiscard]] inline ProviderContext build_provider_context(
    const EtwSessionManager& session_mgr,
    const EtwSessionConfig& etw_config) noexcept
{
    return build_provider_context(
        session_mgr.is_user_session_active(),
        session_mgr.is_kernel_session_active(),
        session_mgr.provider_status(),
        etw_config,
        session_mgr.events_lost(),
        session_mgr.buffers_lost()
    );
}

inline void capture_trigger_snapshot(
    EtwSessionManager& session_mgr,
    FlightRecorder& flight_recorder,
    uint64_t from_qpc,
    uint64_t to_qpc,
    std::vector<EtwEventRecord>& snapshot_buffer,
    uint64_t& out_drops)
{
    session_mgr.flush_buffers();
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(POST_TRIGGER_DRAIN_BUDGET_MS);
    while (session_mgr.last_processed_qpc() < to_qpc && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(POST_TRIGGER_DRAIN_STEP_MS));
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(POST_TRIGGER_DRAIN_STEP_MS));

    out_drops = 0;
    flight_recorder.snapshot(from_qpc, to_qpc, snapshot_buffer, &out_drops);
}

inline bool save_per_trigger_reports(
    const DiagnosticReport& report,
    const std::filesystem::path& dir,
    uint32_t report_count,
    uint64_t current_qpc,
    bool redact,
    JsonReporter& reporter,
    std::string_view log_prefix,
    IdRemapper* remapper = nullptr)
{
    bool ok = true;
    const std::string json_name = "stutto_report_" + std::to_string(report_count + 1) + "_" + std::to_string(current_qpc) + ".json";
    if (reporter.save_to_file(report, dir / json_name, redact, remapper)) {
        rotate_directory_by_prefix(dir, "stutto_report_", ".json", 100);
    } else {
        std::osyncstream(std::cerr) << log_prefix << "Failed to write report to '" << utf16_to_utf8((dir / json_name).native()) << "'\n";
        ok = false;
    }
    const std::string csv_name = "stutto_pacing_" + std::to_string(report_count + 1) + "_" + std::to_string(current_qpc) + ".csv";
    if (csv::export_to_file(report, dir / csv_name)) {
        rotate_directory_by_prefix(dir, "stutto_pacing_", ".csv", 100);
    } else {
        std::osyncstream(std::cerr) << log_prefix << "Failed to export pacing CSV to '" << utf16_to_utf8((dir / csv_name).native()) << "'\n";
        ok = false;
    }
    return ok;
}

inline void drain_filtered_events(TriggerEngine& engine, NdjsonWriter& writer, int max_count = -1) {
    FilteredEvent fe;
    int drained = 0;
    while ((max_count < 0 || drained < max_count) && engine.pop_filtered_event(fe)) {
        EtwEventRecord rec{};
        rec.qpc_timestamp  = fe.qpc_timestamp;
        rec.duration_us    = saturating_double_to_u32(fe.duration_ms * 1000.0);
        rec.pid            = fe.target_pid;
        rec.tid            = fe.target_tid;
        rec.cpu_index      = fe.cpu_index;
        rec.category       = static_cast<uint16_t>(EventCategory::TRIGGER_FILTERED);
        rec.event_id       = fe.reason;
        rec.flags          = fe.source;
        rec.auxiliary_data = static_cast<uint64_t>(fe.severity) | (static_cast<uint64_t>(fe.filter_kind) << 4);
        writer.push(rec);
        ++drained;
    }
}

} // namespace stuttometer::session_helpers
