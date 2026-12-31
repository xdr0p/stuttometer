#include <algorithm>
#include <cstring>
#include "stuttometer/constants.hpp"
#include "stuttometer/internal/dxgkrnl_layout.hpp"
#include "stuttometer/etw_session.hpp"
#include "stuttometer/privilege_utils.hpp"

namespace stuttometer {

void EtwSessionManager::handle_dxgkrnl_flip_event(PEVENT_RECORD p_event, EtwEventRecord& rec, const EventContext& ctx) noexcept {
    if ((p_event->EventHeader.Flags & EVENT_HEADER_FLAG_32_BIT_HEADER) != 0) {
        return;
    }
    rec.category = static_cast<uint16_t>(EventCategory::DXGKRNL_MMIOFLIP);

    uint32_t vidpn_source_id = 0;
    uint64_t allocation_ptr = 0;
    uint32_t flip_present_id = 0;

    // Verified offsets for Task 17 (Event 116: MMIOFlip):
    // Offset 8 (4B): VidPnSourceId, Offset 16 (8B): FlipToDriverAllocation, Offset 36 (4B): FlipPresentId
    if (p_event->UserDataLength < dxgkrnl_layout::task17::MIN_PAYLOAD_LEN_BASIC || !p_event->UserData) {
        emit_ndjson_only(rec);
        return;
    }
    const auto* raw = static_cast<const uint8_t*>(p_event->UserData);
    std::memcpy(&vidpn_source_id, raw + dxgkrnl_layout::task17::OFFSET_VIDPN_SOURCE_ID, sizeof(uint32_t));
    std::memcpy(&allocation_ptr, raw + dxgkrnl_layout::task17::OFFSET_FLIP_TO_DRIVER_ALLOCATION, sizeof(uint64_t));
    if (p_event->UserDataLength >= dxgkrnl_layout::task17::MIN_PAYLOAD_LEN_EXTENDED) {
        std::memcpy(&flip_present_id, raw + dxgkrnl_layout::task17::OFFSET_FLIP_PRESENT_ID, sizeof(uint32_t));
    }

    // Offset drift detection: if the hardcoded offsets in dxgkrnl_layout.hpp ever
    // shift on a future Windows build, vidpn_source_id will decode as garbage.
    // Real values are typically 0-3 (one per display output); allow a generous
    // upper bound and treat anything beyond as a signal that parsing has drifted.
    // Log once per process and continue emitting the event for data fidelity.
    constexpr uint32_t VIDPN_SOURCE_ID_SANITY_MAX = 64;
    if (vidpn_source_id > VIDPN_SOURCE_ID_SANITY_MAX) {
        if (!dxgkrnl_offset_drift_latched_.exchange(true, std::memory_order_relaxed)) {
            dxgkrnl_offset_drift_vidpn_.store(vidpn_source_id, std::memory_order_relaxed);
            dxgkrnl_offset_drift_pending_.store(true, std::memory_order_release);
        }
        // Continue — the event is still emitted below; this is observability only.
    }

    rec.auxiliary_data = allocation_ptr;
    rec.payload.dxgi.present_flags = vidpn_source_id;
    rec.payload.dxgi.frame_index = flip_present_id;

    const uint64_t flip_key = make_flip_key(vidpn_source_id, allocation_ptr, ctx.pid);
    LastFlipEntry last_entry{};
    bool has_prev = last_flip_table_.lookup(flip_key, last_entry);
    uint64_t prev_qpc = has_prev ? last_entry.last_flip_qpc : 0;

    double delivery_ms = 0.0;
    bool is_baseline = true;

    if (has_prev && prev_qpc > 0 && ctx.timestamp > prev_qpc) {
        uint64_t delta_qpc = ctx.timestamp - prev_qpc;
        double delta_us = qpc_delta_to_us(delta_qpc, qpc_freq_);
        if (delta_us <= static_cast<double>(PAUSE_CEILING_US)) { // 2.0s ceiling for loading / Alt-Tab
            delivery_ms = delta_us / 1000.0;
            is_baseline = false;
            rec.duration_us = static_cast<uint32_t>(delta_us);
        }
    }

    if (!has_prev || ctx.timestamp >= prev_qpc) {
        last_flip_table_.insert(flip_key, { ctx.timestamp, ctx.pid, ctx.tid });
    }

    emit_event(*ctx.recorder, rec, true, RingLane::USER);

    // DWM/System Filtering (S1, N-3):
    // In DWM-composed borderless mode, flips originate from DWM/System (PID 4) and are filtered here;
    // DXGI_PRESENT_STUTTER and DWM_GLITCH handle composed presentation.
    const uint32_t dwm_pid = cached_dwm_pid_.load(std::memory_order_relaxed);
    if (ctx.pid == 0 || ctx.pid == 4 || ctx.pid == 0xFFFFFFFFU || (dwm_pid != 0 && ctx.pid == dwm_pid)) {
        return;
    }

    if (!is_baseline && delivery_ms > 0.0) {
        ctx.engine->on_kernel_frame_stall(ctx.pid, ctx.tid, delivery_ms, ctx.timestamp, flip_key, ctx.cpu);
    }
}

void EtwSessionManager::handle_dxgkrnl_present_event(PEVENT_RECORD /*p_event*/, EtwEventRecord& /*rec*/, const EventContext& /*ctx*/) noexcept {
    // Task 68 (Id 105/106) is Microsoft-Windows-DxgKrnl Profiler, not Present (Q6=B).
    // Removed; EventCategory::DXGKRNL_PRESENT (21) remains reserved to preserve enum numbering.
}

void EtwSessionManager::handle_dxgkrnl_vsync_event(PEVENT_RECORD /*p_event*/, EtwEventRecord& rec, const EventContext& ctx) noexcept {
    rec.category = static_cast<uint16_t>(EventCategory::DXGKRNL_VSYNCDPC);
    emit_event(*ctx.recorder, rec, true, RingLane::USER);
}

void EtwSessionManager::handle_dxgkrnl_vidmm_event(PEVENT_RECORD p_event, EtwEventRecord& rec, const EventContext& ctx) noexcept {
    rec.category = static_cast<uint16_t>(EventCategory::DXGKRNL_VRAM_PAGING);
    const auto& desc = p_event->EventHeader.EventDescriptor;
    if ((p_event->EventHeader.Flags & EVENT_HEADER_FLAG_32_BIT_HEADER) != 0) {
        return;
    }
    if (ctx.event_id == 370 && desc.Task == 222 && desc.Opcode == 0 && desc.Version == 0) {
        bool data_ok = false;
        if (p_event->UserDataLength >= 31 && p_event->UserData) {
            uint64_t commitment = 0;
            uint32_t process_id = 0;
            const auto* raw = static_cast<const uint8_t*>(p_event->UserData);
            std::memcpy(&commitment, raw + 0, sizeof(uint64_t));
            std::memcpy(&process_id, raw + 24, sizeof(uint32_t));

            if (commitment > 0) {
                rec.pid = (process_id != 0) ? process_id : ctx.pid;
                rec.auxiliary_data = commitment;
                rec.flags = EventFlags::VRAM_DEMOTED_COMMITMENT;
                data_ok = true;
            }
        }
        emit_event(*ctx.recorder, rec, data_ok, RingLane::USER);
        return;
    }
    if (ctx.event_id == 367 && desc.Task == 219 && desc.Opcode == 0 && desc.Version == 0) {
        if (p_event->UserDataLength >= 31 && p_event->UserData) {
            uint64_t new_usage = 0;
            uint32_t process_id = 0;
            uint8_t memory_segment_group = 0;
            const auto* raw = static_cast<const uint8_t*>(p_event->UserData);
            std::memcpy(&new_usage, raw + 0, sizeof(uint64_t));
            std::memcpy(&process_id, raw + 24, sizeof(uint32_t));
            std::memcpy(&memory_segment_group, raw + 30, sizeof(uint8_t));

            if (memory_segment_group == 1 && new_usage > 0) {
                rec.pid = (process_id != 0) ? process_id : ctx.pid;
                rec.auxiliary_data = new_usage;
                rec.flags = EventFlags::VRAM_USAGE_OVER_BUDGET;
            }
        }
        emit_ndjson_only(rec);
        return;
    }
}

void EtwSessionManager::handle_dxgkrnl_paging_event(PEVENT_RECORD p_event, EtwEventRecord& rec, const EventContext& ctx) noexcept {
    // Verified x64 PagingOpMapApertureSegment2 (Task 318, Id 510, Op 0, Ver 0):
    // 56 bytes total, NumberOfPages (UINT64) @40, Flags (UINT32) @48.
    const auto& desc = p_event->EventHeader.EventDescriptor;
    if ((p_event->EventHeader.Flags & EVENT_HEADER_FLAG_32_BIT_HEADER) != 0 ||
        ctx.event_id != 510 || desc.Task != 318 || desc.Opcode != 0 || desc.Version != 0) {
        return;
    }
    rec.category = static_cast<uint16_t>(EventCategory::DXGKRNL_VRAM_PAGING);
    if (p_event->UserDataLength >= 56 && p_event->UserData) {
        uint64_t number_of_pages = 0;
        const auto* raw = static_cast<const uint8_t*>(p_event->UserData);
        std::memcpy(&number_of_pages, raw + 40, sizeof(uint64_t));

        if (number_of_pages > 0) {
            rec.auxiliary_data = pages_to_bytes_saturated(number_of_pages);
            rec.flags = EventFlags::VRAM_PAGING_TRANSFER;
        }
    }
    emit_ndjson_only(rec);
}

} // namespace stuttometer
