#pragma once

#include <cstdint>

namespace stuttometer {

// 100ns intervals per second for QPC -> FILETIME conversion (NOT a duration cap).
inline constexpr uint64_t FILETIME_TICKS_PER_SEC = 10'000'000ULL;

// Minimum valid FILETIME timestamp (Jan 1, 2000 00:00:00 UTC = 125911584000000000 100ns ticks).
// Single-domain invariant: live ETW sessions request PROCESS_TRACE_MODE_RAW_TIMESTAMP with
// Wnode.ClientContext = 1 so EventHeader.TimeStamp arrives in the QPC domain. This threshold
// distinguishes FILETIME payloads (e.g. PageFault_HardFault.InitialTime) and defensive
// ingestion-time FILETIME fallback values from QPC ticks. At 10 MHz, 10 years yields ~3.15e15;
// at 100 MHz, 10 years yields ~3.15e16 — both well below MIN_VALID_FILETIME.
inline constexpr uint64_t MIN_VALID_FILETIME = 125911584000000000ULL;

// Translates a FILETIME timestamp (100ns units since 1601 UTC) into QPC ticks using a periodic
// sync pair (sync_utc, sync_qpc). Returns 0 on overflow, underflow, or when sync data is uninitialized.
[[nodiscard]] inline uint64_t filetime_to_qpc(
    uint64_t event_ft, uint64_t sync_utc, uint64_t sync_qpc, uint64_t qpc_freq
) noexcept {
    if (sync_utc == 0 || sync_qpc == 0 || qpc_freq == 0) return 0;

    const bool forward = (event_ft >= sync_utc);
    const uint64_t delta_ft = forward ? (event_ft - sync_utc) : (sync_utc - event_ft);
    const uint64_t q = delta_ft / FILETIME_TICKS_PER_SEC;
    const uint64_t r = delta_ft % FILETIME_TICKS_PER_SEC;

    if (q > UINT64_MAX / qpc_freq) return 0;
    const uint64_t q_term = q * qpc_freq;

    // Split qpc_freq into fq * FILETIME_TICKS_PER_SEC + fr so r * fq and r * fr never overflow
    // even for arbitrary synthetic qpc_freq values (r < 1e7, fr < 1e7 => r * fr < 1e14).
    const uint64_t fq = qpc_freq / FILETIME_TICKS_PER_SEC;
    const uint64_t fr = qpc_freq % FILETIME_TICKS_PER_SEC;
    const uint64_t r_term = (r * fq) + ((r * fr) / FILETIME_TICKS_PER_SEC);

    if (q_term > UINT64_MAX - r_term) return 0;
    const uint64_t delta_qpc = q_term + r_term;

    if (forward) {
        if (sync_qpc > UINT64_MAX - delta_qpc) return 0;
        return sync_qpc + delta_qpc;
    }
    return (sync_qpc >= delta_qpc) ? (sync_qpc - delta_qpc) : 0;
}

} // namespace stuttometer
