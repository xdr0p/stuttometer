#include <algorithm>
#include <atomic>
#include <cstring>
#include "stuttometer/etw_session.hpp"
#include "stuttometer/privilege_utils.hpp"

namespace stuttometer {

namespace {
[[nodiscard]] inline uint64_t mix_d3d12_task_key(uint64_t base_key, uint16_t task) noexcept {
    uint64_t k = base_key ^ (static_cast<uint64_t>(task) * 0x9E3779B97F4A7C15ULL);
    k ^= (k >> 30);
    k *= 0xBF58476D1CE4E5B9ULL;
    k ^= (k >> 27);
    k *= 0x94D049BB133111EBULL;
    k ^= (k >> 31);
    return (k != 0) ? k : 1ULL;
}
} // namespace

void EtwSessionManager::handle_dxgi_event(
    PEVENT_RECORD p_event, EtwEventRecord& rec, const EventContext& ctx
) noexcept {
    rec.category = static_cast<uint16_t>(EventCategory::DXGI);
    constexpr uint32_t DXGI_SENTINEL = 0xFFFFFFFFU;
    const uint64_t present_flight_key = make_present_flight_key(
        ctx.pid, ctx.tid, ctx.event_id == 55 || ctx.event_id == 56);

    if (ctx.event_id == 42 || ctx.event_id == 55) { // Present Start / PresentMultiplaneOverlay Start
        // Verified against Microsoft-Windows-DXGI manifest & PresentMon (PresentStartArgs /
        // PresentMultiplaneOverlayStartArgs):
        //   @0             pIDXGISwapChain (pointer: 8B on x64 / 4B on WOW64 32-bit)
        //   @ptr_size      Flags           (4B, uint32_t)
        //   @ptr_size + 4  SyncInterval    (4B, uint32_t)
        // NDJSON line schema v3 carries sync_interval / present_flags losslessly via payload "p".
        const bool is_32bit = (p_event->EventHeader.Flags & EVENT_HEADER_FLAG_32_BIT_HEADER) != 0;
        const size_t ptr_size = is_32bit ? 4U : 8U;

        uint64_t swapchain_ptr = 0;
        if (p_event->UserDataLength >= ptr_size && p_event->UserData) {
            if (is_32bit) {
                uint32_t ptr32 = 0;
                std::memcpy(&ptr32, p_event->UserData, sizeof(uint32_t));
                swapchain_ptr = ptr32;
            } else {
                std::memcpy(&swapchain_ptr, p_event->UserData, sizeof(uint64_t));
            }
        }

        uint32_t sync_interval = DXGI_SENTINEL;
        uint32_t present_flags = DXGI_SENTINEL;
        if (p_event->UserDataLength >= ptr_size + 8 && p_event->UserData) {
            const auto* raw = static_cast<const uint8_t*>(p_event->UserData);
            uint32_t raw_flags = 0;
            uint32_t raw_sync = 0;
            std::memcpy(&raw_flags, raw + ptr_size, sizeof(uint32_t));
            std::memcpy(&raw_sync, raw + ptr_size + 4, sizeof(uint32_t));
            if (raw_sync <= 4U) {
                sync_interval = raw_sync;
                present_flags = raw_flags;
            } else {
                if (!dxgi_layout_drift_latched_.exchange(true, std::memory_order_relaxed)) {
                    dxgi_layout_drift_event_id_.store(ctx.event_id, std::memory_order_relaxed);
                    dxgi_layout_drift_raw_sync_.store(raw_sync, std::memory_order_relaxed);
                    dxgi_layout_drift_pending_.store(true, std::memory_order_release);
                }
            }
        } else {
            if (!dxgi_short_payload_latched_.exchange(true, std::memory_order_relaxed)) {
                dxgi_short_payload_event_id_.store(ctx.event_id, std::memory_order_relaxed);
                dxgi_short_payload_len_.store(p_event->UserDataLength, std::memory_order_relaxed);
                dxgi_short_payload_pending_.store(true, std::memory_order_release);
            }
        }

        rec.auxiliary_data = swapchain_ptr;
        rec.payload.dxgi_present = { sync_interval, present_flags };
        in_flight_present_.insert(present_flight_key, { ctx.timestamp, swapchain_ptr, ctx.pid, ctx.tid, sync_interval, present_flags });
        emit_ndjson_only(rec);
        return;
    }

    if (ctx.event_id == 43 || ctx.event_id == 56) { // Present Stop / PresentMultiplaneOverlay Stop
        rec.auxiliary_data = 0;
        PresentInFlight present_data{};
        const bool has_in_flight = in_flight_present_.find_and_erase(present_flight_key, present_data);

        // Always push Event 43/56 to flight recorder and ndjson writer (N-2)
        // If orphaned (no matching Event 42/55), fallback skips inter-frame calculation to prevent baseline pollution
        if (has_in_flight && present_data.pid == ctx.pid) {
            rec.payload.dxgi_present = { present_data.sync_interval, present_data.present_flags };

            int32_t present_result = 0;
            const bool has_result = (p_event->UserDataLength >= sizeof(int32_t) && p_event->UserData != nullptr);
            if (has_result) {
                std::memcpy(&present_result, p_event->UserData, sizeof(int32_t));
            }
            const bool is_present_test =
                (present_data.present_flags != DXGI_SENTINEL) &&
                ((present_data.present_flags & 0x00000001U) != 0);
            const bool present_failed = (present_result != 0);
            if (is_present_test || present_failed) {
                emit_ndjson_only(rec);
                return;
            }

            const uint64_t start_qpc = present_data.start_qpc;
            const uint64_t swapchain_ptr = present_data.swapchain_ptr;
            const uint64_t swapchain_key = make_swapchain_key(ctx.pid, swapchain_ptr);

            LastPresentEntry last_entry{};
            const bool has_prev = last_present_table_.lookup(swapchain_key, last_entry);
            const bool one_way_promotion =
                has_prev &&
                last_entry.last_dup_qpc > 0 &&
                last_entry.last_dup_stop_id == ctx.event_id &&
                ctx.timestamp > last_entry.last_dup_qpc;
            const uint64_t prev_qpc = one_way_promotion
                ? last_entry.last_dup_qpc
                : (has_prev ? last_entry.last_present_qpc : 0);
            const uint16_t prev_stop_id = one_way_promotion
                ? last_entry.last_dup_stop_id
                : (has_prev ? last_entry.last_stop_event_id : 0);

            const PresentDeltaResult delta_res = calculate_effective_present_duration(
                ctx.timestamp,
                prev_qpc,
                start_qpc,
                qpc_freq_,
                PAUSE_CEILING_US,
                ctx.engine->vblank_interval_ms(),
                ctx.event_id,
                prev_stop_id
            );

            // Tag duplicate present path artifacts before pushing so the flight recorder and NDJSON
            // stream carry the flag for data fidelity and the correlator can filter them from the
            // exported frame timeline. Preserve the canonical swapchain boundary in
            // last_present_table_ on alternating duplicates, while recording the duplicate stop
            // so a one-way MPO promotion (43 -> 56 -> 56) adopts the new path without a 2x spike.
            if (delta_res.is_duplicate_present_path) {
                rec.flags |= EventFlags::DXGI_DUPLICATE_PRESENT_PATH;
                if (has_prev) {
                    last_entry.last_dup_qpc = ctx.timestamp;
                    last_entry.last_dup_stop_id = ctx.event_id;
                    last_present_table_.insert(swapchain_key, last_entry);
                }
            } else if (!has_prev || ctx.timestamp >= prev_qpc) {
                last_present_table_.insert(swapchain_key, { ctx.timestamp, 0, ctx.pid, ctx.tid, ctx.event_id, 0 });
            }

            // Emit cap: inter-frame semantics are bounded by the pause ceiling. A Stop
            // whose effective duration exceeds the pause ceiling is either a baseline
            // reset or a stale pairing; emit the event for raw-stream data fidelity but
            // bound the reported duration at the pause ceiling. The trigger path handles
            // baseline-reset exclusion independently below.
            const uint64_t emit_dur_us =
                std::min(delta_res.effective_dur_us, PAUSE_CEILING_US);
            rec.duration_us = static_cast<uint32_t>(emit_dur_us);
            emit_event(*ctx.recorder, rec, true, RingLane::USER);

            // Guard pacing ingestion: duplicates must not pollute the rolling baseline, SessionBenchmark,
            // or trigger reports. The flight recorder push and NDJSON write above are unconditional so
            // that all Stop events remain observable in the raw stream.
            // NOTE: Standard DXGI (42/43) and MPO (55/56) use distinct in-flight keys via
            // make_present_flight_key() so nested/interleaved 42->55->43->56 on the same thread pair
            // independently without clobbering. Dedup operates on last_present_table_ inter-Stop deltas
            // and Stop-id identity (43 <-> 56).
            // In untargeted (Monitor-All) mode, DWM is event-driven and stops presenting when the
            // desktop is idle; inter-present gaps reflect idle time rather than frame stalls.
            // Raw events are already emitted above for FlightRecorder/NDJSON fidelity, and real
            // compositor stalls remain covered by DWM_GLITCH. Explicit DWM targeting still triggers.
            const uint32_t dwm_pid = cached_dwm_pid_.load(std::memory_order_relaxed);
            const uint32_t active_target = ctx.engine->active_target_pid();
            const bool is_untargeted_dwm =
                (active_target == 0) && (dwm_pid != 0) && (ctx.pid == dwm_pid);

            if (!delta_res.is_baseline_reset && delta_res.effective_dur_us > 0 &&
                !delta_res.is_duplicate_present_path && !is_untargeted_dwm) {
                const double dur_ms = delta_res.effective_dur_us / 1000.0;
                ctx.engine->on_dxgi_present(
                    ctx.pid, ctx.tid, dur_ms, ctx.timestamp, swapchain_key, ctx.cpu);
            }
        } else {
            rec.payload.dxgi_present = { 0xFFFFFFFFU, 0xFFFFFFFFU };
            emit_event(*ctx.recorder, rec, true, RingLane::USER);
        }
        return;
    }

    emit_ndjson_only(rec);
}

void EtwSessionManager::handle_d3d12_event(
    PEVENT_RECORD p_event, EtwEventRecord& rec, const EventContext& ctx
) noexcept {
    const auto& desc = p_event->EventHeader.EventDescriptor;
    const uint16_t task = desc.Task;
    const uint8_t op = desc.Opcode;
    if (desc.Version != 0) return;

    // Exact manifest-verified Task/EventId/Opcode branches (no speculative offset guessing):
    //   Task 29 (GraphicsPipelineState): Id 63 Op 1 Start, Id 64 Op 2 Stop — 2*ptr (Device@0, PSO@ptr_size)
    //   Task 66 (CreatePipelineStateObject): Id 155 Op 1 Start, Id 156 Op 2 Stop — 0 bytes
    //   Task 67 (CreateStateObject): Id 157 Op 1 Start, Id 158 Op 2 Stop — 0 bytes
    const bool is_t29_start = (task == 29 && ctx.event_id == 63 && op == 1);
    const bool is_t29_stop  = (task == 29 && ctx.event_id == 64 && op == 2);
    const bool is_t66_start = (task == 66 && ctx.event_id == 155 && op == 1);
    const bool is_t66_stop  = (task == 66 && ctx.event_id == 156 && op == 2);
    const bool is_t67_start = (task == 67 && ctx.event_id == 157 && op == 1);
    const bool is_t67_stop  = (task == 67 && ctx.event_id == 158 && op == 2);

    const bool is_start = is_t29_start || is_t66_start || is_t67_start;
    const bool is_stop  = is_t29_stop  || is_t66_stop  || is_t67_stop;
    if (!is_start && !is_stop) return;

    rec.category = static_cast<uint16_t>(EventCategory::D3D12_PSO_CREATE);
    const bool is_32bit = (p_event->EventHeader.Flags & EVENT_HEADER_FLAG_32_BIT_HEADER) != 0;
    const size_t ptr_size = is_32bit ? 4U : 8U;
    uint64_t pso_ptr = 0;
    if (is_t29_start || is_t29_stop) {
        if (p_event->UserDataLength < (2 * ptr_size) || p_event->UserData == nullptr) {
            return;
        }
        const auto* raw = static_cast<const uint8_t*>(p_event->UserData);
        if (is_32bit) {
            uint32_t ptr32 = 0;
            std::memcpy(&ptr32, raw + ptr_size, sizeof(uint32_t));
            pso_ptr = ptr32;
        } else {
            std::memcpy(&pso_ptr, raw + ptr_size, sizeof(uint64_t));
        }
    }

    uint64_t pso_key = 0;
    const auto& act = p_event->EventHeader.ActivityId;
    if (!IsEqualGUID(act, GUID_NULL)) {
        pso_key = mix_d3d12_task_key(activity_id_to_key(act), task);
    } else if ((is_t29_start || is_t29_stop) && pso_ptr != 0) {
        const uint64_t base = make_pso_key(ctx.tid, pso_ptr) ^ (static_cast<uint64_t>(ctx.pid) << 32);
        pso_key = mix_d3d12_task_key(base, task);
    } else if ((is_t66_start || is_t66_stop || is_t67_start || is_t67_stop) && ctx.tid != 0) {
        // Synchronous per-thread 0-byte API calls (CreatePipelineStateObject / CreateStateObject)
        const uint64_t base = (static_cast<uint64_t>(ctx.pid) << 32) | ctx.tid;
        pso_key = mix_d3d12_task_key(base, task);
    }
    if (pso_key == 0) {
        return;
    }

    uint16_t flags = EventFlags::NONE;
    if (task == 29) {
        flags |= EventFlags::D3D12_GRAPHICS_PSO;
    } else if (task == 67) {
        flags |= EventFlags::D3D12_COMPUTE_PSO;
    }

    if (is_start) { // win:Start
        in_flight_pso_table_.insert(pso_key, { ctx.timestamp, ctx.pid, ctx.tid, pso_ptr, flags });
        rec.flags = flags;
        rec.auxiliary_data = pso_ptr;
        emit_ndjson_only(rec);
        return;
    }

    // win:Stop
    PsoInFlight pso_data{};
    const bool found = in_flight_pso_table_.find_and_erase(pso_key, pso_data);
    if (found) {
        rec.duration_us = clamped_qpc_delta_us(
            ctx.timestamp, pso_data.start_qpc, qpc_freq_, KERNEL_SINGLE_EVENT_CAP_US);
        if (flags == EventFlags::NONE) flags = pso_data.flags;
        if (pso_ptr == 0) pso_ptr = pso_data.pso_ptr;
    }
    rec.flags = flags;
    rec.auxiliary_data = pso_ptr;
    const bool data_ok = found && (rec.duration_us > 0);
    emit_event(*ctx.recorder, rec, data_ok, RingLane::USER);
}

} // namespace stuttometer
