#include <atomic>
#include <algorithm>
#include <cstring>
#include "stuttometer/constants.hpp"
#include "stuttometer/etw_session.hpp"
#include "stuttometer/privilege_utils.hpp"
#include "stuttometer/internal/etw_kernel_opcodes.hpp"
#include "stuttometer/internal/timebase.hpp"

namespace stuttometer {

namespace {
enum class DpcUnpackResult : uint8_t {
    Ok = 0,
    EmptyOrNull = 1,
    ShortLegacyPayload = 2
};

// Shared DPC/ISR completion unpack. Handles >=16-byte (64-bit InitialTime) MOF
// schemas. Legacy 12-byte (32-bit InitialTime) and malformed 13..15-byte payloads
// are rejected without over-read; callers count ShortLegacyPayload atomically.
[[nodiscard]] inline DpcUnpackResult unpack_dpc_isr(
    const EVENT_RECORD* ev, uint64_t& out_initial_time, uint64_t& out_routine
) noexcept {
    if ((ev->EventHeader.Flags & EVENT_HEADER_FLAG_32_BIT_HEADER) != 0) {
        return DpcUnpackResult::EmptyOrNull;
    }
    // 12-byte MOF schema uses a 32-bit InitialTime (lower 32 bits of QPC at DPC start).
    // On x64 with ClientContext=1, ctx.timestamp is a full 64-bit QPC value, so
    // zero-extending the truncated field produces a garbage delta and silently
    // yields duration_us = 0 after the cap check. Modern Win10/11 (19041+) emits the
    // 16-byte form. Reject payloads < 16 bytes rather than misparsing them.
    if (!ev->UserData || ev->UserDataLength == 0) {
        return DpcUnpackResult::EmptyOrNull;
    }
    if (ev->UserDataLength < 16) {
        return DpcUnpackResult::ShortLegacyPayload;
    }
    const auto* raw = static_cast<const uint8_t*>(ev->UserData);
    std::memcpy(&out_initial_time, raw, sizeof(uint64_t));
    std::memcpy(&out_routine, raw + 8, sizeof(uint64_t));
    return DpcUnpackResult::Ok;
}

// Normalizes sentinel PID 0xFFFFFFFF to 0 and resolves missing PIDs via tid_to_pid_.
[[nodiscard]] inline uint32_t normalize_and_resolve_pid(
    uint32_t raw_pid,
    uint32_t tid,
    internal::SetAssociativeCache<TidPidEntry, 32768, 8>& tid_to_pid
) noexcept {
    const uint32_t pid = (raw_pid == 0xFFFFFFFFU) ? 0U : raw_pid;
    if (pid != 0U) {
        return pid;
    }
    if (tid != 0U && tid != 0xFFFFFFFFU) {
        TidPidEntry entry{};
        if (tid_to_pid.lookup(tid, entry) && entry.pid != 0U && entry.pid != 0xFFFFFFFFU) {
            return entry.pid;
        }
    }
    return 0U;
}

// Timebase helpers (FILETIME_TICKS_PER_SEC, MIN_VALID_FILETIME, filetime_to_qpc) live in internal/timebase.hpp.
} // namespace

void EtwSessionManager::handle_nt_dpc_isr_event(
    PEVENT_RECORD p_event, EtwEventRecord& rec, const EventContext& ctx
) noexcept {
    const auto& d = p_event->EventHeader.EventDescriptor;

    const bool is_dpc =
        ctx.opcode == KERNEL_OPCODE_DPC_CLASSIC || ctx.event_id == KERNEL_OPCODE_DPC_CLASSIC ||
        ctx.opcode == KERNEL_OPCODE_DPC         || ctx.event_id == KERNEL_OPCODE_DPC ||
        ctx.opcode == KERNEL_OPCODE_TIMER       || ctx.event_id == KERNEL_OPCODE_TIMER ||
        (d.Task == 1 && ctx.opcode == 2);

    const bool is_isr =
        ctx.opcode == KERNEL_OPCODE_ISR_CLASSIC || ctx.event_id == KERNEL_OPCODE_ISR_CLASSIC ||
        ctx.opcode == KERNEL_OPCODE_ISR_MSI     || ctx.event_id == KERNEL_OPCODE_ISR_MSI ||
        (d.Task == 2 && ctx.opcode == 2);

    if (is_dpc || is_isr) {
        rec.category = static_cast<uint16_t>(is_dpc ? EventCategory::DPC : EventCategory::ISR);

        uint64_t initial_time = 0;
        uint64_t routine = 0;
        const DpcUnpackResult unpack_res = unpack_dpc_isr(p_event, initial_time, routine);
        if (unpack_res == DpcUnpackResult::ShortLegacyPayload) {
            uint32_t expected_info = 0;
            const uint32_t packed_info =
                (static_cast<uint32_t>(p_event->EventHeader.EventDescriptor.Opcode) << 16) |
                static_cast<uint32_t>(p_event->UserDataLength);
            short_dpc_first_info_.compare_exchange_strong(expected_info, packed_info, std::memory_order_relaxed);
            short_dpc_drops_.fetch_add(1, std::memory_order_release);
        }
        const bool data_ok =
            (unpack_res == DpcUnpackResult::Ok) &&
            (initial_time > 0);

        if (data_ok) {
            rec.payload.routine_addr = routine;
            rec.auxiliary_data = routine;

            if (ctx.timestamp >= MIN_VALID_FILETIME) {
                // Fallback for synthetic FILETIME-domain test inputs or pre-normalization
                // records: translate ctx.timestamp into QPC via the periodic sync pair before
                // subtracting the QPC-domain InitialTime payload.
                uint64_t sync_utc = 0, sync_qpc = 0;
                read_sync_time(sync_utc, sync_qpc);
                const uint64_t event_qpc = filetime_to_qpc(ctx.timestamp, sync_utc, sync_qpc, qpc_freq_);
                if (event_qpc > 0) {
                    rec.duration_us = clamped_qpc_delta_us(
                        event_qpc, initial_time, qpc_freq_, KERNEL_SINGLE_EVENT_CAP_US);
                } else {
                    rec.duration_us = 0;
                }
            } else {
                // Production path (RAW_TIMESTAMP + QPC normalization) and direct-QPC tests
                rec.duration_us = clamped_qpc_delta_us(
                    ctx.timestamp, initial_time, qpc_freq_, KERNEL_SINGLE_EVENT_CAP_US);
            }
        }

        emit_event(*ctx.recorder, rec, data_ok);
        return;
    }

    if (ctx.opcode == 46 || (d.Task == 7 && ctx.opcode == 2)) { // Sampled Profile
        if ((p_event->EventHeader.Flags & EVENT_HEADER_FLAG_32_BIT_HEADER) != 0 ||
            p_event->UserDataLength < sizeof(uint64_t) || p_event->UserData == nullptr) {
            return;
        }
        rec.category = static_cast<uint16_t>(EventCategory::PROFILE);
        uint64_t ip = 0;
        std::memcpy(&ip, p_event->UserData, sizeof(uint64_t));
        rec.payload.routine_addr = ip;
        rec.auxiliary_data = ip;
        emit_event(*ctx.recorder, rec);
    }
}

void EtwSessionManager::handle_nt_thread_event(PEVENT_RECORD p_event, const EventContext& ctx) noexcept {
    // NT Kernel Logger Thread_V2_TypeGroup1 / Thread_TypeGroup1 (opcodes 1..4):
    //   @0 ProcessId (uint32_t)
    //   @4 TThreadId (uint32_t)
    // Unfiltered tid->pid map maintenance only; intentionally skips emit_event and emit_ndjson_only.
    if (p_event->UserDataLength < 8 || !p_event->UserData) {
        return;
    }
    const auto* raw = static_cast<const uint8_t*>(p_event->UserData);
    uint32_t pid = 0;
    uint32_t tid = 0;
    std::memcpy(&pid, raw + 0, sizeof(uint32_t));
    std::memcpy(&tid, raw + 4, sizeof(uint32_t));

    if (ctx.opcode == KERNEL_OPCODE_THREAD_START || ctx.opcode == KERNEL_OPCODE_THREAD_DCSTART) {
        if (tid != 0 && pid != 0 && pid != 0xFFFFFFFFU) {
            tid_to_pid_.insert(tid, { ctx.timestamp, pid });
        }
    } else if (ctx.opcode == KERNEL_OPCODE_THREAD_END) {
        if (tid != 0) {
            TidPidEntry discarded_tp{};
            tid_to_pid_.find_and_erase(tid, discarded_tp);
            ThreadSwitchOut discarded_so{};
            in_flight_threads_.find_and_erase(tid, discarded_so);
        }
    }
}

void EtwSessionManager::handle_nt_cswitch_event(PEVENT_RECORD p_event, EtwEventRecord& rec, const EventContext& ctx) noexcept {
    rec.category = static_cast<uint16_t>(EventCategory::CSWITCH);

    if (p_event->UserDataLength >= 15 && p_event->UserData) {
        const auto* raw = static_cast<const uint8_t*>(p_event->UserData);
        uint32_t new_tid = 0;
        uint32_t old_tid = 0;
        uint8_t old_state = 0;

        std::memcpy(&new_tid, raw + 0, sizeof(uint32_t));
        std::memcpy(&old_tid, raw + 4, sizeof(uint32_t));
        std::memcpy(&old_state, raw + 14, sizeof(uint8_t));

        uint32_t old_pid = 0;
        TidPidEntry old_entry{};
        if (tid_to_pid_.lookup(old_tid, old_entry)) {
            old_pid = old_entry.pid;
        }

        uint32_t new_pid = 0;
        TidPidEntry new_entry{};
        const bool found_in_table = tid_to_pid_.lookup(new_tid, new_entry);
        if (found_in_table) {
            new_pid = new_entry.pid;
        } else if (ctx.pid != 0 && ctx.pid != 0xFFFFFFFFU) {
            new_pid = ctx.pid;
        }

        // Populate tid_to_pid_ on header-fallback learning before target-PID filtering
        if (!found_in_table && new_pid != 0) {
            tid_to_pid_.insert(new_tid, { ctx.timestamp, new_pid });
        }

        // Target PID short-circuit: drop unrelated context switches during CSwitch storms.
        // Trade-off: Correlator's core_cswitch_preempt_us only counts target-involved switches
        // when target_pid_ is non-zero.
        const uint32_t target_pid = target_pid_.load(std::memory_order_relaxed);
        if (target_pid != 0 && new_pid != target_pid && old_pid != target_pid) {
            return;
        }

        if (old_tid != 0) {
            in_flight_threads_.insert(old_tid, { ctx.timestamp, old_pid, old_state });
        }

        ThreadSwitchOut so{};
        if (in_flight_threads_.find_and_erase(new_tid, so)) {
            if (so.pid == 0 || so.pid == new_pid) {
                if (ctx.timestamp >= so.qpc) {
                    const uint64_t dur_us = saturating_double_to_u64(qpc_delta_to_us(ctx.timestamp - so.qpc, qpc_freq_));
                    // CSwitch intentionally saturates at 10s. A >10s CSwitch is a catastrophic stall.
                    rec.duration_us = (dur_us <= KERNEL_SINGLE_EVENT_CAP_US)
                        ? static_cast<uint32_t>(dur_us)
                        : static_cast<uint32_t>(KERNEL_SINGLE_EVENT_CAP_US);
                }
                if (so.wait_state == 5 || so.wait_state == 4) {
                    rec.flags |= EventFlags::CSWITCH_VOLUNTARY;
                }
            }
        }

        if (old_state == 5 || old_state == 4) {
            rec.flags |= EventFlags::CSWITCH_OUT_VOLUNTARY;
        }

        rec.pid = new_pid;
        rec.tid = new_tid;
        rec.payload.cswitch.prev_tid = old_tid;
        rec.payload.cswitch.prev_pid = old_pid;

        emit_event(*ctx.recorder, rec);
        return;
    }

    emit_ndjson_only(rec);
}

void EtwSessionManager::handle_nt_disk_event(PEVENT_RECORD p_event, EtwEventRecord& rec, const EventContext& ctx) noexcept {
    if ((p_event->EventHeader.Flags & EVENT_HEADER_FLAG_32_BIT_HEADER) != 0) {
        return;
    }
    rec.category = static_cast<uint16_t>(EventCategory::DISK);
    if (rec.pid == 0xFFFFFFFFU) {
        rec.pid = 0;
    }
    if (rec.tid == 0xFFFFFFFFU) {
        rec.tid = 0;
    }

    if (ctx.opcode == KERNEL_OPCODE_DISK_READ_INIT || ctx.opcode == KERNEL_OPCODE_DISK_WRITE_INIT) {
        if (p_event->UserDataLength >= 12 && p_event->UserData) {
            uint64_t irp = 0;
            uint32_t issuing_tid = ctx.tid;
            std::memcpy(&irp, p_event->UserData, sizeof(uint64_t));
            std::memcpy(&issuing_tid, static_cast<const uint8_t*>(p_event->UserData) + 8, sizeof(uint32_t));
            if (issuing_tid == 0 || issuing_tid == 0xFFFFFFFFU) issuing_tid = ctx.tid;
            if (issuing_tid == 0xFFFFFFFFU) issuing_tid = 0;
            const uint32_t resolved_pid = normalize_and_resolve_pid(ctx.pid, issuing_tid, tid_to_pid_);
            rec.pid = resolved_pid;
            if (issuing_tid != 0) {
                rec.tid = issuing_tid;
            }
            in_flight_disk_.insert(irp, { ctx.timestamp, resolved_pid, issuing_tid, (ctx.opcode == KERNEL_OPCODE_DISK_WRITE_INIT) });
            rec.payload.file_key = irp;
            rec.auxiliary_data = 0;
            if (ctx.opcode == KERNEL_OPCODE_DISK_WRITE_INIT) {
                rec.flags |= EventFlags::DISK_IS_WRITE;
            }
        }
        emit_ndjson_only(rec);
        return;
    }
    if (ctx.opcode == KERNEL_OPCODE_DISK_READ || ctx.opcode == KERNEL_OPCODE_DISK_WRITE) {
        if (ctx.opcode == KERNEL_OPCODE_DISK_WRITE) {
            rec.flags |= EventFlags::DISK_IS_WRITE;
        }
        bool data_ok = false;
        if (p_event->UserDataLength >= 40 && p_event->UserData) {
            const auto* raw = static_cast<const uint8_t*>(p_event->UserData);
            uint32_t size_bytes = 0;
            uint64_t irp = 0;

            std::memcpy(&size_bytes, raw + 8, sizeof(uint32_t));
            std::memcpy(&irp, raw + 32, sizeof(uint64_t));

            rec.payload.file_key = irp;
            rec.auxiliary_data = size_bytes;

            DiskInFlight disk_data{};
            const bool paired = in_flight_disk_.find_and_erase(irp, disk_data);
            uint32_t paired_tid = 0;
            if (paired) {
                if (disk_data.is_write) {
                    rec.flags |= EventFlags::DISK_IS_WRITE;
                }
                const uint32_t paired_pid = (disk_data.pid == 0xFFFFFFFFU) ? 0U : disk_data.pid;
                paired_tid = (disk_data.tid == 0xFFFFFFFFU) ? 0U : disk_data.tid;
                if (paired_pid != 0) {
                    rec.pid = paired_pid;
                    if (paired_tid != 0) {
                        rec.tid = paired_tid;
                    }
                } else if (rec.tid == 0 && paired_tid != 0) {
                    rec.tid = paired_tid;
                }
            }

            if (rec.pid == 0 || rec.pid == 0xFFFFFFFFU) {
                const bool is_64bit = (p_event->EventHeader.Flags & EVENT_HEADER_FLAG_32_BIT_HEADER) == 0;
                uint32_t issuing_tid = (ctx.tid == 0xFFFFFFFFU) ? 0U : ctx.tid;
                if (is_64bit && p_event->UserDataLength >= 52) {
                    uint32_t payload_tid = 0;
                    std::memcpy(&payload_tid, raw + 48, sizeof(uint32_t));
                    if (payload_tid != 0 && payload_tid != 0xFFFFFFFFU) {
                        issuing_tid = payload_tid;
                    }
                }
                if (issuing_tid == 0 && paired && paired_tid != 0) {
                    issuing_tid = paired_tid;
                }
                rec.pid = normalize_and_resolve_pid(ctx.pid, issuing_tid, tid_to_pid_);
                if (issuing_tid != 0 && rec.tid == 0) {
                    rec.tid = issuing_tid;
                }
            }

            if (rec.pid == 0xFFFFFFFFU) {
                rec.pid = 0;
            }
            if (paired && rec.pid != 0 && disk_data.start_qpc > 0) {
                rec.duration_us = clamped_qpc_delta_us(
                    ctx.timestamp, disk_data.start_qpc, qpc_freq_, DISK_SINGLE_EVENT_CAP_US);
            } else {
                rec.duration_us = 0;
            }
            data_ok = (rec.duration_us > 0 || rec.pid != 0);
        }
        emit_event(*ctx.recorder, rec, data_ok);
        return;
    }

    emit_ndjson_only(rec);
}

void EtwSessionManager::handle_nt_fault_event(PEVENT_RECORD p_event, EtwEventRecord& rec, const EventContext& ctx) noexcept {
    if ((p_event->EventHeader.Flags & EVENT_HEADER_FLAG_32_BIT_HEADER) != 0) {
        return;
    }
    // Hard Page Fault (Opcode 32 / HardFault)
    if (ctx.opcode == KERNEL_OPCODE_HARDFAULT) {
        rec.category = static_cast<uint16_t>(EventCategory::PAGE_FAULT);
        if (rec.pid == 0xFFFFFFFFU) {
            rec.pid = 0;
        }
        if (rec.tid == 0xFFFFFFFFU) {
            rec.tid = 0;
        }
        bool data_ok = false;
        if (p_event->UserDataLength >= 40 && p_event->UserData) {
            const auto* raw = static_cast<const uint8_t*>(p_event->UserData);
            int64_t initial_time = 0;
            uint64_t file_object = 0;
            uint32_t fault_tid = 0;
            uint32_t byte_count = 0;
            std::memcpy(&initial_time, raw + 0, sizeof(int64_t));
            std::memcpy(&file_object, raw + 24, sizeof(uint64_t));
            std::memcpy(&fault_tid, raw + 32, sizeof(uint32_t));
            std::memcpy(&byte_count, raw + 36, sizeof(uint32_t));
            rec.payload.file_key = file_object;
            rec.auxiliary_data = byte_count;
            if (fault_tid != 0 && fault_tid != 0xFFFFFFFFU) {
                rec.tid = fault_tid;
            }
            const uint32_t effective_tid = (fault_tid != 0 && fault_tid != 0xFFFFFFFFU) ? fault_tid : rec.tid;
            rec.pid = normalize_and_resolve_pid(ctx.pid, effective_tid, tid_to_pid_);

            if (initial_time <= 0) {
                rec.duration_us = 0;
            } else {
                const uint64_t initial_time_ft = static_cast<uint64_t>(initial_time);
                const bool ctx_is_ft = (ctx.timestamp >= MIN_VALID_FILETIME);
                const bool init_is_ft = (initial_time_ft >= MIN_VALID_FILETIME);

                if (ctx_is_ft && init_is_ft) {
                    // Domain 1: Both timestamps are in FILETIME (100ns units since 1601 UTC).
                    // Standard MOF PageFault_HardFault schema where InitialTime is wmi:DateTime.
                    if (ctx.timestamp >= initial_time_ft) {
                        const uint64_t dur_100ns = ctx.timestamp - initial_time_ft;
                        const uint64_t dur_us = dur_100ns / 10;
                        rec.duration_us = static_cast<uint32_t>(std::min(dur_us, KERNEL_SINGLE_EVENT_CAP_US));
                    } else {
                        rec.duration_us = 0;
                    }
                } else if (ctx_is_ft && !init_is_ft) {
                    // Domain 2: Header timestamp is FILETIME, but InitialTime is in QPC ticks
                    // (analogous to DPC/ISR MOF payload behavior on certain kernel builds).
                    // Translate ctx.timestamp into QPC domain via the periodic sync pair.
                    uint64_t sync_utc = 0, sync_qpc = 0;
                    read_sync_time(sync_utc, sync_qpc);
                    const uint64_t event_qpc = filetime_to_qpc(ctx.timestamp, sync_utc, sync_qpc, qpc_freq_);
                    if (event_qpc > 0) {
                        rec.duration_us = clamped_qpc_delta_us(
                            event_qpc, initial_time_ft, qpc_freq_, KERNEL_SINGLE_EVENT_CAP_US);
                    } else {
                        rec.duration_us = 0;
                    }
                } else if (!ctx_is_ft && init_is_ft) {
                    // Domain 4 (Production RAW_TIMESTAMP path): Header timestamp is QPC, while
                    // PageFault_HardFault.InitialTime is wmi:DateTime (FILETIME). Convert payload
                    // FILETIME into QPC via the precise sync pair before subtracting.
                    uint64_t sync_utc = 0, sync_qpc = 0;
                    read_sync_time(sync_utc, sync_qpc);
                    const uint64_t init_qpc = filetime_to_qpc(initial_time_ft, sync_utc, sync_qpc, qpc_freq_);
                    rec.duration_us = (init_qpc > 0)
                        ? clamped_qpc_delta_us(ctx.timestamp, init_qpc, qpc_freq_, KERNEL_SINGLE_EVENT_CAP_US)
                        : 0;
                } else {
                    // Domain 3: Both timestamps are in QPC domain (synthetic unit test traces,
                    // ClientContext=1 user providers, or custom mock feeds).
                    rec.duration_us = clamped_qpc_delta_us(
                        ctx.timestamp, initial_time_ft, qpc_freq_, KERNEL_SINGLE_EVENT_CAP_US);
                }
            }
            data_ok = true;
        }
        emit_event(*ctx.recorder, rec, data_ok);
        return;
    }
    // VirtualAlloc (Opcode 98 under PAGE_FAULT_GUID)
    if (ctx.opcode == KERNEL_OPCODE_VIRTUAL_ALLOC) {
        rec.category = static_cast<uint16_t>(EventCategory::MEM_VIRTUAL_ALLOC);
        bool data_ok = false;
        if (p_event->UserDataLength >= 24 && p_event->UserData) {
            const auto* raw = static_cast<const uint8_t*>(p_event->UserData);
            uint64_t base_addr = 0;
            uint64_t region_size = 0;
            uint32_t alloc_pid = 0;
            uint32_t alloc_flags = 0;
            std::memcpy(&base_addr, raw + 0, sizeof(uint64_t));
            std::memcpy(&region_size, raw + 8, sizeof(uint64_t));
            std::memcpy(&alloc_pid, raw + 16, sizeof(uint32_t));
            std::memcpy(&alloc_flags, raw + 20, sizeof(uint32_t));

            rec.pid = alloc_pid;
            rec.payload.routine_addr = base_addr;
            rec.auxiliary_data = region_size;
            rec.flags = (alloc_flags & MEM_COMMIT) ? EventFlags::MEM_ALLOC_COMMIT : EventFlags::NONE;

            data_ok = region_size >= VIRTUAL_ALLOC_MIN_SEVERE_BYTES && (alloc_flags & (MEM_COMMIT | MEM_RESET | MEM_LARGE_PAGES)) != 0;
        }
        emit_event(*ctx.recorder, rec, data_ok);
        return;
    }

    emit_ndjson_only(rec);
}

} // namespace stuttometer
