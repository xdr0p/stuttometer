#include <algorithm>
#include <cstring>
#include "stuttometer/constants.hpp"
#include "stuttometer/etw_session.hpp"
#include "stuttometer/privilege_utils.hpp"

namespace stuttometer {

namespace {
[[nodiscard]] constexpr bool valid_trim_target(uint32_t pid) noexcept {
    return pid != 0 && pid != 4; // 0 = System Idle, 4 = System
}
} // namespace

// Verified 2026-10-09 against Microsoft-Windows-Kernel-Memory manifest on
// Windows 11 Pro (build 26200.9457): WorkingSetOutSwapStart/Stop emit only
// EventId 4/5 (v0/v1). No additional variants observed.
void EtwSessionManager::handle_kernel_memory_event(
    PEVENT_RECORD p_event, EtwEventRecord& rec, const EventContext& ctx
) noexcept {
    const auto& desc = p_event->EventHeader.EventDescriptor;
    if ((p_event->EventHeader.Flags & EVENT_HEADER_FLAG_32_BIT_HEADER) != 0) {
        return;
    }
    if (ctx.event_id == 4 && desc.Task == 4 && desc.Opcode == 1 && desc.Version <= 1) { // WorkingSetOutSwap Start
        rec.category = static_cast<uint16_t>(EventCategory::MEM_WORKING_SET_TRIM);
        if (p_event->UserDataLength >= 4 && p_event->UserData) {
            uint32_t target_proc = 0;
            std::memcpy(&target_proc, p_event->UserData, sizeof(uint32_t));
            if (valid_trim_target(target_proc)) {
                WorkingSetTrimInFlight entry{};
                entry.start_qpc = ctx.timestamp;
                entry.pid = target_proc;
                in_flight_ws_trims_.insert(static_cast<uint64_t>(target_proc), entry);
            }
        }
        emit_ndjson_only(rec);
        return;
    }
    if (ctx.event_id == 5 && desc.Task == 4 && desc.Opcode == 2 && desc.Version <= 1) { // WorkingSetOutSwap Stop
        rec.category = static_cast<uint16_t>(EventCategory::MEM_WORKING_SET_TRIM);
        bool data_ok = false;
        const size_t min_len = (desc.Version == 0) ? 12U : 16U;
        if (p_event->UserDataLength >= min_len && p_event->UserData) {
            const auto* raw = static_cast<const uint8_t*>(p_event->UserData);
            uint32_t target_proc = 0;
            uint32_t status = 0;
            uint64_t pages_processed = 0;
            std::memcpy(&target_proc, raw + 0, sizeof(uint32_t));
            std::memcpy(&status, raw + 4, sizeof(uint32_t));
            if (desc.Version == 0) {
                uint32_t pages32 = 0;
                std::memcpy(&pages32, raw + 8, sizeof(uint32_t));
                pages_processed = pages32;
            } else {
                std::memcpy(&pages_processed, raw + 8, sizeof(uint64_t));
            }

            WorkingSetTrimInFlight start_entry{};
            const bool had_start = valid_trim_target(target_proc) &&
                in_flight_ws_trims_.find_and_erase(
                    static_cast<uint64_t>(target_proc), start_entry);

            // Keep unpaired Id=5 trims (correlator scores by bytes trimmed even when duration_us == 0);
            // reject only malformed payloads or non-zero NTSTATUS.
            if (status == 0) {
                rec.pid = target_proc;
                rec.auxiliary_data = pages_to_bytes_saturated(pages_processed);
                rec.flags = EventFlags::MEM_WS_TRIM_OUTSWAP;
                if (had_start) {
                    rec.duration_us = clamped_qpc_delta_us(
                        ctx.timestamp, start_entry.start_qpc, qpc_freq_,
                        KERNEL_SINGLE_EVENT_CAP_US);
                }
                data_ok = true;
            }
        }
        emit_event(*ctx.recorder, rec, data_ok, RingLane::USER);
        return;
    }
    const bool is_mdl_alloc  = (ctx.event_id == 10 && desc.Task == 7 && desc.Opcode == 0 && desc.Version <= 1);
    const bool is_cont_alloc = (ctx.event_id == 11 && desc.Task == 8 && desc.Opcode == 0 && desc.Version <= 1);
    if (is_mdl_alloc || is_cont_alloc) { // Mdl / Cont Allocation
        rec.category = static_cast<uint16_t>(EventCategory::MEM_PHYSICAL_ALLOC);
        bool data_ok = false;
        if (p_event->UserDataLength >= 16 && p_event->UserData) {
            const auto* raw = static_cast<const uint8_t*>(p_event->UserData);
            uint64_t dur_us = 0;
            uint64_t total_bytes = 0;
            std::memcpy(&dur_us, raw + 0, sizeof(uint64_t));
            std::memcpy(&total_bytes, raw + 8, sizeof(uint64_t));

            // Payload-supplied duration (NOT a QPC delta). Saturate at cap.
            rec.duration_us = static_cast<uint32_t>(std::min(dur_us, KERNEL_SINGLE_EVENT_CAP_US));
            rec.auxiliary_data = total_bytes;
            rec.flags = EventFlags::MEM_PHYSICAL_CONTIGUOUS;
            data_ok = true;
        }
        emit_event(*ctx.recorder, rec, data_ok, RingLane::USER);
        return;
    }
}

} // namespace stuttometer
