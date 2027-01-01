#pragma once

#include <string>
#include <string_view>
#include <thread>
#include <mutex>
#include <condition_variable>
#include <atomic>
#include <algorithm>
#include <cstdint>
#include <cstring>
#include <ostream>
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <cguid.h>
#include <evntrace.h>
#include <evntcons.h>

#include "event_types.hpp"
#include "constants.hpp"
#include "flight_recorder.hpp"
#include "trigger_engine.hpp"
#include "fixed_table.hpp"
#include "internal/set_associative_cache.hpp"
#include "internal/wait_free_seqlock_table.hpp"
#include "internal/dwm_layout.hpp"
#include "internal/audio_layout.hpp"
#include "internal/antimalware_path_resolver.hpp"
#include "privilege_utils.hpp"

namespace stuttometer {

inline constexpr GUID DXGI_PROVIDER_GUID = {
    0xCA11C036, 0x0102, 0x4A2D, { 0xA6, 0xAD, 0xF0, 0x3C, 0xFE, 0xD5, 0xD3, 0xC9 }
};

inline constexpr GUID AUDIO_PROVIDER_GUID = {
    0xAE4BD3BE, 0xF36F, 0x45B6, { 0x8D, 0x21, 0xBD, 0xD6, 0xFB, 0x83, 0x28, 0x53 }
};

inline constexpr GUID DXGKRNL_PROVIDER_GUID = {
    0x802EC45A, 0x1E99, 0x4B83, { 0x99, 0x20, 0x87, 0xC9, 0x82, 0x77, 0xBA, 0x9D }
};

inline constexpr GUID DWM_CORE_PROVIDER_GUID = {
    0x9E9BBA3C, 0x2E38, 0x40CB, { 0x99, 0xF4, 0x9E, 0x82, 0x81, 0x42, 0x51, 0x64 }
};

inline constexpr GUID SYSTEM_TRACE_CONTROL_GUID = {
    0x9E814AAD, 0x3204, 0x11D2, { 0x9A, 0x82, 0x00, 0x60, 0x08, 0xA8, 0x69, 0x39 }
};

// Circular Kernel Context Logger (CKCL) system logger GUID
inline constexpr GUID CKCL_GUID = {
    0x54DEA73A, 0xED1F, 0x42A4, { 0xAF, 0x71, 0x3E, 0x63, 0xD0, 0x56, 0xF1, 0x74 }
};

inline constexpr GUID PERFINFO_GUID = {
    0xCE1DB73A, 0x284E, 0x417B, { 0xBE, 0x4D, 0x7A, 0x13, 0x41, 0x79, 0x64, 0x44 }
};

// PerfInfo MOF provider (kernel classic DPC/ISR events — the one Windows actually uses)
inline constexpr GUID PERFINFO_MOF_GUID = {
    0xCE1DBFB4, 0x137E, 0x4DA6, { 0x87, 0xB0, 0x3F, 0x59, 0xAA, 0x10, 0x2C, 0xBC }
};

inline constexpr GUID THREAD_GUID = {
    0x3D6FA8D1, 0xFE05, 0x11D0, { 0x9D, 0xDA, 0x00, 0xC0, 0x4F, 0xD7, 0xBA, 0x7C }
};

inline constexpr GUID DISK_IO_GUID = {
    0x3D6FA8D4, 0xFE05, 0x11D0, { 0x9D, 0xDA, 0x00, 0xC0, 0x4F, 0xD7, 0xBA, 0x7C }
};

inline constexpr GUID PAGE_FAULT_GUID = {
    0x3D6FA8D3, 0xFE05, 0x11D0, { 0x9D, 0xDA, 0x00, 0xC0, 0x4F, 0xD7, 0xBA, 0x7C }
};

inline constexpr GUID KERNEL_PROCESSOR_POWER_GUID = {
    0x0F67E49F, 0xFE51, 0x4E9F, { 0xB4, 0x90, 0x6F, 0x29, 0x48, 0xCC, 0x60, 0x27 }
};

inline constexpr GUID ANTIMALWARE_ENGINE_GUID = {
    0x0A002690, 0x3839, 0x4E3A, { 0xB3, 0xB6, 0x96, 0xD8, 0xDF, 0x86, 0x8D, 0x99 }
};

inline constexpr GUID DIRECT3D12_PROVIDER_GUID = {
    0x5D8087DD, 0x3A9B, 0x4F56, { 0x90, 0xDF, 0x49, 0x19, 0x6C, 0xDC, 0x4F, 0x11 }
};

inline constexpr GUID KERNEL_MEMORY_PROVIDER_GUID = {
    0xD1D93EF7, 0xE1F2, 0x4F45, { 0x99, 0x43, 0x03, 0xD2, 0x45, 0xFE, 0x6C, 0x00 }
};

inline constexpr GUID KERNEL_PROCESS_PROVIDER_GUID = {
    0x22FB2CD6, 0x0E7B, 0x422B, { 0xA0, 0xC7, 0x2F, 0xAD, 0x1F, 0xD0, 0xE7, 0x16 }
};

enum class SessionStartResult {
    SUCCESS              = 0,
    DEGRADED_USER_ONLY   = 1,
    DEGRADED_KERNEL_ONLY = 2,
    FAILED               = 3
};

struct EtwSessionConfig {
    bool enable_dxgi{true};
    bool enable_audio{true};
    bool enable_kernel_dpc{true};
    bool enable_kernel_disk{true};
    bool enable_kernel_cswitch{true};
    bool enable_kernel_profile{false};
    bool enable_dxgkrnl{true};
    bool enable_dwm_core{true};
    bool enable_kernel_pagefault{true};
    bool enable_processor_power{true};
    bool enable_antimalware{true};
    bool enable_d3d12{true};
    bool enable_kernel_memory{true};
    bool enable_kernel_process_events{true};
    bool enable_dxgkrnl_present_stream{false}; // Opt-in Task 68 (Event 106) high-rate NDJSON stream
    uint32_t flush_interval_ms{100};
};

[[nodiscard]] inline uint32_t compute_recommended_buffer_slots(const EtwSessionConfig& cfg, uint32_t requested_slots) noexcept {
    if (cfg.enable_dxgkrnl || cfg.enable_dwm_core || cfg.enable_kernel_cswitch) {
        return std::max(requested_slots, 262144U);
    }
    return requested_slots;
}

struct PresentInFlight {
    uint64_t start_qpc{0};
    uint64_t swapchain_ptr{0};
    uint32_t pid{0};
    uint32_t tid{0};
    uint32_t sync_interval{0};
    uint32_t present_flags{0};
};

struct DiskInFlight {
    uint64_t start_qpc{0};
    uint32_t pid{0};
    uint32_t tid{0};
    bool is_write{false};
    uint8_t _pad[7]{0};
};

struct AntimalwareScanInFlight {
    uint64_t start_qpc{0};
    uint32_t pid{0};
    uint32_t tid{0};
};

struct AntimalwarePathEntry {
    uint64_t scan_key{0};      // Hashed path_token (never raw PID/TID)
    uint64_t timestamp_qpc{0}; // Stop event QPC timestamp for exact freshness validation
    wchar_t  path[260]{};      // Null-terminated UTF-16 scan path
};
static_assert(sizeof(AntimalwarePathEntry) == 536, "AntimalwarePathEntry must be 536 bytes");
static_assert(std::is_trivially_copyable_v<AntimalwarePathEntry>, "AntimalwarePathEntry must be trivially copyable");

struct PsoInFlight {
    uint64_t start_qpc{0};
    uint32_t pid{0};
    uint32_t tid{0};
    uint64_t pso_ptr{0};
    uint16_t flags{0};
    uint8_t  _pad[6]{0};
};
static_assert(sizeof(PsoInFlight) == 32, "PsoInFlight must be 32 bytes");
static_assert(std::is_trivially_copyable_v<PsoInFlight>, "PsoInFlight must be trivially copyable");

struct WorkingSetTrimInFlight {
    uint64_t start_qpc{0};
    uint32_t pid{0};
    uint32_t pad{0};
};
static_assert(sizeof(WorkingSetTrimInFlight) == 16, "WorkingSetTrimInFlight must be 16 bytes");
static_assert(std::is_trivially_copyable_v<WorkingSetTrimInFlight>, "WorkingSetTrimInFlight must be trivially copyable");

struct ThreadSwitchOut {
    uint64_t qpc{0};
    uint32_t pid{0};
    uint8_t wait_state{0};
    uint8_t _pad[3]{};
};

struct TidPidEntry {
    uint64_t last_seen_qpc{0};
    uint32_t pid{0};
    uint8_t _pad[4]{};
};

struct LastPresentEntry {
    uint64_t last_present_qpc{0};
    uint64_t last_dup_qpc{0};
    uint32_t pid{0};
    uint32_t tid{0};
    uint16_t last_stop_event_id{0};
    uint16_t last_dup_stop_id{0};
    uint8_t  _pad[4]{};
};

struct LastFlipEntry {
    uint64_t last_flip_qpc{0};
    uint32_t pid{0};
    uint32_t tid{0};
};
static_assert(sizeof(PresentInFlight) == 32, "PresentInFlight must be 32 bytes");
static_assert(std::is_trivially_copyable_v<PresentInFlight>, "PresentInFlight must be trivially copyable");
static_assert(sizeof(DiskInFlight) == 24, "DiskInFlight must be 24 bytes");
static_assert(std::is_trivially_copyable_v<DiskInFlight>, "DiskInFlight must be trivially copyable");
static_assert(sizeof(AntimalwareScanInFlight) == 16, "AntimalwareScanInFlight must be 16 bytes");
static_assert(std::is_trivially_copyable_v<AntimalwareScanInFlight>, "AntimalwareScanInFlight must be trivially copyable");
static_assert(sizeof(ThreadSwitchOut) == 16, "ThreadSwitchOut must be 16 bytes");
static_assert(std::is_trivially_copyable_v<ThreadSwitchOut>, "ThreadSwitchOut must be trivially copyable");
static_assert(sizeof(TidPidEntry) == 16, "TidPidEntry must be 16 bytes");
static_assert(std::is_trivially_copyable_v<TidPidEntry>, "TidPidEntry must be trivially copyable");
static_assert(sizeof(LastPresentEntry) == 32, "LastPresentEntry must be 32 bytes");
static_assert(std::is_trivially_copyable_v<LastPresentEntry>, "LastPresentEntry must be trivially copyable");
static_assert(sizeof(LastFlipEntry) == 16, "LastFlipEntry must be 16 bytes");
static_assert(std::is_trivially_copyable_v<LastFlipEntry>, "LastFlipEntry must be trivially copyable");

struct PresentDeltaResult {
    uint64_t effective_dur_us{0};
    bool is_baseline_reset{false};
    bool is_duplicate_present_path{false}; // True when frametime_us < dynamic threshold AND cross-path Stop IDs (43<->56) observed: duplicate present path artifact
};

static inline PresentDeltaResult calculate_effective_present_duration(
    uint64_t current_timestamp_qpc,
    uint64_t previous_timestamp_qpc,
    uint64_t present_start_qpc,
    uint64_t qpc_freq,
    uint64_t max_pause_ceiling_us = PAUSE_CEILING_US,
    double vblank_interval_ms = 0.0,
    uint16_t current_stop_event_id = 0,
    uint16_t previous_stop_event_id = 0
) noexcept {
    PresentDeltaResult result{};
    uint64_t api_dur_us = 0;
    if (present_start_qpc > 0 && current_timestamp_qpc >= present_start_qpc) {
        api_dur_us = saturating_double_to_u64(qpc_delta_to_us(current_timestamp_qpc - present_start_qpc, qpc_freq));
    }

    // Stale in-flight guard: a Present API duration exceeding the pause ceiling
    // indicates the Start/Stop pair spans a suspension (thread preemption inside
    // the Present call, or a pairing across a process pause). Treat as a baseline
    // reset so the trigger path does not interpret it as a frame stall.
    if (api_dur_us > max_pause_ceiling_us) {
        result.effective_dur_us = api_dur_us;
        result.is_baseline_reset = true;
        return result;
    }

    const bool both_known_stops =
        (current_stop_event_id == 43 || current_stop_event_id == 56) &&
        (previous_stop_event_id == 43 || previous_stop_event_id == 56);
    const bool cross_path = both_known_stops && (current_stop_event_id != previous_stop_event_id);

    // Zero-tick cross-path duplicate stop (43 <-> 56 at identical QPC): classify as duplicate
    // present path rather than falling into the <= baseline-reset branch.
    if (previous_timestamp_qpc > 0 && current_timestamp_qpc == previous_timestamp_qpc && cross_path) {
        result.effective_dur_us = api_dur_us;
        result.is_baseline_reset = false;
        result.is_duplicate_present_path = true;
        return result;
    }

    if (previous_timestamp_qpc == 0 || current_timestamp_qpc <= previous_timestamp_qpc) {
        // First frame seen on this swapchain: baseline initialization
        result.effective_dur_us = api_dur_us;
        result.is_baseline_reset = true;
        return result;
    }

    uint64_t frametime_us = saturating_double_to_u64(qpc_delta_to_us(current_timestamp_qpc - previous_timestamp_qpc, qpc_freq));

    if (frametime_us > max_pause_ceiling_us) {
        // Long pause or Alt-Tab resume: reset baseline
        result.effective_dur_us = api_dur_us;
        result.is_baseline_reset = true;
        return result;
    }

    result.effective_dur_us = (frametime_us > api_dur_us) ? frametime_us : api_dur_us;
    result.is_baseline_reset = false;

    // Evidence-based deduplication: an inter-frame delta below the dynamic vblank-derived threshold
    // (clamped to [DUPLICATE_PRESENT_PATH_FLOOR_US, DUPLICATE_PRESENT_PATH_CEILING_US]) on the same
    // swapchain AND across different Stop event IDs (43 <-> 56) indicates a duplicate present path
    // artifact (e.g. a DX12 title emitting both standard DXGI (42/43) and MPO (55/56) Stop events
    // for the same rendered frame). Same-path high-FPS frames (e.g. 43->43 above 333-500 FPS) are
    // never flagged. The event is recorded faithfully in the flight recorder and NDJSON stream
    // (data fidelity); only pacing baseline ingestion is skipped.
    uint64_t dup_max_us;
    if (vblank_interval_ms > 0.0) {
        const uint64_t vblank_us = saturating_double_to_u64(vblank_interval_ms * 1000.0);
        dup_max_us = std::clamp(
            saturating_double_to_u64(static_cast<double>(vblank_us) * DUPLICATE_PRESENT_PATH_VBLANK_FRACTION),
            DUPLICATE_PRESENT_PATH_FLOOR_US,
            DUPLICATE_PRESENT_PATH_CEILING_US
        );
    } else {
        // Fallback: vblank unset. Note that TriggerEngine::vblank_interval_ms() falls back to
        // present_threshold_ms when config_.vblank_interval_ms == 0.0, so this branch rarely
        // fires in production. It exists as a defensive guard against future API changes or
        // callers that pass 0.0 explicitly (e.g. headless test fixtures).
        dup_max_us = DUPLICATE_PRESENT_PATH_DEFAULT_US;
    }

    if (frametime_us < dup_max_us && cross_path) {
        result.is_duplicate_present_path = true;
    }

    return result;
}

// In-flight present correlation key (pairs Event 42 Start with Event 43 Stop on the same thread)
// Trade-off: Keying in-flight presents by (pid, tid) supports multi-threaded fiber present dispatch
// (common in modern engines). Interleaved multi-swapchain presents from a single thread would orphan
// the second stop event; this is acceptable as interleaved single-thread presents are vanishingly rare.
static inline uint64_t make_thread_key(uint32_t pid, uint32_t tid) noexcept {
    uint64_t k = (static_cast<uint64_t>(pid) << 32) | tid;
    k ^= 0x9E3779B97F4A7C15ULL;
    k ^= (k >> 30);
    k *= 0xBF58476D1CE4E5B9ULL;
    k ^= (k >> 27);
    k *= 0x94D049BB133111EBULL;
    k ^= (k >> 31);
    return (k != 0) ? k : 0xCAFEBABEDEADBEEFULL;
}

// Present-path-isolated key for in_flight_present_ (separates standard DXGI 42/43 from MPO 55/56 on the same thread)
static inline uint64_t make_present_flight_key(uint32_t pid, uint32_t tid, bool is_mpo) noexcept {
    uint64_t k = (static_cast<uint64_t>(pid) << 32) | tid;
    k ^= is_mpo ? 0x517CC1B727220A95ULL : 0x9E3779B97F4A7C15ULL;
    k ^= (k >> 30);
    k *= 0xBF58476D1CE4E5B9ULL;
    k ^= (k >> 27);
    k *= 0x94D049BB133111EBULL;
    k ^= (k >> 31);
    return (k != 0) ? k : 0xCAFEBABEDEADBEEFULL;
}

// Inter-frame swapchain pacing key (tracks frame delivery intervals per swapchain across threads)
static inline uint64_t make_swapchain_key(uint32_t pid, uint64_t swapchain_ptr) noexcept {
    uint64_t ptr_val = swapchain_ptr ? swapchain_ptr : 0x1ULL;
    uint64_t k = (static_cast<uint64_t>(pid) << 32) | (pid ^ 0x9E3779B9U);
    k ^= ptr_val + 0x517cc1b727220a95ULL + (k << 6) + (k >> 2);
    k ^= (k >> 30);
    k *= 0xbf58476d1ce4e5b9ULL;
    k ^= (k >> 27);
    k *= 0x94d049bb133111ebULL;
    k ^= (k >> 31);
    return (k != 0) ? k : 0xCAFEBABEDEADBEEFULL;
}

// Key strictly on (VidPnSourceId, PID). FlipToDriverAllocation alternates per frame
// under standard flip-model double/triple buffering, so allocation pointers are ignored
// to measure consecutive display frame delivery rather than same-buffer refresh cycles.
// PID isolation ensures multiple presenting processes targeting the same output do not
// conflate delivery intervals or share pacing state.
static inline uint64_t make_flip_key(uint32_t vidpn_source_id, uint64_t /*allocation_ptr*/ = 0, uint32_t pid = 0) noexcept {
    uint64_t k = (static_cast<uint64_t>(vidpn_source_id) << 32) | pid;
    k ^= 0xD1B54A32D192ED03ULL;
    k ^= (k >> 30);
    k *= 0xbf58476d1ce4e5b9ULL;
    k ^= (k >> 27);
    k *= 0x94d049bb133111ebULL;
    k ^= (k >> 31);
    return (k != 0) ? k : 0xFEEDFACECAFEBEEFULL;
}

static inline uint64_t make_pso_key(uint32_t tid, uint64_t pso_ptr) noexcept {
    uint64_t ptr_val = pso_ptr ? pso_ptr : 0x1ULL;
    uint64_t k = (static_cast<uint64_t>(tid) << 32) | (tid ^ 0x9E3779B9U);
    k ^= ptr_val + 0x517cc1b727220a95ULL + (k << 6) + (k >> 2);
    k ^= (k >> 30);
    k *= 0xbf58476d1ce4e5b9ULL;
    k ^= (k >> 27);
    k *= 0x94d049bb133111ebULL;
    k ^= (k >> 31);
    return (k != 0) ? k : 0xDEADBEEFCAFE0001ULL;
}

// SplitMix64-based 64-bit key derivation for ETW ActivityId GUIDs
// (used to pair Start/Stop events without a full GUID hash map). Stable across versions.
[[nodiscard]] inline uint64_t activity_id_to_key(const GUID& guid) noexcept {
    uint64_t low = 0, high = 0;
    std::memcpy(&low, &guid, sizeof(uint64_t));
    std::memcpy(&high, reinterpret_cast<const uint8_t*>(&guid) + sizeof(uint64_t), sizeof(uint64_t));
    uint64_t k = low ^ (high * 0x9E3779B97F4A7C15ULL);
    k ^= k >> 30;
    k *= 0xbf58476d1ce4e5b9ULL;
    k ^= k >> 27;
    k *= 0x94d049bb133111ebULL;
    k ^= k >> 31;
    return (k == 0) ? 1ULL : k;
}

// SplitMix64-based nonzero token hash for AntimalwarePathEntry keys (0 is reserved for "absent").
[[nodiscard]] inline uint64_t hash_antimalware_scan_key(uint64_t k) noexcept {
    k ^= k >> 30;
    k *= 0xbf58476d1ce4e5b9ULL;
    k ^= k >> 27;
    k *= 0x94d049bb133111ebULL;
    k ^= k >> 31;
    return (k == 0) ? 1ULL : k;
}

// Clamped QPC-delta -> microseconds. Returns 0 if end < start, and saturates
// to cap_us if the delta exceeds cap_us. Zero-alloc, noexcept.
[[nodiscard]] inline uint32_t clamped_qpc_delta_us(
    uint64_t end_qpc, uint64_t start_qpc, uint64_t qpc_freq, uint64_t cap_us
) noexcept {
    if (end_qpc < start_qpc) return 0;
    const uint64_t d = saturating_double_to_u64(qpc_delta_to_us(end_qpc - start_qpc, qpc_freq));
    const uint64_t effective_cap = std::min<uint64_t>(cap_us, static_cast<uint64_t>(UINT32_MAX));
    return static_cast<uint32_t>(std::min(d, effective_cap));
}

// Provider enablement tracking for diagnostic visibility
struct ProviderStatus {
    bool dxgi_enabled{false};
    bool audio_enabled{false};
    bool dxgkrnl_enabled{false};
    bool dwm_core_enabled{false};
    bool kernel_dpc_enabled{false};
    bool kernel_disk_enabled{false};
    bool kernel_cswitch_enabled{false};
    bool kernel_pagefault_enabled{false};
    bool processor_power_enabled{false};
    bool antimalware_enabled{false};
    bool d3d12_enabled{false};
    bool kernel_memory_enabled{false};
    bool kernel_process_enabled{false};
};

class NdjsonWriter;

class EtwSessionManager : public AntimalwarePathResolver {
public:
    EtwSessionManager(
        FlightRecorder& flight_recorder,
        TriggerEngine& trigger_engine,
        const EtwSessionConfig& config = EtwSessionConfig{}
    );
    // Persistent pre-warm constructor (no bound recorder/engine until begin_capture()).
    explicit EtwSessionManager(const EtwSessionConfig& base_config = EtwSessionConfig{});
    ~EtwSessionManager();

    [[nodiscard]] bool resolve(
        uint64_t path_token,
        uint64_t expected_qpc,
        wchar_t (&out_path)[260]
    ) const noexcept override {
        if (path_token == 0) return false;
        AntimalwarePathEntry entry{};
        if (!antimalware_paths_.lookup(path_token, entry)) return false;
        if (entry.timestamp_qpc != expected_qpc) return false;
        std::memcpy(out_path, entry.path, sizeof(out_path));
        out_path[259] = L'\0';
        return out_path[0] != L'\0';
    }

    [[nodiscard]] ProviderStatus provider_status() const noexcept {
        return unpack_provider_status(provider_status_mask_.load(std::memory_order_acquire));
    }

    // Must be called prior to start(). Pointer must remain valid for the session lifetime.
    void set_ndjson_writer(NdjsonWriter* writer);

    // Captures initial FILETIME/QPC sync pair so early NDJSON meta lines are never zeroed.
    void prime_sync_time() noexcept;

    // Test hook for testing on_event_record in unit tests without starting live ETW sessions
    void set_running_for_test(bool r) noexcept {
        running_.store(r, std::memory_order_release);
        capturing_.store(r, std::memory_order_release);
        if (r) {
            capture_start_qpc_.store(0, std::memory_order_release);
            if (!active_recorder_.load(std::memory_order_acquire) && default_recorder_) {
                active_recorder_.store(default_recorder_, std::memory_order_release);
            }
            if (!active_trigger_engine_.load(std::memory_order_acquire) && default_engine_) {
                active_trigger_engine_.store(default_engine_, std::memory_order_release);
            }
        }
    }

    // Persistent pre-warmed ETW session lifecycle API (PresentMon PR #588 pattern).
    // Keeps idle User and dynamic Kernel System Logger sessions open (0 providers, 0% CPU)
    // so kernel anti-cheats (e.g. EA AntiCheat / Javelin) do not block mid-game session
    // creation with Error 5 (ERROR_ACCESS_DENIED) across repeated Start/Stop cycles.
    SessionStartResult prewarm_sessions(bool include_kernel = true);
    SessionStartResult begin_capture(
        FlightRecorder& recorder,
        TriggerEngine& engine,
        const EtwSessionConfig& config
    );
    void end_capture();
    void shutdown_sessions();
    bool shutdown_sessions_if_idle() noexcept;
    void clear_resolved_path_cache() noexcept;

    bool is_prewarmed() const noexcept {
        return running_.load(std::memory_order_acquire) &&
               !capturing_.load(std::memory_order_acquire) &&
               (user_session_handle_.load(std::memory_order_acquire) != 0 ||
                kernel_session_handle_.load(std::memory_order_acquire) != 0);
    }
    bool is_capturing() const noexcept {
        return capturing_.load(std::memory_order_acquire);
    }

    // Starts the ETW trace sessions and consumer threads (legacy single-shot API)
    SessionStartResult start();

    // Stops sessions and flushes remaining buffers
    void stop();

    // Granular thread-safe teardown of individual sessions on consumer failure
    void stop_user_session() noexcept;
    void stop_kernel_session() noexcept;

    // Synchronously flushes kernel and user buffers
    void flush_buffers() noexcept;

    // Minimum processed QPC watermark across active live consumer thread(s) for deterministic
    // post-trigger draining (or test_last_processed_qpc_ when no live session is active).
    // Trade-off: when the kernel session is completely quiet during a trigger, min(user, kernel)
    // burns the full POST_TRIGGER_DRAIN_BUDGET_MS (30 ms) off the hot path — acceptable
    // per-report latency for complete kernel evidence.
    uint64_t last_processed_qpc() const noexcept {
        const bool user_active = is_user_session_active();
        const bool kernel_active = is_kernel_session_active();
        if (user_active && kernel_active) {
            return std::min(
                user_last_processed_qpc_.load(std::memory_order_acquire),
                kernel_last_processed_qpc_.load(std::memory_order_acquire)
            );
        }
        if (user_active) {
            return user_last_processed_qpc_.load(std::memory_order_acquire);
        }
        if (kernel_active) {
            return kernel_last_processed_qpc_.load(std::memory_order_acquire);
        }
        return test_last_processed_qpc_.load(std::memory_order_acquire);
    }

    bool is_running() const noexcept { return running_.load(std::memory_order_relaxed); }
    bool is_user_session_active() const noexcept {
        return user_session_handle_.load(std::memory_order_acquire) != 0 &&
               !user_consumer_failed() &&
               user_providers_active_.load(std::memory_order_acquire);
    }
    bool is_kernel_session_active() const noexcept {
        return kernel_session_handle_.load(std::memory_order_acquire) != 0 &&
               !kernel_consumer_failed() &&
               kernel_providers_active_.load(std::memory_order_acquire);
    }
    bool user_consumer_failed() const noexcept { return user_consumer_failed_.load(std::memory_order_acquire); }
    bool kernel_consumer_failed() const noexcept { return kernel_consumer_failed_.load(std::memory_order_acquire); }
    bool consumer_failed() const noexcept { return user_consumer_failed() || kernel_consumer_failed(); }

    [[nodiscard]] uint32_t kernel_start_error() const noexcept {
        return kernel_start_error_.load(std::memory_order_acquire);
    }
    [[nodiscard]] uint32_t user_start_error() const noexcept {
        return user_start_error_.load(std::memory_order_acquire);
    }

    uint32_t events_lost() const noexcept { 
        return user_events_lost_.load(std::memory_order_relaxed) + 
               kernel_events_lost_.load(std::memory_order_relaxed); 
    }
    uint32_t buffers_lost() const noexcept { 
        return user_buffers_lost_.load(std::memory_order_relaxed) + 
               kernel_buffers_lost_.load(std::memory_order_relaxed); 
    }
    [[nodiscard]] uint64_t short_dpc_drops() const noexcept {
        return short_dpc_drops_.load(std::memory_order_acquire);
    }
    [[nodiscard]] uint32_t short_dpc_first_info() const noexcept {
        return short_dpc_first_info_.load(std::memory_order_relaxed);
    }
    uint64_t unpaired_evictions() const noexcept {
        return in_flight_present_.lru_evictions() +
               in_flight_disk_.lru_evictions() +
               in_flight_scans_.lru_evictions() +
               in_flight_pso_table_.lru_evictions() +
               in_flight_ws_trims_.lru_evictions();
    }
    uint64_t insertion_failures() const noexcept {
        return in_flight_present_.insertion_failures() +
               in_flight_disk_.insertion_failures() +
               in_flight_scans_.insertion_failures() +
               antimalware_paths_.insertion_failures() +
               in_flight_pso_table_.insertion_failures() +
               in_flight_ws_trims_.insertion_failures() +
               last_present_table_.insertion_failures() +
               last_flip_table_.insertion_failures();
    }

    // Updates the active target PID used for kernel CSwitch short-circuiting (0 = monitor-all).
    // Trade-off: when non-zero, non-target CSwitch events are dropped before emission, so
    // Correlator's system-wide core_cswitch_preempt_us reflects target-involved switches only.
    void set_target_pid(uint32_t pid) noexcept {
        target_pid_.store(pid, std::memory_order_relaxed);
    }
    [[nodiscard]] uint32_t dwm_pid() const noexcept {
        return cached_dwm_pid_.load(std::memory_order_relaxed);
    }
    void refresh_dwm_pid() noexcept;

    // Static callback entry points for ProcessTrace
    static void WINAPI on_event_record(PEVENT_RECORD p_event);
    static ULONG WINAPI on_trace_buffer(PEVENT_TRACE_LOGFILEW p_log) noexcept;

    void update_sync_time_for_test(uint64_t utc, uint64_t qpc) noexcept {
        update_sync_time(utc, qpc);
    }

    // Minimal deterministic test hooks for Phase 8 persistent pre-warm verification (no Admin ETW required).
    void set_capture_start_qpc_for_test(uint64_t qpc) noexcept {
        capture_start_qpc_.store(qpc, std::memory_order_release);
    }
    void bind_capture_for_test(FlightRecorder* rec, TriggerEngine* eng, bool capturing, bool user_prov_active = true, bool kernel_prov_active = false) noexcept {
        active_recorder_.store(rec, std::memory_order_release);
        active_trigger_engine_.store(eng, std::memory_order_release);
        user_providers_active_.store(user_prov_active, std::memory_order_release);
        kernel_providers_active_.store(kernel_prov_active, std::memory_order_release);
        capturing_.store(capturing, std::memory_order_release);
    }
    void set_session_handles_for_test(TRACEHANDLE user_h, TRACEHANDLE kernel_h, uint64_t user_qpc, uint64_t kernel_qpc) noexcept {
        user_session_handle_.store(user_h, std::memory_order_release);
        kernel_session_handle_.store(kernel_h, std::memory_order_release);
        user_last_processed_qpc_.store(user_qpc, std::memory_order_release);
        kernel_last_processed_qpc_.store(kernel_qpc, std::memory_order_release);
    }
    [[nodiscard]] bool has_active_capture_bindings_for_test() const noexcept {
        return active_recorder_.load(std::memory_order_acquire) != nullptr ||
               active_trigger_engine_.load(std::memory_order_acquire) != nullptr;
    }

    void read_sync_time(uint64_t& out_utc, uint64_t& out_qpc) const noexcept {
        uint64_t s1 = 0, s2 = 0;
        do {
            s1 = sync_time_seq_.load(std::memory_order_acquire);
            while (s1 % 2 != 0) {
                cpu_pause();
                s1 = sync_time_seq_.load(std::memory_order_acquire);
            }
            out_utc = sync_time_utc_.load(std::memory_order_relaxed);
            out_qpc = sync_time_qpc_.load(std::memory_order_relaxed);
            std::atomic_thread_fence(std::memory_order_acquire);
            s2 = sync_time_seq_.load(std::memory_order_acquire);
        } while (s1 != s2);
    }

private:
    struct EventContext {
        uint64_t timestamp{0};
        uint32_t pid{0};
        uint32_t tid{0};
        uint8_t cpu{0};
        uint16_t event_id{0};
        uint8_t opcode{0};
        FlightRecorder* recorder{nullptr};
        TriggerEngine* engine{nullptr};
    };

    void handle_dxgi_event(PEVENT_RECORD p_event, EtwEventRecord& rec, const EventContext& ctx) noexcept;
    void handle_audio_event(PEVENT_RECORD p_event, EtwEventRecord& rec, const EventContext& ctx) noexcept;
    void handle_dxgkrnl_flip_event(PEVENT_RECORD p_event, EtwEventRecord& rec, const EventContext& ctx) noexcept;
    void handle_dxgkrnl_present_event(PEVENT_RECORD p_event, EtwEventRecord& rec, const EventContext& ctx) noexcept;
    void handle_dxgkrnl_vsync_event(PEVENT_RECORD p_event, EtwEventRecord& rec, const EventContext& ctx) noexcept;
    void handle_dxgkrnl_vidmm_event(PEVENT_RECORD p_event, EtwEventRecord& rec, const EventContext& ctx) noexcept;
    void handle_dxgkrnl_paging_event(PEVENT_RECORD p_event, EtwEventRecord& rec, const EventContext& ctx) noexcept;
    void handle_dwm_event(PEVENT_RECORD p_event, EtwEventRecord& rec, const EventContext& ctx) noexcept;
    void handle_power_event(PEVENT_RECORD p_event, EtwEventRecord& rec, const EventContext& ctx) noexcept;
    void handle_antimalware_event(PEVENT_RECORD p_event, EtwEventRecord& rec, const EventContext& ctx) noexcept;
    void handle_d3d12_event(PEVENT_RECORD p_event, EtwEventRecord& rec, const EventContext& ctx) noexcept;
    void handle_kernel_memory_event(PEVENT_RECORD p_event, EtwEventRecord& rec, const EventContext& ctx) noexcept;
    void handle_process_event(PEVENT_RECORD p_event, EtwEventRecord& rec, const EventContext& ctx) noexcept;
    void handle_nt_dpc_isr_event(PEVENT_RECORD p_event, EtwEventRecord& rec, const EventContext& ctx) noexcept;
    void handle_nt_thread_event(PEVENT_RECORD p_event, const EventContext& ctx) noexcept;
    void handle_nt_cswitch_event(PEVENT_RECORD p_event, EtwEventRecord& rec, const EventContext& ctx) noexcept;
    void handle_nt_disk_event(PEVENT_RECORD p_event, EtwEventRecord& rec, const EventContext& ctx) noexcept;
    void handle_nt_fault_event(PEVENT_RECORD p_event, EtwEventRecord& rec, const EventContext& ctx) noexcept;

    // Hot-path emission helpers. Zero-allocation, lock-free:
    // emit_event: flight recorder (if include_in_flight) + NDJSON writer
    void emit_event(FlightRecorder& rec_sink, const EtwEventRecord& rec, bool include_in_flight = true, RingLane lane = RingLane::KERNEL) noexcept;
    // emit_ndjson_only: NDJSON writer only (explicit semantic marker for un-retained stream fidelity)
    void emit_ndjson_only(const EtwEventRecord& rec) noexcept;

    std::atomic<NdjsonWriter*> ndjson_writer_{nullptr};

    void update_sync_time(uint64_t utc, uint64_t qpc) noexcept {
        const uint64_t s = sync_time_seq_.load(std::memory_order_relaxed);
        sync_time_seq_.store(s + 1, std::memory_order_relaxed); // odd = write in progress
        std::atomic_thread_fence(std::memory_order_release);
        sync_time_utc_.store(utc, std::memory_order_relaxed);
        sync_time_qpc_.store(qpc, std::memory_order_relaxed);
        std::atomic_thread_fence(std::memory_order_release);
        sync_time_seq_.store(s + 2, std::memory_order_release); // even = published
    }

    static ULONG stop_trace_session_handle(std::atomic<TRACEHANDLE>& sess_atomic) noexcept;
    static void close_trace_consumer_handle(std::atomic<TRACEHANDLE>& trace_atomic) noexcept;

    void prime_sync_time_unlocked() noexcept;
    void reset_per_capture_state_locked() noexcept;
    void clear_transient_caches_locked() noexcept;
    void clear_all_caches_locked() noexcept;
    void seed_tid_to_pid_from_snapshot_locked() noexcept;
    void end_capture_locked() noexcept;
    void shutdown_sessions_locked() noexcept;
    bool is_session_healthy_locked(
        const std::atomic<TRACEHANDLE>& sess_atomic,
        const std::atomic<bool>& consumer_failed,
        const std::thread& consumer_thread
    ) const noexcept;
    SessionStartResult prewarm_sessions_locked(bool include_kernel);
    void enable_user_providers_locked(TRACEHANDLE local_user_handle, ProviderStatus& local_status, bool& any_enabled, ULONG& first_err);
    void disable_user_providers_locked(TRACEHANDLE user_handle) noexcept;
    bool enable_kernel_providers_locked(TRACEHANDLE kernel_handle, ULONG flags, bool enable_profile, bool is_legacy, ProviderStatus& out_status, ULONG& out_err) noexcept;
    void disable_kernel_providers_locked(TRACEHANDLE kernel_handle, bool is_legacy) noexcept;
    void snapshot_loss_baselines_locked() noexcept;
    void active_flush_worker_loop();
    void drain_hotpath_warnings();
    void ensure_schemas_validated_locked() noexcept;
    bool validate_dwm_glitch_schema(DwmGlitchSchema& out_schema) noexcept;
    bool validate_audio_glitch_schema(AudioGlitchSchema& out_schema) noexcept;
    void user_trace_consumer_loop();
    void kernel_trace_consumer_loop();

    FlightRecorder* default_recorder_{nullptr};
    TriggerEngine* default_engine_{nullptr};
    std::atomic<FlightRecorder*> active_recorder_{nullptr};
    std::atomic<TriggerEngine*> active_trigger_engine_{nullptr};
    EtwSessionConfig config_;
    const uint64_t qpc_freq_;

    std::mutex lifecycle_mutex_;
    std::mutex flush_cv_mutex_;
    std::condition_variable flush_cv_;
    std::atomic<bool> running_{false};
    std::atomic<bool> capturing_{false};
    std::atomic<uint64_t> capture_start_qpc_{0};
    std::atomic<bool> user_providers_active_{false};
    std::atomic<bool> kernel_providers_active_{false};
    bool kernel_is_legacy_fallback_{false};
    bool kernel_started_on_demand_{false};
    bool schemas_validated_{false};
    std::atomic<bool> flush_stop_requested_{false};
    std::atomic<bool> user_stop_requested_{false};
    std::atomic<bool> kernel_stop_requested_{false};
    std::atomic<uint32_t> target_pid_{0};
    alignas(64) std::atomic<uint32_t> in_flight_callbacks_{0};
    alignas(64) std::atomic<uint64_t> user_last_processed_qpc_{0};
    alignas(64) std::atomic<uint64_t> kernel_last_processed_qpc_{0};
    alignas(64) std::atomic<uint64_t> test_last_processed_qpc_{0};

    // Single-consumer (user_consumer_thread_) peak-retaining 50 ms dedup ring for DWM SCHEDULE_GLITCH.
    struct DwmDedupEntry {
        uint64_t timestamp_qpc{0};
        uint32_t duration_us{0};
    };
    DwmDedupEntry recent_dwm_glitches_[DWM_DEDUP_BUFFER_SIZE]{};
    uint32_t recent_dwm_glitch_idx_{0};
    DwmGlitchSchema dwm_glitch_schema_{};
    AudioGlitchSchema audio_glitch_schema_{};
    static constexpr uint32_t pack_provider_status(const ProviderStatus& s) noexcept {
        uint32_t mask = 0;
        if (s.dxgi_enabled)             mask |= (1U << 0);
        if (s.audio_enabled)            mask |= (1U << 1);
        if (s.dxgkrnl_enabled)          mask |= (1U << 2);
        if (s.dwm_core_enabled)         mask |= (1U << 3);
        if (s.kernel_dpc_enabled)       mask |= (1U << 4);
        if (s.kernel_disk_enabled)      mask |= (1U << 5);
        if (s.kernel_cswitch_enabled)   mask |= (1U << 6);
        if (s.kernel_pagefault_enabled) mask |= (1U << 7);
        if (s.processor_power_enabled)  mask |= (1U << 8);
        if (s.antimalware_enabled)      mask |= (1U << 9);
        if (s.d3d12_enabled)            mask |= (1U << 10);
        if (s.kernel_memory_enabled)    mask |= (1U << 11);
        if (s.kernel_process_enabled)   mask |= (1U << 12);
        return mask;
    }

    static constexpr ProviderStatus unpack_provider_status(uint32_t mask) noexcept {
        ProviderStatus s{};
        s.dxgi_enabled             = (mask & (1U << 0)) != 0;
        s.audio_enabled            = (mask & (1U << 1)) != 0;
        s.dxgkrnl_enabled          = (mask & (1U << 2)) != 0;
        s.dwm_core_enabled         = (mask & (1U << 3)) != 0;
        s.kernel_dpc_enabled       = (mask & (1U << 4)) != 0;
        s.kernel_disk_enabled      = (mask & (1U << 5)) != 0;
        s.kernel_cswitch_enabled   = (mask & (1U << 6)) != 0;
        s.kernel_pagefault_enabled = (mask & (1U << 7)) != 0;
        s.processor_power_enabled  = (mask & (1U << 8)) != 0;
        s.antimalware_enabled      = (mask & (1U << 9)) != 0;
        s.d3d12_enabled            = (mask & (1U << 10)) != 0;
        s.kernel_memory_enabled    = (mask & (1U << 11)) != 0;
        s.kernel_process_enabled   = (mask & (1U << 12)) != 0;
        return s;
    }

    std::atomic<uint64_t> sync_time_utc_{0};
    std::atomic<uint64_t> sync_time_qpc_{0};
    std::atomic<uint64_t> sync_time_seq_{0};
    std::atomic<uint32_t> provider_status_mask_{0};
    std::atomic<uint32_t> user_events_lost_{0};
    std::atomic<uint32_t> kernel_events_lost_{0};
    std::atomic<uint32_t> user_buffers_lost_{0};
    std::atomic<uint32_t> kernel_buffers_lost_{0};
    std::atomic<uint32_t> user_events_lost_base_{0};
    std::atomic<uint32_t> kernel_events_lost_base_{0};
    std::atomic<uint32_t> user_buffers_lost_base_{0};
    std::atomic<uint32_t> kernel_buffers_lost_base_{0};
    std::atomic<uint64_t> short_dpc_drops_{0};
    std::atomic<uint32_t> short_dpc_first_info_{0};
    std::atomic<uint32_t> cached_dwm_pid_{0};

    // One-shot hot-path warning latches (set on ETW callbacks, drained on flush worker & stop())
    std::atomic<bool> dxgi_layout_drift_latched_{false};
    std::atomic<bool> dxgi_layout_drift_pending_{false};
    std::atomic<uint16_t> dxgi_layout_drift_event_id_{0};
    std::atomic<uint32_t> dxgi_layout_drift_raw_sync_{0};

    std::atomic<bool> dxgi_short_payload_latched_{false};
    std::atomic<bool> dxgi_short_payload_pending_{false};
    std::atomic<uint16_t> dxgi_short_payload_event_id_{0};
    std::atomic<uint16_t> dxgi_short_payload_len_{0};

    std::atomic<bool> dxgkrnl_offset_drift_latched_{false};
    std::atomic<bool> dxgkrnl_offset_drift_pending_{false};
    std::atomic<uint32_t> dxgkrnl_offset_drift_vidpn_{0};

    std::atomic<bool> filetime_fallback_latched_{false};
    std::atomic<bool> filetime_fallback_pending_{false};

    std::atomic<bool> process_start_layout_drift_latched_{false};
    std::atomic<bool> process_start_layout_drift_pending_{false};
    std::atomic<uint8_t> process_start_layout_drift_version_{0};
    std::atomic<uint16_t> process_start_layout_drift_len_{0};

    std::atomic<bool> dwm_layout_drift_latched_{false};
    std::atomic<bool> dwm_layout_drift_pending_{false};
    std::atomic<uint16_t> dwm_layout_drift_event_id_{0};
    std::atomic<uint8_t> dwm_layout_drift_version_{0};
    std::atomic<uint16_t> dwm_layout_drift_len_{0};

    std::atomic<bool> user_consumer_failed_{false};
    std::atomic<bool> kernel_consumer_failed_{false};
    std::atomic<uint32_t> user_start_error_{0};
    std::atomic<uint32_t> kernel_start_error_{0};

    std::wstring kernel_session_name_;

    std::atomic<TRACEHANDLE> user_session_handle_{0};
    std::atomic<TRACEHANDLE> kernel_session_handle_{0};
    std::atomic<TRACEHANDLE> user_trace_handle_{INVALID_PROCESSTRACE_HANDLE};
    std::atomic<TRACEHANDLE> kernel_trace_handle_{INVALID_PROCESSTRACE_HANDLE};

    std::thread flush_worker_thread_;
    std::thread user_consumer_thread_;
    std::thread kernel_consumer_thread_;

    // Single-threaded LRU set-associative caches (user_consumer_thread_ only)
    internal::SetAssociativeCache<PresentInFlight, 2048, 8> in_flight_present_;
    // Single-threaded LRU set-associative cache (kernel_consumer_thread_ only)
    internal::SetAssociativeCache<DiskInFlight, 2048, 8> in_flight_disk_;
    // Single-threaded LRU set-associative cache (user_consumer_thread_ only)
    internal::SetAssociativeCache<AntimalwareScanInFlight, 512, 8> in_flight_scans_;
    // Single-writer (user_consumer_thread_), wait-free multi-reader (correlator) seqlock table
    internal::WaitFreeSeqlockTable<AntimalwarePathEntry, 512> antimalware_paths_;
    // Single-threaded LRU set-associative caches (user_consumer_thread_ only)
    internal::SetAssociativeCache<PsoInFlight, 1024, 8> in_flight_pso_table_;
    internal::SetAssociativeCache<WorkingSetTrimInFlight, 256, 8> in_flight_ws_trims_;
    // Single-threaded LRU set-associative caches (kernel_consumer_thread_ only; no atomics/eviction scans)
    internal::SetAssociativeCache<ThreadSwitchOut, 65536, 8> in_flight_threads_;
    internal::SetAssociativeCache<TidPidEntry, 32768, 8> tid_to_pid_;
    // Single-threaded LRU set-associative caches (user_consumer_thread_ only)
    internal::SetAssociativeCache<LastPresentEntry, 2048, 8> last_present_table_;
    internal::SetAssociativeCache<LastFlipEntry, 2048, 8> last_flip_table_;
};

// Formats a Win32 ETW StartTraceW error code into a concise user-facing description.
std::string format_etw_start_error(uint32_t win32_err, bool is_elevated = false);

namespace detail {
// Parses a Stuttometer-owned ETW session name ("StuttometerKernelSession_<pid>" or
// "StuttometerUserSession_<pid>") into a validated non-zero 32-bit PID.
bool parse_stuttometer_session_pid(std::wstring_view session_name, uint32_t& out_pid) noexcept;

// Pure buffer parsers for TDH TRACE_EVENT_INFO manifest validation (bounds-checked, no TDH calls).
bool parse_audio_glitch_manifest_info(
    const uint8_t* buf, size_t buf_size, AudioGlitchSchema& out_schema
) noexcept;
bool parse_dwm_glitch_manifest_info(
    const uint8_t* buf, size_t buf_size, DwmGlitchSchema& out_schema
) noexcept;
} // namespace detail

// Runs non-destructive environment and ETW provider diagnostics to the specified output stream.
// Returns true if all critical requirements pass (exit code 0), or false if any critical component fails (exit code 3).
bool run_environment_self_check(std::ostream& out);

} // namespace stuttometer
