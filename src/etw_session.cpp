#include <iostream>
#include <chrono>
#include <thread>
#include <atomic>
#include <algorithm>
#include <vector>
#include <cstring>
#include <cassert>
#include "stuttometer/etw_session.hpp"
#include "stuttometer/constants.hpp"
#include "stuttometer/ndjson_writer.hpp"
#include "stuttometer/privilege_utils.hpp"
#include "stuttometer/internal/etw_kernel_opcodes.hpp"
#include "stuttometer/internal/etw_system_providers.hpp"
#include "stuttometer/internal/timebase.hpp"
#include <tdh.h>
#include <tlhelp32.h>

namespace stuttometer {

static_assert(sizeof(etw_sys::RawGuid) == sizeof(GUID), "RawGuid must match Win32 GUID size");

static constexpr GUID to_win_guid(const etw_sys::RawGuid& g) noexcept {
    return GUID{
        g.data1,
        g.data2,
        g.data3,
        { g.data4[0], g.data4[1], g.data4[2], g.data4[3],
          g.data4[4], g.data4[5], g.data4[6], g.data4[7] }
    };
}

#ifdef SYSTEM_INTERRUPT_KW_DPC
static_assert(etw_sys::KW_INTERRUPT_GENERAL    == SYSTEM_INTERRUPT_KW_GENERAL);
static_assert(etw_sys::KW_INTERRUPT_DPC        == SYSTEM_INTERRUPT_KW_DPC);
static_assert(etw_sys::KW_IO_DISK              == SYSTEM_IO_KW_DISK);
static_assert(etw_sys::KW_IO_DISK_INIT         == SYSTEM_IO_KW_DISK_INIT);
static_assert(etw_sys::KW_MEMORY_HARD_FAULTS   == SYSTEM_MEMORY_KW_HARD_FAULTS);
static_assert(etw_sys::KW_MEMORY_VIRTUAL_ALLOC == SYSTEM_MEMORY_KW_VIRTUAL_ALLOC);
static_assert(etw_sys::KW_PROCESS_THREAD       == SYSTEM_PROCESS_KW_THREAD);
static_assert(etw_sys::KW_SCHEDULER_CSWITCH    == SYSTEM_SCHEDULER_KW_CONTEXT_SWITCH);
static_assert(etw_sys::KW_PROFILE_GENERAL      == SYSTEM_PROFILE_KW_GENERAL);
#endif

static bool is_win11_system_providers_supported() noexcept {
    using RtlGetVersionFn = LONG(WINAPI*)(OSVERSIONINFOW*);
    HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
    if (!ntdll) return false;
    auto fn = reinterpret_cast<RtlGetVersionFn>(GetProcAddress(ntdll, "RtlGetVersion"));
    if (!fn) return false;
    OSVERSIONINFOW info{};
    info.dwOSVersionInfoSize = sizeof(info);
    if (fn(&info) != 0) return false;
    return info.dwBuildNumber >= 20348;
}

static constexpr const wchar_t* USER_SESSION_PREFIX = L"StuttometerUserSession_";
static constexpr const wchar_t* KERNEL_SYSTEM_SESSION_PREFIX = L"StuttometerKernelSession_";
static constexpr const wchar_t* CKCL_SESSION_NAME = L"Circular Kernel Context Logger";

static std::wstring get_user_session_name() {
    return std::wstring(USER_SESSION_PREFIX) + std::to_wstring(GetCurrentProcessId());
}
static std::wstring get_kernel_session_name() {
    return std::wstring(KERNEL_SYSTEM_SESSION_PREFIX) + std::to_wstring(GetCurrentProcessId());
}
static constexpr const wchar_t* KERNEL_SESSION_NAME = KERNEL_LOGGER_NAMEW;

std::string format_etw_start_error(uint32_t win32_err, bool is_elevated) {
    switch (win32_err) {
        case ERROR_SUCCESS:
            return "Success";
        case ERROR_ACCESS_DENIED:
            if (is_elevated) {
                return "Error 5: Access denied (already elevated; ETW session creation blocked by kernel anti-cheat such as EA AntiCheat / Javelin or WMI/ETW security policy. Try starting capture before launching the game)";
            }
            return "Error 5: Access denied (run as Administrator with SeSystemProfilePrivilege)";
        case ERROR_INVALID_PARAMETER:
            return "Error 87: Invalid ETW session parameter";
        case ERROR_ALREADY_EXISTS:
            return "Error 183: Trace session already owned by another tool (e.g. WPA, xperf, PresentMon, or Antivirus)";
        case ERROR_NO_SYSTEM_RESOURCES:
            return "Error 1450: Insufficient system resources for ETW session (active ETW session or system logger slot limit reached)";
        case ERROR_NOT_FOUND:
            return "Error 1168: Required ETW provider or schema not found";
        default:
            return "Error " + std::to_string(win32_err);
    }
}

namespace {

struct ActiveEtwSessionInfo {
    std::wstring name;
    GUID guid{};
    ULONG log_file_mode{0};
};

std::string wide_to_ascii_lossy(const std::wstring& w) {
    std::string out;
    out.reserve(w.size());
    for (wchar_t ch : w) {
        out.push_back((ch >= 0x20 && ch <= 0x7E) ? static_cast<char>(ch) : '?');
    }
    return out;
}

bool query_active_etw_sessions(std::vector<ActiveEtwSessionInfo>& out_sessions, ULONG& out_status) {
    out_sessions.clear();
    out_status = ERROR_SUCCESS;

    constexpr size_t MAX_NAME_CHARS = 1024;
    constexpr size_t EXTRA_BYTES = 2 * MAX_NAME_CHARS * sizeof(wchar_t); // 4096 bytes
    constexpr size_t ENTRY_SIZE = sizeof(EVENT_TRACE_PROPERTIES) + EXTRA_BYTES;
    struct alignas(EVENT_TRACE_PROPERTIES) QueryEntry {
        uint8_t bytes[ENTRY_SIZE]{};
    };
    static_assert(sizeof(QueryEntry) >= ENTRY_SIZE &&
                  (sizeof(QueryEntry) % alignof(EVENT_TRACE_PROPERTIES)) == 0,
                  "QueryEntry must preserve EVENT_TRACE_PROPERTIES alignment");

    constexpr size_t CAPACITIES[] = { 64, 128, 256 };
    constexpr size_t NUM_CAPACITIES = sizeof(CAPACITIES) / sizeof(CAPACITIES[0]);

    for (size_t attempt = 0; attempt < NUM_CAPACITIES; ++attempt) {
        const size_t cap = CAPACITIES[attempt];
        const bool is_last = (attempt + 1 == NUM_CAPACITIES);

        std::vector<QueryEntry> storage(cap);
        std::vector<PEVENT_TRACE_PROPERTIES> ptrs(cap, nullptr);
        for (size_t i = 0; i < cap; ++i) {
            auto* p = reinterpret_cast<PEVENT_TRACE_PROPERTIES>(storage[i].bytes);
            p->Wnode.BufferSize = static_cast<ULONG>(ENTRY_SIZE);
            p->LoggerNameOffset = sizeof(EVENT_TRACE_PROPERTIES);
            p->LogFileNameOffset = static_cast<ULONG>(sizeof(EVENT_TRACE_PROPERTIES) + MAX_NAME_CHARS * sizeof(wchar_t));
            ptrs[i] = p;
        }

        ULONG session_count = 0;
        ULONG status = QueryAllTracesW(ptrs.data(), static_cast<ULONG>(cap), &session_count);
        out_status = status;
        if (status == ERROR_MORE_DATA && !is_last) {
            continue;
        }
        if (status != ERROR_SUCCESS && !(status == ERROR_MORE_DATA && is_last)) {
            return false;
        }

        const size_t safe_count = std::min<size_t>(session_count, cap);
        out_sessions.reserve(safe_count);
        for (size_t i = 0; i < safe_count; ++i) {
            const auto* p = ptrs[i];
            if (!p) continue;
            ActiveEtwSessionInfo info{};
            info.guid = p->Wnode.Guid;
            info.log_file_mode = p->LogFileMode;
            const size_t valid_bytes = std::min<size_t>(p->Wnode.BufferSize, ENTRY_SIZE);
            if (p->LoggerNameOffset >= sizeof(EVENT_TRACE_PROPERTIES) &&
                p->LoggerNameOffset < valid_bytes &&
                (p->LoggerNameOffset % alignof(wchar_t)) == 0) {
                const auto* raw = reinterpret_cast<const uint8_t*>(p);
                const auto* name_ptr = reinterpret_cast<const wchar_t*>(raw + p->LoggerNameOffset);
                const size_t max_chars = (valid_bytes - p->LoggerNameOffset) / sizeof(wchar_t);
                const size_t len = wcsnlen(name_ptr, max_chars);
                info.name.assign(name_ptr, len);
            }
            out_sessions.push_back(std::move(info));
        }
        return true;
    }

    return false;
}

bool is_pid_confirmed_dead(uint32_t pid) noexcept {
    HANDLE h_proc = OpenProcess(SYNCHRONIZE, FALSE, pid);
    if (!h_proc) {
        return GetLastError() == ERROR_INVALID_PARAMETER;
    }
    const DWORD wait_res = WaitForSingleObject(h_proc, 0);
    CloseHandle(h_proc);
    return wait_res == WAIT_OBJECT_0;
}

void sweep_orphaned_stuttometer_sessions() {
    std::vector<ActiveEtwSessionInfo> sessions;
    ULONG query_status = ERROR_SUCCESS;
    if (!query_active_etw_sessions(sessions, query_status)) {
        return;
    }

    const uint32_t self_pid = GetCurrentProcessId();
    constexpr size_t EXTRA_BYTES = 2 * 1024 * sizeof(wchar_t); // 4096 bytes
    constexpr size_t PROP_SIZE = sizeof(EVENT_TRACE_PROPERTIES) + EXTRA_BYTES;
    alignas(EVENT_TRACE_PROPERTIES) uint8_t stop_buf[PROP_SIZE]{};

    for (const auto& s : sessions) {
        uint32_t pid = 0;
        if (!detail::parse_stuttometer_session_pid(s.name, pid) || pid == self_pid) {
            continue;
        }
        if (!is_pid_confirmed_dead(pid)) {
            continue;
        }
        std::memset(stop_buf, 0, sizeof(stop_buf));
        auto* p_stop = reinterpret_cast<PEVENT_TRACE_PROPERTIES>(stop_buf);
        p_stop->Wnode.BufferSize = static_cast<ULONG>(PROP_SIZE);
        p_stop->LoggerNameOffset = sizeof(EVENT_TRACE_PROPERTIES);
        ULONG stop_status = ControlTraceW(0, s.name.c_str(), p_stop, EVENT_TRACE_CONTROL_STOP);
        if (stop_status == ERROR_SUCCESS) {
            std::cerr << "[ETW] Notice: Cleaned up orphaned session '"
                      << wide_to_ascii_lossy(s.name) << "' from dead PID " << pid << ".\n";
        }
    }
}

bool is_system_logger_session(const ActiveEtwSessionInfo& s) noexcept {
    if ((s.log_file_mode & EVENT_TRACE_SYSTEM_LOGGER_MODE) != 0) {
        return true;
    }
    if (IsEqualGUID(s.guid, SYSTEM_TRACE_CONTROL_GUID) || IsEqualGUID(s.guid, CKCL_GUID)) {
        return true;
    }
    if (_wcsicmp(s.name.c_str(), KERNEL_LOGGER_NAMEW) == 0) {
        return true;
    }
    if (_wcsicmp(s.name.c_str(), CKCL_SESSION_NAME) == 0) {
        return true;
    }
    return false;
}

} // namespace

namespace detail {

bool parse_stuttometer_session_pid(std::wstring_view session_name, uint32_t& out_pid) noexcept {
    out_pid = 0;
    std::wstring_view suffix;
    if (session_name.rfind(KERNEL_SYSTEM_SESSION_PREFIX, 0) == 0) {
        suffix = session_name.substr(std::wcslen(KERNEL_SYSTEM_SESSION_PREFIX));
    } else if (session_name.rfind(USER_SESSION_PREFIX, 0) == 0) {
        suffix = session_name.substr(std::wcslen(USER_SESSION_PREFIX));
    } else {
        return false;
    }

    if (suffix.empty() || suffix.size() > 10 || suffix[0] == L'0') {
        return false;
    }

    uint64_t val = 0;
    for (wchar_t ch : suffix) {
        if (ch < L'0' || ch > L'9') {
            return false;
        }
        val = val * 10 + static_cast<uint64_t>(ch - L'0');
        if (val > UINT32_MAX) {
            return false;
        }
    }
    if (val == 0) {
        return false;
    }

    out_pid = static_cast<uint32_t>(val);
    return true;
}

} // namespace detail

// Named ETW Provider Keywords
constexpr uint64_t ETW_KEYWORD_DXGI_DEFAULT             = 0x0000000000000003ULL;
constexpr uint64_t ETW_KEYWORD_AUDIO_GLITCH             = audio_layout::glitch_detection::KEYWORD; // 0x0400000000000000: GlitchDetection (Channel 20, Task 123, Events 26-49)
constexpr uint64_t ETW_KEYWORD_DXGKRNL_DEFAULT          = 0x00000000000004A5ULL | 0x0000000008000000ULL; // 0x080004A5: DriverEvents | Memory | Cdd | References | Base | Present (bit 27; Profiler 0x2 intentionally excluded)
constexpr uint64_t ETW_KEYWORD_DWM_CORE_GLITCH          = dwm_layout::schedule_glitch::KEYWORD; // 0x4: FrameDrawInconsistencyInformation
constexpr uint64_t ETW_KEYWORD_KERNEL_PROCESSOR_POWER   = 0x8000000000000085ULL; // Include System channel bit 63 for Event 37 (LongCapInfo)
constexpr uint64_t ETW_KEYWORD_ANTIMALWARE_ALL          = 0x00000000FFFFFFFFULL;
constexpr uint64_t ETW_KEYWORD_D3D12_DEFAULT            = 0x0000000000000C80ULL; // ObjectLifetime (0x80) | APIs (0x400) | SODB (0x800)
constexpr uint64_t ETW_KEYWORD_KERNEL_MEMORY_DEFAULT    = 0x0000000000000280ULL; // WS_SWAP (0x80) | PHYSICAL_ALLOC (0x200)
constexpr uint64_t ETW_KEYWORD_KERNEL_PROCESS_DEFAULT   = 0x0000000000000010ULL; // WINEVENT_KEYWORD_PROCESS (0x10)

namespace {
// Load-bearing assumption: real-time ETW ProcessTrace() invokes EventRecordCallback
// and BufferCallback synchronously on the thread that called ProcessTrace(). Binding
// the active consumer's (manager, watermark, stop_flag) tuple in thread_local storage
// routes per-session watermark updates and BufferCallback stop checks with zero
// std::thread::get_id() race or string comparison.
thread_local const EtwSessionManager* tl_consumer_mgr = nullptr;
thread_local std::atomic<uint64_t>* tl_consumer_watermark = nullptr;
thread_local std::atomic<bool>* tl_consumer_stop_flag = nullptr;

struct ConsumerWatermarkScope {
    const EtwSessionManager* prev_mgr;
    std::atomic<uint64_t>* prev_watermark;
    std::atomic<bool>* prev_stop_flag;

    ConsumerWatermarkScope(
        const EtwSessionManager* mgr,
        std::atomic<uint64_t>* watermark,
        std::atomic<bool>* stop_flag
    ) noexcept
        : prev_mgr(tl_consumer_mgr)
        , prev_watermark(tl_consumer_watermark)
        , prev_stop_flag(tl_consumer_stop_flag) {
        tl_consumer_mgr = mgr;
        tl_consumer_watermark = watermark;
        tl_consumer_stop_flag = stop_flag;
    }
    ~ConsumerWatermarkScope() noexcept {
        tl_consumer_mgr = prev_mgr;
        tl_consumer_watermark = prev_watermark;
        tl_consumer_stop_flag = prev_stop_flag;
    }
    ConsumerWatermarkScope(const ConsumerWatermarkScope&) = delete;
    ConsumerWatermarkScope& operator=(const ConsumerWatermarkScope&) = delete;
};
} // namespace

void EtwSessionManager::set_ndjson_writer(NdjsonWriter* writer) {
    std::lock_guard<std::mutex> lock(lifecycle_mutex_);
    if (capturing_.load(std::memory_order_acquire)) {
        return;
    }
    NdjsonWriter* prev = ndjson_writer_.exchange(writer, std::memory_order_acq_rel);
    if (prev && prev != writer) {
        prev->set_meta_source(nullptr);
    }
    if (writer) {
        writer->set_meta_source([this]() -> NdjsonMetaSnapshot {
            NdjsonMetaSnapshot snap;
            snap.qpc_freq = qpc_freq_;
            read_sync_time(snap.sync_utc, snap.sync_qpc);
            return snap;
        });
    }
}

void EtwSessionManager::refresh_dwm_pid() noexcept {
    const uint32_t pid = resolve_process_name_to_pid("dwm.exe");
    if (pid != 0) {
        cached_dwm_pid_.store(pid, std::memory_order_relaxed);
    }
}

void EtwSessionManager::emit_event(FlightRecorder& rec_sink, const EtwEventRecord& rec, bool include_in_flight, RingLane lane) noexcept {
    if (include_in_flight) {
        rec_sink.push(rec, lane);
    }
    if (NdjsonWriter* w = ndjson_writer_.load(std::memory_order_acquire)) {
        w->push(rec);
    }
}

void EtwSessionManager::emit_ndjson_only(const EtwEventRecord& rec) noexcept {
    if (NdjsonWriter* w = ndjson_writer_.load(std::memory_order_acquire)) {
        w->push(rec);
    }
}

EtwSessionManager::EtwSessionManager(
    FlightRecorder& flight_recorder,
    TriggerEngine& trigger_engine,
    const EtwSessionConfig& config
)
    : default_recorder_(&flight_recorder)
    , default_engine_(&trigger_engine)
    , active_recorder_(&flight_recorder)
    , active_trigger_engine_(&trigger_engine)
    , config_(config)
    , qpc_freq_(get_qpc_frequency())
{
    for (size_t i = 0; i < DWM_DEDUP_BUFFER_SIZE; ++i) {
        recent_dwm_glitches_[i] = {};
    }
}

EtwSessionManager::EtwSessionManager(const EtwSessionConfig& base_config)
    : config_(base_config)
    , qpc_freq_(get_qpc_frequency())
{
    for (size_t i = 0; i < DWM_DEDUP_BUFFER_SIZE; ++i) {
        recent_dwm_glitches_[i] = {};
    }
}

EtwSessionManager::~EtwSessionManager() {
    stop();
    // Defensively stop any non-zero session handles even if running_ was already false.
    stop_user_session();
    stop_kernel_session();
    try {
        set_ndjson_writer(nullptr);
    } catch (...) {}
}

void EtwSessionManager::prime_sync_time_unlocked() noexcept {
    FILETIME ft{};
    GetSystemTimePreciseAsFileTime(&ft);
    ULARGE_INTEGER uli{};
    uli.LowPart = ft.dwLowDateTime;
    uli.HighPart = ft.dwHighDateTime;
    update_sync_time(uli.QuadPart, get_current_qpc());
}

void EtwSessionManager::prime_sync_time() noexcept {
    std::lock_guard<std::mutex> lock(lifecycle_mutex_);
    if (capturing_.load(std::memory_order_acquire)) {
        return;
    }
    prime_sync_time_unlocked();
}

void EtwSessionManager::clear_transient_caches_locked() noexcept {
    in_flight_present_.clear();
    in_flight_disk_.clear();
    in_flight_scans_.clear();
    in_flight_pso_table_.clear();
    in_flight_ws_trims_.clear();
    in_flight_threads_.clear();
    tid_to_pid_.clear();
    last_present_table_.clear();
    last_flip_table_.clear();
}

void EtwSessionManager::clear_all_caches_locked() noexcept {
    clear_transient_caches_locked();
    antimalware_paths_.clear();
}

void EtwSessionManager::clear_resolved_path_cache() noexcept {
    std::lock_guard<std::mutex> lock(lifecycle_mutex_);
    if (!capturing_.load(std::memory_order_acquire)) {
        antimalware_paths_.clear();
    }
}

void EtwSessionManager::reset_per_capture_state_locked() noexcept {
    clear_all_caches_locked();
    user_last_processed_qpc_.store(0, std::memory_order_release);
    kernel_last_processed_qpc_.store(0, std::memory_order_release);
    test_last_processed_qpc_.store(0, std::memory_order_release);
    for (auto& e : recent_dwm_glitches_) {
        e = {};
    }
    recent_dwm_glitch_idx_ = 0;
    short_dpc_drops_.store(0, std::memory_order_release);
    short_dpc_first_info_.store(0, std::memory_order_relaxed);
    provider_status_mask_.store(0, std::memory_order_release);
    user_providers_active_.store(false, std::memory_order_release);
    kernel_providers_active_.store(false, std::memory_order_release);

    // Reset all one-shot warning latches (6 existing + filetime_fallback).
    dxgi_layout_drift_latched_.store(false, std::memory_order_relaxed);
    dxgi_layout_drift_pending_.store(false, std::memory_order_release);
    dxgi_layout_drift_event_id_.store(0, std::memory_order_relaxed);
    dxgi_layout_drift_raw_sync_.store(0, std::memory_order_relaxed);

    dxgi_short_payload_latched_.store(false, std::memory_order_relaxed);
    dxgi_short_payload_pending_.store(false, std::memory_order_release);
    dxgi_short_payload_event_id_.store(0, std::memory_order_relaxed);
    dxgi_short_payload_len_.store(0, std::memory_order_relaxed);

    dxgkrnl_offset_drift_latched_.store(false, std::memory_order_relaxed);
    dxgkrnl_offset_drift_pending_.store(false, std::memory_order_release);
    dxgkrnl_offset_drift_vidpn_.store(0, std::memory_order_relaxed);

    filetime_fallback_latched_.store(false, std::memory_order_relaxed);
    filetime_fallback_pending_.store(false, std::memory_order_release);

    process_start_layout_drift_latched_.store(false, std::memory_order_relaxed);
    process_start_layout_drift_pending_.store(false, std::memory_order_release);
    process_start_layout_drift_version_.store(0, std::memory_order_relaxed);
    process_start_layout_drift_len_.store(0, std::memory_order_relaxed);

    dwm_layout_drift_latched_.store(false, std::memory_order_relaxed);
    dwm_layout_drift_pending_.store(false, std::memory_order_release);
    dwm_layout_drift_event_id_.store(0, std::memory_order_relaxed);
    dwm_layout_drift_version_.store(0, std::memory_order_relaxed);
    dwm_layout_drift_len_.store(0, std::memory_order_relaxed);
}

void EtwSessionManager::seed_tid_to_pid_from_snapshot_locked() noexcept {
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    if (snap == INVALID_HANDLE_VALUE) {
        return;
    }
    const uint64_t now_qpc = get_current_qpc();
    THREADENTRY32 te{};
    te.dwSize = sizeof(te);
    if (Thread32First(snap, &te)) {
        do {
            if (te.dwSize >= FIELD_OFFSET(THREADENTRY32, th32OwnerProcessID) + sizeof(DWORD)) {
                if (te.th32ThreadID != 0 && te.th32OwnerProcessID != 0) {
                    tid_to_pid_.insert(te.th32ThreadID, { now_qpc, te.th32OwnerProcessID });
                }
            }
            te.dwSize = sizeof(te);
        } while (Thread32Next(snap, &te));
    }
    CloseHandle(snap);
}

void EtwSessionManager::snapshot_loss_baselines_locked() noexcept {
    constexpr size_t PROP_SIZE = sizeof(EVENT_TRACE_PROPERTIES) + (2 * 512 * sizeof(wchar_t));
    alignas(EVENT_TRACE_PROPERTIES) uint8_t props_buf[PROP_SIZE]{};
    auto* p_props = reinterpret_cast<PEVENT_TRACE_PROPERTIES>(props_buf);

    uint32_t u_ev = 0, u_buf = 0;
    const TRACEHANDLE user_sess = user_session_handle_.load(std::memory_order_acquire);
    if (user_sess != 0 && user_sess != INVALID_PROCESSTRACE_HANDLE) {
        std::memset(props_buf, 0, PROP_SIZE);
        p_props->Wnode.BufferSize = static_cast<ULONG>(PROP_SIZE);
        p_props->LoggerNameOffset = sizeof(EVENT_TRACE_PROPERTIES);
        if (ControlTraceW(user_sess, nullptr, p_props, EVENT_TRACE_CONTROL_QUERY) == ERROR_SUCCESS) {
            u_ev = p_props->EventsLost;
            u_buf = p_props->LogBuffersLost;
        }
    }
    user_events_lost_base_.store(u_ev, std::memory_order_release);
    user_buffers_lost_base_.store(u_buf, std::memory_order_release);
    user_events_lost_.store(0, std::memory_order_release);
    user_buffers_lost_.store(0, std::memory_order_release);

    uint32_t k_ev = 0, k_buf = 0;
    const TRACEHANDLE kernel_sess = kernel_session_handle_.load(std::memory_order_acquire);
    if (kernel_sess != 0 && kernel_sess != INVALID_PROCESSTRACE_HANDLE) {
        std::memset(props_buf, 0, PROP_SIZE);
        p_props->Wnode.BufferSize = static_cast<ULONG>(PROP_SIZE);
        p_props->LoggerNameOffset = sizeof(EVENT_TRACE_PROPERTIES);
        if (ControlTraceW(kernel_sess, nullptr, p_props, EVENT_TRACE_CONTROL_QUERY) == ERROR_SUCCESS) {
            k_ev = p_props->EventsLost;
            k_buf = p_props->LogBuffersLost;
        }
    }
    kernel_events_lost_base_.store(k_ev, std::memory_order_release);
    kernel_buffers_lost_base_.store(k_buf, std::memory_order_release);
    kernel_events_lost_.store(0, std::memory_order_release);
    kernel_buffers_lost_.store(0, std::memory_order_release);
}

bool EtwSessionManager::is_session_healthy_locked(
    const std::atomic<TRACEHANDLE>& sess_atomic,
    const std::atomic<bool>& consumer_failed,
    const std::thread& consumer_thread
) const noexcept {
    const TRACEHANDLE handle = sess_atomic.load(std::memory_order_acquire);
    if (handle == 0 || handle == INVALID_PROCESSTRACE_HANDLE) {
        return false;
    }
    if (consumer_failed.load(std::memory_order_acquire) || !consumer_thread.joinable()) {
        return false;
    }
    constexpr size_t PROP_SIZE = sizeof(EVENT_TRACE_PROPERTIES) + (2 * 512 * sizeof(wchar_t));
    alignas(EVENT_TRACE_PROPERTIES) uint8_t props_buf[PROP_SIZE]{};
    auto* p_props = reinterpret_cast<PEVENT_TRACE_PROPERTIES>(props_buf);
    p_props->Wnode.BufferSize = static_cast<ULONG>(PROP_SIZE);
    p_props->LoggerNameOffset = sizeof(EVENT_TRACE_PROPERTIES);
    return ControlTraceW(handle, nullptr, p_props, EVENT_TRACE_CONTROL_QUERY) == ERROR_SUCCESS;
}

void EtwSessionManager::enable_user_providers_locked(
    TRACEHANDLE local_user_handle,
    ProviderStatus& local_status,
    bool& any_enabled,
    ULONG& first_err
) {
    any_enabled = false;
    first_err = ERROR_SUCCESS;
    auto record_enable_err = [&first_err](ULONG err) noexcept {
        if (first_err == ERROR_SUCCESS && err != ERROR_SUCCESS) {
            first_err = err;
        }
    };
    if (config_.enable_dxgi) {
        ULONG en_status = EnableTraceEx2(local_user_handle, &DXGI_PROVIDER_GUID, EVENT_CONTROL_CODE_ENABLE_PROVIDER,
                                         TRACE_LEVEL_VERBOSE, ETW_KEYWORD_DXGI_DEFAULT, 0, 0, nullptr);
        if (en_status != ERROR_SUCCESS) {
            record_enable_err(en_status);
            std::cerr << "[ETW] Warning: Failed to enable DXGI provider (Error " << en_status << ")\n";
        } else {
            local_status.dxgi_enabled = true;
            any_enabled = true;
        }
    }
    if (config_.enable_audio) {
        if (!audio_glitch_schema_.valid) {
            std::cerr << "[ETW] Warning: Microsoft-Windows-Audio GlitchDetection schema validation failed on this Windows build; disabling audio glitch ingestion.\n";
        } else {
            struct AudioGlitchEventIdFilter {
                BOOLEAN FilterIn;
                UCHAR   Reserved;
                USHORT  Count;
                USHORT  Events[audio_layout::glitch_detection::EVENT_ID_COUNT];
            } id_filter{};
            id_filter.FilterIn = TRUE;
            id_filter.Count = audio_layout::glitch_detection::EVENT_ID_COUNT;
            for (USHORT i = 0; i < audio_layout::glitch_detection::EVENT_ID_COUNT; ++i) {
                id_filter.Events[i] = static_cast<USHORT>(audio_layout::glitch_detection::EVENT_ID_MIN + i);
            }
            EVENT_FILTER_DESCRIPTOR filter_desc{};
            filter_desc.Ptr = reinterpret_cast<ULONGLONG>(&id_filter);
            filter_desc.Size = sizeof(id_filter);
            filter_desc.Type = EVENT_FILTER_TYPE_EVENT_ID;

            ENABLE_TRACE_PARAMETERS enable_params{};
            enable_params.Version = ENABLE_TRACE_PARAMETERS_VERSION_2;
            enable_params.FilterDescCount = 1;
            enable_params.EnableFilterDesc = &filter_desc;

            ULONG en_status = EnableTraceEx2(local_user_handle, &AUDIO_PROVIDER_GUID, EVENT_CONTROL_CODE_ENABLE_PROVIDER,
                                             TRACE_LEVEL_VERBOSE, audio_glitch_schema_.keyword, 0, 0, &enable_params);
            if (en_status != ERROR_SUCCESS) {
                en_status = EnableTraceEx2(local_user_handle, &AUDIO_PROVIDER_GUID, EVENT_CONTROL_CODE_ENABLE_PROVIDER,
                                           TRACE_LEVEL_VERBOSE, audio_glitch_schema_.keyword, 0, 0, nullptr);
            }
            if (en_status != ERROR_SUCCESS) {
                record_enable_err(en_status);
                std::cerr << "[ETW] Warning: Failed to enable Audio provider (Error " << en_status << ")\n";
            } else {
                local_status.audio_enabled = true;
                any_enabled = true;
            }
        }
    }
    if (config_.enable_dxgkrnl) {
        ULONG en_status = EnableTraceEx2(local_user_handle, &DXGKRNL_PROVIDER_GUID, EVENT_CONTROL_CODE_ENABLE_PROVIDER,
                                         TRACE_LEVEL_INFORMATION, ETW_KEYWORD_DXGKRNL_DEFAULT, 0, 0, nullptr);
        if (en_status != ERROR_SUCCESS) {
            record_enable_err(en_status);
            std::cerr << "[ETW] Warning: Failed to enable DxgKrnl provider (Error " << en_status << ")\n";
        } else {
            local_status.dxgkrnl_enabled = true;
            any_enabled = true;
        }
    }
    if (config_.enable_dwm_core) {
        if (!dwm_glitch_schema_.valid) {
            std::cerr << "[ETW] Warning: DWM-Core SCHEDULE_GLITCH schema validation failed on this Windows build; disabling DWM glitch ingestion.\n";
        } else {
            struct SingleEventIdFilter {
                BOOLEAN FilterIn;
                UCHAR   Reserved;
                USHORT  Count;
                USHORT  Events[1];
            } id_filter{};
            id_filter.FilterIn = TRUE;
            id_filter.Count = 1;
            id_filter.Events[0] = dwm_glitch_schema_.event_id;

            EVENT_FILTER_DESCRIPTOR filter_desc{};
            filter_desc.Ptr = reinterpret_cast<ULONGLONG>(&id_filter);
            filter_desc.Size = sizeof(id_filter);
            filter_desc.Type = EVENT_FILTER_TYPE_EVENT_ID;

            ENABLE_TRACE_PARAMETERS enable_params{};
            enable_params.Version = ENABLE_TRACE_PARAMETERS_VERSION_2;
            enable_params.FilterDescCount = 1;
            enable_params.EnableFilterDesc = &filter_desc;

            ULONG en_status = EnableTraceEx2(local_user_handle, &DWM_CORE_PROVIDER_GUID, EVENT_CONTROL_CODE_ENABLE_PROVIDER,
                                             TRACE_LEVEL_INFORMATION, ETW_KEYWORD_DWM_CORE_GLITCH, 0, 0, &enable_params);
            if (en_status != ERROR_SUCCESS) {
                en_status = EnableTraceEx2(local_user_handle, &DWM_CORE_PROVIDER_GUID, EVENT_CONTROL_CODE_ENABLE_PROVIDER,
                                           TRACE_LEVEL_INFORMATION, ETW_KEYWORD_DWM_CORE_GLITCH, 0, 0, nullptr);
            }
            if (en_status != ERROR_SUCCESS) {
                record_enable_err(en_status);
                std::cerr << "[ETW] Warning: Failed to enable DWM-Core provider (Error " << en_status << ")\n";
            } else {
                local_status.dwm_core_enabled = true;
                any_enabled = true;
            }
        }
    }
    if (config_.enable_processor_power) {
        ULONG en_status = EnableTraceEx2(local_user_handle, &KERNEL_PROCESSOR_POWER_GUID, EVENT_CONTROL_CODE_ENABLE_PROVIDER,
                                         TRACE_LEVEL_INFORMATION, ETW_KEYWORD_KERNEL_PROCESSOR_POWER, 0, 0, nullptr);
        if (en_status != ERROR_SUCCESS) {
            record_enable_err(en_status);
            std::cerr << "[ETW] Warning: Failed to enable Kernel-Processor-Power provider (Error " << en_status << ")\n";
        } else {
            local_status.processor_power_enabled = true;
            any_enabled = true;
        }
    }
    if (config_.enable_antimalware) {
        ULONG en_status = EnableTraceEx2(local_user_handle, &ANTIMALWARE_ENGINE_GUID, EVENT_CONTROL_CODE_ENABLE_PROVIDER,
                                         TRACE_LEVEL_INFORMATION, ETW_KEYWORD_ANTIMALWARE_ALL, 0, 0, nullptr);
        if (en_status != ERROR_SUCCESS) {
            record_enable_err(en_status);
            std::cerr << "[ETW] Warning: Failed to enable Antimalware-Engine provider (Error " << en_status << ")\n";
        } else {
            local_status.antimalware_enabled = true;
            any_enabled = true;
        }
    }
    if (config_.enable_d3d12) {
        ULONG en_status = EnableTraceEx2(local_user_handle, &DIRECT3D12_PROVIDER_GUID, EVENT_CONTROL_CODE_ENABLE_PROVIDER,
                                         TRACE_LEVEL_INFORMATION, ETW_KEYWORD_D3D12_DEFAULT, 0, 0, nullptr);
        if (en_status != ERROR_SUCCESS) {
            record_enable_err(en_status);
            std::cerr << "[ETW] Warning: Failed to enable Direct3D12 provider (Error " << en_status << ")\n";
        } else {
            local_status.d3d12_enabled = true;
            any_enabled = true;
        }
    }
    if (config_.enable_kernel_memory) {
        ULONG en_status = EnableTraceEx2(local_user_handle, &KERNEL_MEMORY_PROVIDER_GUID, EVENT_CONTROL_CODE_ENABLE_PROVIDER,
                                         TRACE_LEVEL_INFORMATION, ETW_KEYWORD_KERNEL_MEMORY_DEFAULT, 0, 0, nullptr);
        if (en_status != ERROR_SUCCESS) {
            record_enable_err(en_status);
            std::cerr << "[ETW] Warning: Failed to enable Microsoft-Windows-Kernel-Memory provider (Error " << en_status << ")\n";
        } else {
            local_status.kernel_memory_enabled = true;
            any_enabled = true;
        }
    }
    if (config_.enable_kernel_process_events) {
        ULONG en_status = EnableTraceEx2(local_user_handle, &KERNEL_PROCESS_PROVIDER_GUID, EVENT_CONTROL_CODE_ENABLE_PROVIDER,
                                         TRACE_LEVEL_INFORMATION, ETW_KEYWORD_KERNEL_PROCESS_DEFAULT, 0, 0, nullptr);
        if (en_status != ERROR_SUCCESS) {
            record_enable_err(en_status);
            std::cerr << "[ETW] Warning: Failed to enable Microsoft-Windows-Kernel-Process provider (Error " << en_status << ")\n";
        } else {
            local_status.kernel_process_enabled = true;
            any_enabled = true;
        }
    }
}

void EtwSessionManager::disable_user_providers_locked(TRACEHANDLE user_handle) noexcept {
    if (user_handle == 0 || user_handle == INVALID_PROCESSTRACE_HANDLE) {
        return;
    }
    const GUID* const guids[] = {
        &DXGI_PROVIDER_GUID,
        &AUDIO_PROVIDER_GUID,
        &DXGKRNL_PROVIDER_GUID,
        &DWM_CORE_PROVIDER_GUID,
        &KERNEL_PROCESSOR_POWER_GUID,
        &ANTIMALWARE_ENGINE_GUID,
        &DIRECT3D12_PROVIDER_GUID,
        &KERNEL_MEMORY_PROVIDER_GUID,
        &KERNEL_PROCESS_PROVIDER_GUID
    };
    for (const GUID* g : guids) {
        EnableTraceEx2(user_handle, g, EVENT_CONTROL_CODE_DISABLE_PROVIDER, 0, 0, 0, 0, nullptr);
    }
}

bool EtwSessionManager::enable_kernel_providers_locked(
    TRACEHANDLE kernel_handle,
    ULONG flags,
    bool enable_profile,
    bool is_legacy,
    ProviderStatus& out_status,
    ULONG& out_err
) noexcept {
    out_err = ERROR_SUCCESS;
    if (kernel_handle == 0 || kernel_handle == INVALID_PROCESSTRACE_HANDLE) {
        out_err = ERROR_INVALID_HANDLE;
        return false;
    }
    if (!is_legacy && is_win11_system_providers_supported()) {
        // Win11+: toggle individual System Providers via EnableTraceEx2.
        bool any_enabled = false;
        ULONG first_err = ERROR_SUCCESS;
        auto try_enable = [&](const etw_sys::RawGuid& raw_guid, uint64_t kw, const char* label, bool counts_as_diagnostic) {
            const GUID g = to_win_guid(raw_guid);
            const ULONG st = EnableTraceEx2(
                kernel_handle, &g, EVENT_CONTROL_CODE_ENABLE_PROVIDER,
                TRACE_LEVEL_INFORMATION, kw, 0, 0, nullptr);
            if (st == ERROR_SUCCESS) {
                if (counts_as_diagnostic) {
                    any_enabled = true;
                }
                return true;
            }
            if (first_err == ERROR_SUCCESS) first_err = st;
            std::cerr << "[ETW] Warning: Failed to enable " << label << " (Error " << st << ")\n";
            return false;
        };

        if (config_.enable_kernel_dpc) {
            out_status.kernel_dpc_enabled = try_enable(
                etw_sys::SYSTEM_INTERRUPT_PROVIDER_GUID,
                etw_sys::KW_INTERRUPT_GENERAL | etw_sys::KW_INTERRUPT_DPC,
                "SystemInterrupt", true);
        }
        if (config_.enable_kernel_disk) {
            out_status.kernel_disk_enabled = try_enable(
                etw_sys::SYSTEM_IO_PROVIDER_GUID,
                etw_sys::KW_IO_DISK | etw_sys::KW_IO_DISK_INIT,
                "SystemIo", true);
        }
        if (config_.enable_kernel_pagefault) {
            out_status.kernel_pagefault_enabled = try_enable(
                etw_sys::SYSTEM_MEMORY_PROVIDER_GUID,
                etw_sys::KW_MEMORY_HARD_FAULTS | etw_sys::KW_MEMORY_VIRTUAL_ALLOC,
                "SystemMemory", true);
        }
        if (config_.enable_kernel_cswitch || config_.enable_kernel_disk || config_.enable_kernel_pagefault) {
            if (try_enable(etw_sys::SYSTEM_PROCESS_PROVIDER_GUID,
                           etw_sys::KW_PROCESS_THREAD,
                           "SystemProcess", false)) {
                // Best-effort Thread_DCStart rundown (Toolhelp32 already seeded tid_to_pid_).
                const GUID proc_guid = to_win_guid(etw_sys::SYSTEM_PROCESS_PROVIDER_GUID);
                EnableTraceEx2(kernel_handle, &proc_guid, EVENT_CONTROL_CODE_CAPTURE_STATE,
                               TRACE_LEVEL_INFORMATION, etw_sys::KW_PROCESS_THREAD, 0, 0, nullptr);
            }
        }
        if (config_.enable_kernel_cswitch) {
            out_status.kernel_cswitch_enabled = try_enable(
                etw_sys::SYSTEM_SCHEDULER_PROVIDER_GUID,
                etw_sys::KW_SCHEDULER_CSWITCH,
                "SystemScheduler", true);
        }
        if (enable_profile) {
            try_enable(etw_sys::SYSTEM_PROFILE_PROVIDER_GUID,
                       etw_sys::KW_PROFILE_GENERAL,
                       "SystemProfile", true);
        }
        if (!any_enabled) {
            disable_kernel_providers_locked(kernel_handle, false);
        }
        out_err = first_err;
        return any_enabled;
    }

    // Win10 (< 20348) or legacy slot-0 fallback: dynamic system loggers accept the 32-byte
    // PERFINFO_GROUPMASK via TraceSetInformation, while older/legacy logger modes can reject
    // TraceSystemTraceEnableFlagsInfo with Error 87 (ERROR_INVALID_PARAMETER) and need
    // EVENT_TRACE_CONTROL_UPDATE with EnableFlags instead.
    ULONG masks[8]{};
    masks[0] = flags;
    ULONG st = TraceSetInformation(kernel_handle, TraceSystemTraceEnableFlagsInfo, masks, sizeof(masks));
    if (st == ERROR_INVALID_PARAMETER) {
        constexpr size_t PROP_SIZE = sizeof(EVENT_TRACE_PROPERTIES) + (2 * 512 * sizeof(wchar_t));
        alignas(EVENT_TRACE_PROPERTIES) uint8_t props_buf[PROP_SIZE]{};
        auto* p_props = reinterpret_cast<PEVENT_TRACE_PROPERTIES>(props_buf);
        p_props->Wnode.BufferSize = static_cast<ULONG>(PROP_SIZE);
        p_props->LoggerNameOffset = sizeof(EVENT_TRACE_PROPERTIES);
        p_props->EnableFlags = flags;
        st = ControlTraceW(kernel_handle, nullptr, p_props, EVENT_TRACE_CONTROL_UPDATE);
    }
    out_err = st;
    if (st == ERROR_SUCCESS) {
        out_status.kernel_dpc_enabled = config_.enable_kernel_dpc;
        out_status.kernel_disk_enabled = config_.enable_kernel_disk;
        out_status.kernel_cswitch_enabled = config_.enable_kernel_cswitch;
        out_status.kernel_pagefault_enabled = config_.enable_kernel_pagefault;
        return true;
    }
    return false;
}

void EtwSessionManager::disable_kernel_providers_locked(TRACEHANDLE kernel_handle, bool is_legacy) noexcept {
    if (kernel_handle == 0 || kernel_handle == INVALID_PROCESSTRACE_HANDLE) {
        return;
    }
    if (!is_legacy && is_win11_system_providers_supported()) {
        const etw_sys::RawGuid raw_guids[] = {
            etw_sys::SYSTEM_INTERRUPT_PROVIDER_GUID,
            etw_sys::SYSTEM_IO_PROVIDER_GUID,
            etw_sys::SYSTEM_MEMORY_PROVIDER_GUID,
            etw_sys::SYSTEM_PROCESS_PROVIDER_GUID,
            etw_sys::SYSTEM_SCHEDULER_PROVIDER_GUID,
            etw_sys::SYSTEM_PROFILE_PROVIDER_GUID
        };
        for (const auto& rg : raw_guids) {
            const GUID g = to_win_guid(rg);
            EnableTraceEx2(kernel_handle, &g, EVENT_CONTROL_CODE_DISABLE_PROVIDER, 0, 0, 0, 0, nullptr);
        }
        return;
    }
    ULONG zero_masks[8]{};
    ULONG st = TraceSetInformation(kernel_handle, TraceSystemTraceEnableFlagsInfo, zero_masks, sizeof(zero_masks));
    if (st == ERROR_INVALID_PARAMETER) {
        constexpr size_t PROP_SIZE = sizeof(EVENT_TRACE_PROPERTIES) + (2 * 512 * sizeof(wchar_t));
        alignas(EVENT_TRACE_PROPERTIES) uint8_t props_buf[PROP_SIZE]{};
        auto* p_props = reinterpret_cast<PEVENT_TRACE_PROPERTIES>(props_buf);
        p_props->Wnode.BufferSize = static_cast<ULONG>(PROP_SIZE);
        p_props->LoggerNameOffset = sizeof(EVENT_TRACE_PROPERTIES);
        p_props->EnableFlags = 0;
        ControlTraceW(kernel_handle, nullptr, p_props, EVENT_TRACE_CONTROL_UPDATE);
    }
}

void EtwSessionManager::ensure_schemas_validated_locked() noexcept {
    if (schemas_validated_) {
        return;
    }
    if (!validate_audio_glitch_schema(audio_glitch_schema_)) {
        audio_glitch_schema_.valid = false;
    }
    if (!validate_dwm_glitch_schema(dwm_glitch_schema_)) {
        dwm_glitch_schema_.valid = false;
    }
    schemas_validated_ = true;
}

SessionStartResult EtwSessionManager::prewarm_sessions(bool include_kernel) {
    std::lock_guard<std::mutex> lifecycle_lock(lifecycle_mutex_);
    if (capturing_.load(std::memory_order_acquire)) {
        return SessionStartResult::SUCCESS;
    }
    return prewarm_sessions_locked(include_kernel);
}

SessionStartResult EtwSessionManager::prewarm_sessions_locked(bool include_kernel) {
    uint32_t priv_err = 0;
    enable_system_profile_privilege(&priv_err);

    if (!is_supported_windows_build()) {
        std::cerr << "[ETW] Warning: Windows build is older than 19041 or unrecognized. Kernel MOF parsing may be degraded.\n";
    }

    sweep_orphaned_stuttometer_sessions();
    ensure_schemas_validated_locked();

    const size_t prop_size = sizeof(EVENT_TRACE_PROPERTIES) + 1024;
    const std::wstring user_session_name = get_user_session_name();
    const bool user_healthy = is_session_healthy_locked(user_session_handle_, user_consumer_failed_, user_consumer_thread_);
    const bool kernel_healthy = is_session_healthy_locked(kernel_session_handle_, kernel_consumer_failed_, kernel_consumer_thread_);

    // Ensure running_ is true before launching any new consumer threads.
    running_.store(true, std::memory_order_release);

    bool user_ok = user_healthy;
    if (user_healthy) {
        user_start_error_.store(0, std::memory_order_release);
    } else {
        // Tear down ONLY the unhealthy user session (never touch a healthy kernel session).
        user_stop_requested_.store(true, std::memory_order_seq_cst);
        if (stop_trace_session_handle(user_session_handle_) != ERROR_SUCCESS) {
            close_trace_consumer_handle(user_trace_handle_);
        }
        try {
            if (user_consumer_thread_.joinable()) {
                user_consumer_thread_.join();
            }
        } catch (...) {}
        close_trace_consumer_handle(user_trace_handle_);
        user_stop_requested_.store(false, std::memory_order_release);
        user_consumer_failed_.store(false, std::memory_order_release);
        user_start_error_.store(0, std::memory_order_release);

        std::vector<uint8_t> user_props_buf(prop_size, 0);
        auto* p_user_props = reinterpret_cast<PEVENT_TRACE_PROPERTIES>(user_props_buf.data());
        p_user_props->Wnode.BufferSize = static_cast<ULONG>(prop_size);
        p_user_props->Wnode.Flags = WNODE_FLAG_TRACED_GUID;
        p_user_props->Wnode.ClientContext = 1;
        p_user_props->LogFileMode = EVENT_TRACE_REAL_TIME_MODE;
        p_user_props->FlushTimer = ETW_FLUSH_TIMER_SEC;
        p_user_props->BufferSize = ETW_BUFFER_SIZE_KB;
        p_user_props->MinimumBuffers = ETW_MIN_BUFFERS;
        p_user_props->MaximumBuffers = ETW_MAX_BUFFERS;
        p_user_props->LoggerNameOffset = sizeof(EVENT_TRACE_PROPERTIES);
        ControlTraceW(0, user_session_name.c_str(), p_user_props, EVENT_TRACE_CONTROL_STOP);

        std::fill(user_props_buf.begin(), user_props_buf.end(), uint8_t{0});
        p_user_props->Wnode.BufferSize = static_cast<ULONG>(prop_size);
        p_user_props->Wnode.Flags = WNODE_FLAG_TRACED_GUID;
        p_user_props->Wnode.ClientContext = 1;
        p_user_props->LogFileMode = EVENT_TRACE_REAL_TIME_MODE;
        p_user_props->FlushTimer = ETW_FLUSH_TIMER_SEC;
        p_user_props->BufferSize = ETW_BUFFER_SIZE_KB;
        p_user_props->MinimumBuffers = ETW_MIN_BUFFERS;
        p_user_props->MaximumBuffers = ETW_MAX_BUFFERS;
        p_user_props->LoggerNameOffset = sizeof(EVENT_TRACE_PROPERTIES);

        TRACEHANDLE local_user_handle = 0;
        ULONG status = StartTraceW(&local_user_handle, user_session_name.data(), p_user_props);
        if (status == ERROR_SUCCESS) {
            user_session_handle_.store(local_user_handle, std::memory_order_release);
            user_consumer_thread_ = std::thread(&EtwSessionManager::user_trace_consumer_loop, this);
            SetThreadPriority(user_consumer_thread_.native_handle(), THREAD_PRIORITY_ABOVE_NORMAL);
            user_ok = true;
        } else {
            user_start_error_.store(status, std::memory_order_release);
            user_session_handle_.store(0, std::memory_order_release);
            std::cerr << "[ETW] Warning: Failed to pre-warm User Trace Session (" << format_etw_start_error(status) << ").\n";
        }
    }

    bool kernel_ok = kernel_healthy;
    bool kernel_deferred_win10 = false;
    if (!include_kernel) {
        if (!capturing_.load(std::memory_order_acquire) &&
            (kernel_session_handle_.load(std::memory_order_acquire) != 0 || kernel_consumer_thread_.joinable())) {
            kernel_stop_requested_.store(true, std::memory_order_seq_cst);
            if (stop_trace_session_handle(kernel_session_handle_) != ERROR_SUCCESS) {
                close_trace_consumer_handle(kernel_trace_handle_);
            }
            try {
                if (kernel_consumer_thread_.joinable()) {
                    kernel_consumer_thread_.join();
                }
            } catch (...) {}
            close_trace_consumer_handle(kernel_trace_handle_);
            kernel_session_name_.clear();
            kernel_is_legacy_fallback_ = false;
            kernel_started_on_demand_ = false;
            kernel_stop_requested_.store(false, std::memory_order_release);
            kernel_consumer_failed_.store(false, std::memory_order_release);
            kernel_start_error_.store(0, std::memory_order_release);
            kernel_ok = false;
        }
    } else if (kernel_healthy) {
        kernel_start_error_.store(0, std::memory_order_release);
    } else {
        kernel_stop_requested_.store(true, std::memory_order_seq_cst);
        if (stop_trace_session_handle(kernel_session_handle_) != ERROR_SUCCESS) {
            close_trace_consumer_handle(kernel_trace_handle_);
        }
        try {
            if (kernel_consumer_thread_.joinable()) {
                kernel_consumer_thread_.join();
            }
        } catch (...) {}
        close_trace_consumer_handle(kernel_trace_handle_);
        kernel_session_name_.clear();
        kernel_is_legacy_fallback_ = false;
        kernel_started_on_demand_ = false;
        kernel_stop_requested_.store(false, std::memory_order_release);
        kernel_consumer_failed_.store(false, std::memory_order_release);
        kernel_start_error_.store(0, std::memory_order_release);

        std::wstring target_kernel_name = get_kernel_session_name();
        std::vector<uint8_t> kernel_props_buf(prop_size, 0);
        auto* p_kernel_props = reinterpret_cast<PEVENT_TRACE_PROPERTIES>(kernel_props_buf.data());
        p_kernel_props->Wnode.BufferSize = static_cast<ULONG>(prop_size);
        p_kernel_props->LoggerNameOffset = sizeof(EVENT_TRACE_PROPERTIES);
        ControlTraceW(0, target_kernel_name.c_str(), p_kernel_props, EVENT_TRACE_CONTROL_STOP);

        std::fill(kernel_props_buf.begin(), kernel_props_buf.end(), uint8_t{0});
        p_kernel_props->Wnode.BufferSize = static_cast<ULONG>(prop_size);
        p_kernel_props->Wnode.Guid = GUID{};
        p_kernel_props->Wnode.ClientContext = 1;
        p_kernel_props->Wnode.Flags = WNODE_FLAG_TRACED_GUID;
        p_kernel_props->LogFileMode = EVENT_TRACE_REAL_TIME_MODE | EVENT_TRACE_SYSTEM_LOGGER_MODE;
        p_kernel_props->FlushTimer = ETW_FLUSH_TIMER_SEC;
        p_kernel_props->BufferSize = ETW_BUFFER_SIZE_KB;
        p_kernel_props->MinimumBuffers = ETW_MIN_BUFFERS;
        p_kernel_props->MaximumBuffers = ETW_MAX_BUFFERS;
        p_kernel_props->LoggerNameOffset = sizeof(EVENT_TRACE_PROPERTIES);
        p_kernel_props->EnableFlags = 0; // Never pre-warm providers; never pre-warm legacy slot 0 (global singleton that would block WPA/xperf/PresentMon).

        TRACEHANDLE local_kernel_handle = 0;
        ULONG status = StartTraceW(&local_kernel_handle, target_kernel_name.data(), p_kernel_props);
        if (status == ERROR_SUCCESS) {
            kernel_session_name_ = target_kernel_name;
            kernel_is_legacy_fallback_ = false;
            kernel_started_on_demand_ = false;
            kernel_session_handle_.store(local_kernel_handle, std::memory_order_release);
            kernel_consumer_thread_ = std::thread(&EtwSessionManager::kernel_trace_consumer_loop, this);
            SetThreadPriority(kernel_consumer_thread_.native_handle(), THREAD_PRIORITY_NORMAL);
            kernel_ok = true;
        } else if (!is_win11_system_providers_supported() && status == ERROR_INVALID_PARAMETER) {
            // Win10 rejects EnableFlags = 0 on dynamic system logger; defer to begin_capture().
            kernel_session_handle_.store(0, std::memory_order_release);
            kernel_deferred_win10 = true;
        } else {
            kernel_start_error_.store(status, std::memory_order_release);
            kernel_session_handle_.store(0, std::memory_order_release);
            std::cerr << "[ETW] Warning: Failed to pre-warm Kernel System Logger (" << format_etw_start_error(status) << ").\n";
        }
    }

    if (!user_ok && !kernel_ok) {
        running_.store(false, std::memory_order_release);
        return SessionStartResult::FAILED;
    }
    if (include_kernel && !kernel_ok && !kernel_deferred_win10) {
        return SessionStartResult::DEGRADED_USER_ONLY;
    }
    if (!user_ok) {
        return SessionStartResult::DEGRADED_KERNEL_ONLY;
    }
    return SessionStartResult::SUCCESS;
}

SessionStartResult EtwSessionManager::begin_capture(
    FlightRecorder& recorder,
    TriggerEngine& engine,
    const EtwSessionConfig& config
) {
    std::lock_guard<std::mutex> lifecycle_lock(lifecycle_mutex_);
    if (capturing_.load(std::memory_order_acquire)) {
        return SessionStartResult::SUCCESS;
    }

    config_ = config;
    const bool user_requested = config_.enable_dxgi || config_.enable_audio ||
                                config_.enable_dxgkrnl || config_.enable_dwm_core ||
                                config_.enable_processor_power || config_.enable_antimalware ||
                                config_.enable_d3d12 || config_.enable_kernel_memory ||
                                config_.enable_kernel_process_events;
    const bool kernel_requested = config_.enable_kernel_dpc || config_.enable_kernel_disk ||
                                  config_.enable_kernel_cswitch || config_.enable_kernel_profile ||
                                  config_.enable_kernel_pagefault;

    // 1. Ensure pre-warmed sessions are healthy (strictly per-session idempotent).
    prewarm_sessions_locked(kernel_requested);
    if (!user_requested) {
        user_start_error_.store(0, std::memory_order_release);
    }
    if (!kernel_requested) {
        kernel_start_error_.store(0, std::memory_order_release);
    }

    ULONG kernel_flags = 0;
    if (config_.enable_kernel_dpc) {
        kernel_flags |= (EVENT_TRACE_FLAG_DPC | EVENT_TRACE_FLAG_INTERRUPT);
    }
    if (config_.enable_kernel_disk) {
        kernel_flags |= (EVENT_TRACE_FLAG_DISK_IO | EVENT_TRACE_FLAG_DISK_IO_INIT);
    }
    if (config_.enable_kernel_cswitch) {
        kernel_flags |= EVENT_TRACE_FLAG_CSWITCH;
    }
    if (config_.enable_kernel_cswitch || config_.enable_kernel_disk || config_.enable_kernel_pagefault) {
        kernel_flags |= EVENT_TRACE_FLAG_THREAD;
    }
    if (config_.enable_kernel_profile) {
        kernel_flags |= EVENT_TRACE_FLAG_PROFILE;
    }
    if (config_.enable_kernel_pagefault) {
        kernel_flags |= (EVENT_TRACE_FLAG_MEMORY_HARD_FAULTS | EVENT_TRACE_FLAG_VIRTUAL_ALLOC);
    }

    // Win10 (< 20348) on-demand dynamic system logger: prewarm deferred StartTraceW because
    // EnableFlags = 0 returns ERROR_INVALID_PARAMETER on Win10.
    if (kernel_requested &&
        kernel_session_handle_.load(std::memory_order_acquire) == 0 &&
        !is_win11_system_providers_supported() &&
        kernel_start_error_.load(std::memory_order_acquire) == 0) {
        const size_t prop_size = sizeof(EVENT_TRACE_PROPERTIES) + 1024;
        std::wstring target_kernel_name = get_kernel_session_name();
        std::vector<uint8_t> kernel_props_buf(prop_size, 0);
        auto* p_kernel_props = reinterpret_cast<PEVENT_TRACE_PROPERTIES>(kernel_props_buf.data());
        p_kernel_props->Wnode.BufferSize = static_cast<ULONG>(prop_size);
        p_kernel_props->LoggerNameOffset = sizeof(EVENT_TRACE_PROPERTIES);
        ControlTraceW(0, target_kernel_name.c_str(), p_kernel_props, EVENT_TRACE_CONTROL_STOP);

        std::fill(kernel_props_buf.begin(), kernel_props_buf.end(), uint8_t{0});
        p_kernel_props->Wnode.BufferSize = static_cast<ULONG>(prop_size);
        p_kernel_props->Wnode.Guid = GUID{};
        p_kernel_props->Wnode.ClientContext = 1;
        p_kernel_props->Wnode.Flags = WNODE_FLAG_TRACED_GUID;
        p_kernel_props->LogFileMode = EVENT_TRACE_REAL_TIME_MODE | EVENT_TRACE_SYSTEM_LOGGER_MODE;
        p_kernel_props->FlushTimer = ETW_FLUSH_TIMER_SEC;
        p_kernel_props->BufferSize = ETW_BUFFER_SIZE_KB;
        p_kernel_props->MinimumBuffers = ETW_MIN_BUFFERS;
        p_kernel_props->MaximumBuffers = ETW_MAX_BUFFERS;
        p_kernel_props->LoggerNameOffset = sizeof(EVENT_TRACE_PROPERTIES);
        p_kernel_props->EnableFlags = kernel_flags;

        TRACEHANDLE local_kernel_handle = 0;
        ULONG status = StartTraceW(&local_kernel_handle, target_kernel_name.data(), p_kernel_props);
        if (status == ERROR_SUCCESS) {
            kernel_session_name_ = target_kernel_name;
            kernel_is_legacy_fallback_ = false;
            kernel_started_on_demand_ = true;
            kernel_stop_requested_.store(false, std::memory_order_release);
            kernel_consumer_failed_.store(false, std::memory_order_release);
            kernel_start_error_.store(0, std::memory_order_release);
            kernel_session_handle_.store(local_kernel_handle, std::memory_order_release);
            running_.store(true, std::memory_order_release);
            kernel_consumer_thread_ = std::thread(&EtwSessionManager::kernel_trace_consumer_loop, this);
        } else {
            kernel_start_error_.store(status, std::memory_order_release);
            if (status != ERROR_NO_SYSTEM_RESOURCES) {
                std::cerr << "[ETW] Warning: Failed to start Win10 Kernel System Logger ("
                          << format_etw_start_error(status) << ").\n";
            }
        }
    }

    // Capture-scoped legacy NT Kernel Logger slot-0 fallback when dynamic slots are exhausted.
    if (kernel_requested &&
        kernel_session_handle_.load(std::memory_order_acquire) == 0 &&
        kernel_start_error_.load(std::memory_order_acquire) == ERROR_NO_SYSTEM_RESOURCES) {
        const size_t prop_size = sizeof(EVENT_TRACE_PROPERTIES) + 1024;
        std::vector<uint8_t> kernel_props_buf(prop_size, 0);
        auto* p_kernel_props = reinterpret_cast<PEVENT_TRACE_PROPERTIES>(kernel_props_buf.data());
        p_kernel_props->Wnode.BufferSize = static_cast<ULONG>(prop_size);
        p_kernel_props->Wnode.Guid = SYSTEM_TRACE_CONTROL_GUID;
        p_kernel_props->Wnode.ClientContext = 1;
        p_kernel_props->Wnode.Flags = WNODE_FLAG_TRACED_GUID;
        p_kernel_props->LogFileMode = EVENT_TRACE_REAL_TIME_MODE;
        p_kernel_props->FlushTimer = ETW_FLUSH_TIMER_SEC;
        p_kernel_props->BufferSize = ETW_BUFFER_SIZE_KB;
        p_kernel_props->MinimumBuffers = ETW_MIN_BUFFERS;
        p_kernel_props->MaximumBuffers = ETW_MAX_BUFFERS;
        p_kernel_props->LoggerNameOffset = sizeof(EVENT_TRACE_PROPERTIES);
        p_kernel_props->EnableFlags = kernel_flags;

        TRACEHANDLE local_kernel_handle = 0;
        ULONG fb_status = StartTraceW(&local_kernel_handle, KERNEL_SESSION_NAME, p_kernel_props);
        if (fb_status == ERROR_SUCCESS) {
            std::cerr << "[ETW] Notice: Dynamic system logger slots full; fell back to capture-scoped legacy NT Kernel Logger.\n";
            kernel_session_name_ = KERNEL_SESSION_NAME;
            kernel_is_legacy_fallback_ = true;
            kernel_stop_requested_.store(false, std::memory_order_release);
            kernel_consumer_failed_.store(false, std::memory_order_release);
            kernel_start_error_.store(0, std::memory_order_release);
            kernel_session_handle_.store(local_kernel_handle, std::memory_order_release);
            running_.store(true, std::memory_order_release);
            kernel_consumer_thread_ = std::thread(&EtwSessionManager::kernel_trace_consumer_loop, this);
        } else {
            kernel_start_error_.store(
                (fb_status == ERROR_ALREADY_EXISTS) ? ERROR_NO_SYSTEM_RESOURCES : fb_status,
                std::memory_order_release);
        }
    }

    // 2. Reset all per-capture state (safe: capturing_ == false, in_flight_callbacks_ == 0).
    reset_per_capture_state_locked();
    snapshot_loss_baselines_locked();
    prime_sync_time_unlocked();
    if (NdjsonWriter* w = ndjson_writer_.load(std::memory_order_acquire)) {
        w->notify_resync();
    }
    refresh_dwm_pid();
    seed_tid_to_pid_from_snapshot_locked();

    // 3. Adjust kernel consumer thread priority for this capture profile.
    if (kernel_consumer_thread_.joinable()) {
        const int kernel_prio = config_.enable_kernel_cswitch ? THREAD_PRIORITY_BELOW_NORMAL : THREAD_PRIORITY_NORMAL;
        SetThreadPriority(kernel_consumer_thread_.native_handle(), kernel_prio);
    }

    struct CaptureStartRollbackGuard {
        EtwSessionManager* self;
        bool active{true};
        explicit CaptureStartRollbackGuard(EtwSessionManager* mgr) noexcept : self(mgr) {}
        void commit() noexcept { active = false; }
        ~CaptureStartRollbackGuard() noexcept {
            if (active && self) {
                self->end_capture_locked();
            }
        }
    } rollback(this);

    // 4. Validate schemas while capturing_ == false, then latch capture_start_qpc_ BEFORE enabling
    // providers and bind target recorder/engine.
    ensure_schemas_validated_locked();
    capture_start_qpc_.store(get_current_qpc(), std::memory_order_release);
    active_recorder_.store(&recorder, std::memory_order_release);
    active_trigger_engine_.store(&engine, std::memory_order_release);
    capturing_.store(true, std::memory_order_release);

    ProviderStatus local_status{};
    bool user_started = false;
    bool kernel_started = false;

    const TRACEHANDLE user_handle = user_session_handle_.load(std::memory_order_acquire);
    if (user_requested && user_handle != 0 && !user_consumer_failed_.load(std::memory_order_acquire)) {
        ULONG first_enable_err = ERROR_SUCCESS;
        enable_user_providers_locked(user_handle, local_status, user_started, first_enable_err);
        if (!user_started) {
            const uint32_t err_to_store = (first_enable_err != ERROR_SUCCESS)
                ? static_cast<uint32_t>(first_enable_err)
                : static_cast<uint32_t>(ERROR_NOT_FOUND);
            user_start_error_.store(err_to_store, std::memory_order_release);
        }
    }

    const TRACEHANDLE kernel_handle = kernel_session_handle_.load(std::memory_order_acquire);
    if (kernel_requested && kernel_handle != 0 && !kernel_consumer_failed_.load(std::memory_order_acquire)) {
        if (kernel_is_legacy_fallback_ || kernel_started_on_demand_) {
            kernel_started = true;
            local_status.kernel_dpc_enabled = config_.enable_kernel_dpc;
            local_status.kernel_disk_enabled = config_.enable_kernel_disk;
            local_status.kernel_cswitch_enabled = config_.enable_kernel_cswitch;
            local_status.kernel_pagefault_enabled = config_.enable_kernel_pagefault;
        } else {
            ULONG k_err = ERROR_SUCCESS;
            kernel_started = enable_kernel_providers_locked(
                kernel_handle, kernel_flags, config_.enable_kernel_profile, false, local_status, k_err);
            if (!kernel_started && k_err != ERROR_SUCCESS) {
                kernel_start_error_.store(k_err, std::memory_order_release);
            }
        }
    }

    user_providers_active_.store(user_started, std::memory_order_release);
    kernel_providers_active_.store(kernel_started, std::memory_order_release);
    provider_status_mask_.store(pack_provider_status(local_status), std::memory_order_release);

    if (!user_started && !kernel_started) {
        return SessionStartResult::FAILED;
    }

    // 5. Start active flush worker for this capture.
    flush_stop_requested_.store(false, std::memory_order_release);
    flush_worker_thread_ = std::thread(&EtwSessionManager::active_flush_worker_loop, this);
    SetThreadPriority(flush_worker_thread_.native_handle(), THREAD_PRIORITY_NORMAL);

    rollback.commit();

    if (user_requested && !user_started) {
        return SessionStartResult::DEGRADED_KERNEL_ONLY;
    }
    if (kernel_requested && !kernel_started) {
        return SessionStartResult::DEGRADED_USER_ONLY;
    }
    return SessionStartResult::SUCCESS;
}

void EtwSessionManager::end_capture() {
    std::lock_guard<std::mutex> lifecycle_lock(lifecycle_mutex_);
    end_capture_locked();
}

void EtwSessionManager::end_capture_locked() noexcept {
    // 1. Disable enabled providers on persistent sessions.
    const bool had_user = user_providers_active_.load(std::memory_order_acquire);
    const bool had_kernel = kernel_providers_active_.load(std::memory_order_acquire);
    const TRACEHANDLE user_handle = user_session_handle_.load(std::memory_order_acquire);
    const TRACEHANDLE kernel_handle = kernel_session_handle_.load(std::memory_order_acquire);

    if (had_user && user_handle != 0) {
        disable_user_providers_locked(user_handle);
    }
    if (had_kernel && kernel_handle != 0 && !kernel_is_legacy_fallback_ && !kernel_started_on_demand_) {
        disable_kernel_providers_locked(kernel_handle, false);
    }

    // 2. One final flush + brief bounded drain for trailing buffers.
    if (had_user || had_kernel) {
        constexpr size_t PROP_SIZE = sizeof(EVENT_TRACE_PROPERTIES) + (2 * 512 * sizeof(wchar_t));
        alignas(EVENT_TRACE_PROPERTIES) uint8_t props_buf[PROP_SIZE]{};
        auto* p_props = reinterpret_cast<PEVENT_TRACE_PROPERTIES>(props_buf);
        if (had_user && user_handle != 0 && !user_consumer_failed_.load(std::memory_order_acquire)) {
            std::memset(props_buf, 0, PROP_SIZE);
            p_props->Wnode.BufferSize = static_cast<ULONG>(PROP_SIZE);
            p_props->LoggerNameOffset = sizeof(EVENT_TRACE_PROPERTIES);
            ControlTraceW(user_handle, nullptr, p_props, EVENT_TRACE_CONTROL_FLUSH);
        }
        if (had_kernel && kernel_handle != 0 && !kernel_consumer_failed_.load(std::memory_order_acquire)) {
            std::memset(props_buf, 0, PROP_SIZE);
            p_props->Wnode.BufferSize = static_cast<ULONG>(PROP_SIZE);
            p_props->LoggerNameOffset = sizeof(EVENT_TRACE_PROPERTIES);
            ControlTraceW(kernel_handle, nullptr, p_props, EVENT_TRACE_CONTROL_FLUSH);
        }
        try {
            std::this_thread::sleep_for(std::chrono::milliseconds(15));
        } catch (...) {}
    }

    // 3. Stop flush worker thread (non-deadlocking even though running_ remains true).
    flush_stop_requested_.store(true, std::memory_order_release);
    {
        std::lock_guard<std::mutex> cv_lk(flush_cv_mutex_);
    }
    flush_cv_.notify_all();
    try {
        if (flush_worker_thread_.joinable()) {
            flush_worker_thread_.join();
        }
    } catch (...) {}

    // 4. Gate off callbacks & clear provider status (seq_cst Dekker barrier paired with on_event_record).
    capturing_.store(false, std::memory_order_seq_cst);
    user_providers_active_.store(false, std::memory_order_release);
    kernel_providers_active_.store(false, std::memory_order_release);
    provider_status_mask_.store(0, std::memory_order_release);
    capture_start_qpc_.store(0, std::memory_order_release);

    // 5. Spin-yield until all in-flight callbacks finish before clearing active pointers.
    uint32_t spin = 0;
    while (in_flight_callbacks_.load(std::memory_order_seq_cst) != 0) {
        if (++spin < 64) {
            cpu_pause();
        } else {
            SwitchToThread();
        }
    }

    active_recorder_.store(nullptr, std::memory_order_release);
    active_trigger_engine_.store(nullptr, std::memory_order_release);

    // 6. Never hold legacy NT Kernel Logger (slot 0, a global singleton that would block other
    // profilers like WPA/xperf/PresentMon) or Win10 on-demand kernel logger idle between captures.
    if (kernel_is_legacy_fallback_ || kernel_started_on_demand_) {
        kernel_stop_requested_.store(true, std::memory_order_seq_cst);
        if (stop_trace_session_handle(kernel_session_handle_) != ERROR_SUCCESS) {
            close_trace_consumer_handle(kernel_trace_handle_);
        }
        try {
            if (kernel_consumer_thread_.joinable()) {
                kernel_consumer_thread_.join();
            }
        } catch (...) {}
        close_trace_consumer_handle(kernel_trace_handle_);
        kernel_session_name_.clear();
        kernel_is_legacy_fallback_ = false;
        kernel_started_on_demand_ = false;
        kernel_stop_requested_.store(false, std::memory_order_release);
        kernel_consumer_failed_.store(false, std::memory_order_release);
    }

    // 7. Clear transient in-flight caches and drain hot-path warnings.
    // Preserve antimalware_paths_ until post-quiescence correlation completes (cleared by
    // clear_resolved_path_cache() or reset_per_capture_state_locked() on next capture).
    clear_transient_caches_locked();
    drain_hotpath_warnings();
}

void EtwSessionManager::shutdown_sessions() {
    std::lock_guard<std::mutex> lifecycle_lock(lifecycle_mutex_);
    shutdown_sessions_locked();
}

bool EtwSessionManager::shutdown_sessions_if_idle() noexcept {
    std::lock_guard<std::mutex> lifecycle_lock(lifecycle_mutex_);
    if (capturing_.load(std::memory_order_acquire)) {
        return false;
    }
    shutdown_sessions_locked();
    return true;
}

void EtwSessionManager::shutdown_sessions_locked() noexcept {
    end_capture_locked();

    running_.store(false, std::memory_order_seq_cst);
    user_stop_requested_.store(true, std::memory_order_seq_cst);
    kernel_stop_requested_.store(true, std::memory_order_seq_cst);

    if (stop_trace_session_handle(user_session_handle_) != ERROR_SUCCESS) {
        close_trace_consumer_handle(user_trace_handle_);
    }
    if (stop_trace_session_handle(kernel_session_handle_) != ERROR_SUCCESS) {
        close_trace_consumer_handle(kernel_trace_handle_);
    }
    try {
        if (user_consumer_thread_.joinable()) {
            user_consumer_thread_.join();
        }
    } catch (...) {}
    try {
        if (kernel_consumer_thread_.joinable()) {
            kernel_consumer_thread_.join();
        }
    } catch (...) {}

    close_trace_consumer_handle(user_trace_handle_);
    close_trace_consumer_handle(kernel_trace_handle_);
    kernel_session_name_.clear();
    kernel_is_legacy_fallback_ = false;
    kernel_started_on_demand_ = false;
    user_consumer_failed_.store(false, std::memory_order_release);
    kernel_consumer_failed_.store(false, std::memory_order_release);
    provider_status_mask_.store(0, std::memory_order_release);
}

SessionStartResult EtwSessionManager::start() {
    std::lock_guard<std::mutex> lifecycle_lock(lifecycle_mutex_);
    if (running_.load(std::memory_order_acquire)) {
        return SessionStartResult::SUCCESS;
    }

    flush_stop_requested_.store(false, std::memory_order_release);
    user_stop_requested_.store(false, std::memory_order_release);
    kernel_stop_requested_.store(false, std::memory_order_release);
    user_consumer_failed_.store(false, std::memory_order_release);
    kernel_consumer_failed_.store(false, std::memory_order_release);
    user_start_error_.store(0, std::memory_order_release);
    kernel_start_error_.store(0, std::memory_order_release);
    kernel_session_name_.clear();

    if (!is_supported_windows_build()) {
        std::cerr << "[ETW] Warning: Windows build is older than 19041 or unrecognized. Kernel MOF parsing may be degraded.\n";
    }

    sweep_orphaned_stuttometer_sessions();

    user_last_processed_qpc_.store(0, std::memory_order_release);
    kernel_last_processed_qpc_.store(0, std::memory_order_release);
    test_last_processed_qpc_.store(0, std::memory_order_release);
    for (auto& e : recent_dwm_glitches_) {
        e = {};
    }
    recent_dwm_glitch_idx_ = 0;

    prime_sync_time_unlocked();
    if (NdjsonWriter* w = ndjson_writer_.load(std::memory_order_acquire)) {
        w->notify_resync();
    }
    cached_dwm_pid_.store(resolve_process_name_to_pid("dwm.exe"), std::memory_order_relaxed);
    seed_tid_to_pid_from_snapshot_locked();

    const size_t prop_size = sizeof(EVENT_TRACE_PROPERTIES) + 1024;
    bool user_started = false;
    bool kernel_started = false;
    ProviderStatus local_status{};
    const std::wstring user_session_name = get_user_session_name();

    struct StartRollbackGuard {
        EtwSessionManager* self;
        bool active{true};

        explicit StartRollbackGuard(EtwSessionManager* mgr) noexcept : self(mgr) {}
        void commit() noexcept { active = false; }
        ~StartRollbackGuard() noexcept {
            if (!active || !self) return;
            self->running_.store(false, std::memory_order_seq_cst);
            self->flush_stop_requested_.store(true, std::memory_order_release);
            self->user_stop_requested_.store(true, std::memory_order_seq_cst);
            self->kernel_stop_requested_.store(true, std::memory_order_seq_cst);
            {
                std::lock_guard<std::mutex> cv_lk(self->flush_cv_mutex_);
            }
            self->flush_cv_.notify_all();
            try {
                if (self->flush_worker_thread_.joinable()) {
                    self->flush_worker_thread_.join();
                }
            } catch (...) {}
            if (self->stop_trace_session_handle(self->user_session_handle_) != ERROR_SUCCESS) {
                self->close_trace_consumer_handle(self->user_trace_handle_);
            }
            if (self->stop_trace_session_handle(self->kernel_session_handle_) != ERROR_SUCCESS) {
                self->close_trace_consumer_handle(self->kernel_trace_handle_);
            }
            try {
                if (self->user_consumer_thread_.joinable()) {
                    self->user_consumer_thread_.join();
                }
            } catch (...) {}
            try {
                if (self->kernel_consumer_thread_.joinable()) {
                    self->kernel_consumer_thread_.join();
                }
            } catch (...) {}
            self->close_trace_consumer_handle(self->user_trace_handle_);
            self->close_trace_consumer_handle(self->kernel_trace_handle_);
            self->kernel_session_name_.clear();
            self->provider_status_mask_.store(0, std::memory_order_release);
        }
    } rollback(this);

    // 1. Configure User-Mode Trace Session (DXGI, Audio, DxgKrnl, DWM-Core, Power, Antimalware, D3D12, Kernel-Memory, Kernel-Process)
    const bool user_requested = config_.enable_dxgi || config_.enable_audio ||
                                config_.enable_dxgkrnl || config_.enable_dwm_core ||
                                config_.enable_processor_power || config_.enable_antimalware ||
                                config_.enable_d3d12 || config_.enable_kernel_memory ||
                                config_.enable_kernel_process_events;
    if (user_requested) {
        std::vector<uint8_t> user_props_buf(prop_size, 0);
        auto p_user_props = reinterpret_cast<PEVENT_TRACE_PROPERTIES>(user_props_buf.data());
        p_user_props->Wnode.BufferSize = static_cast<ULONG>(prop_size);
        p_user_props->Wnode.Flags = WNODE_FLAG_TRACED_GUID;
        p_user_props->Wnode.ClientContext = 1; // QPC Clock
        p_user_props->LogFileMode = EVENT_TRACE_REAL_TIME_MODE;
        p_user_props->FlushTimer = ETW_FLUSH_TIMER_SEC;
        p_user_props->BufferSize = ETW_BUFFER_SIZE_KB;
        p_user_props->MinimumBuffers = ETW_MIN_BUFFERS;
        p_user_props->MaximumBuffers = ETW_MAX_BUFFERS;
        p_user_props->LoggerNameOffset = sizeof(EVENT_TRACE_PROPERTIES);

        ControlTraceW(0, user_session_name.c_str(), p_user_props, EVENT_TRACE_CONTROL_STOP);

        // Re-initialize buffer cleanly before StartTraceW
        std::fill(user_props_buf.begin(), user_props_buf.end(), uint8_t{0});
        p_user_props->Wnode.BufferSize = static_cast<ULONG>(prop_size);
        p_user_props->Wnode.Flags = WNODE_FLAG_TRACED_GUID;
        p_user_props->Wnode.ClientContext = 1;
        p_user_props->LogFileMode = EVENT_TRACE_REAL_TIME_MODE;
        p_user_props->FlushTimer = ETW_FLUSH_TIMER_SEC;
        p_user_props->BufferSize = ETW_BUFFER_SIZE_KB;
        p_user_props->MinimumBuffers = ETW_MIN_BUFFERS;
        p_user_props->MaximumBuffers = ETW_MAX_BUFFERS;
        p_user_props->LoggerNameOffset = sizeof(EVENT_TRACE_PROPERTIES);

        TRACEHANDLE local_user_handle = 0;
        ULONG status = StartTraceW(&local_user_handle, user_session_name.data(), p_user_props);
        if (status != ERROR_SUCCESS) {
            user_start_error_.store(status, std::memory_order_release);
            std::cerr << "[ETW] Warning: Failed to start User Trace Session (" << format_etw_start_error(status) << ").\n";
            user_session_handle_.store(0, std::memory_order_release);
        } else {
            user_session_handle_.store(local_user_handle, std::memory_order_release);
            bool any_user_provider_enabled = false;
            ULONG first_enable_err = ERROR_SUCCESS;
            auto record_enable_err = [&first_enable_err](ULONG err) noexcept {
                if (first_enable_err == ERROR_SUCCESS && err != ERROR_SUCCESS) {
                    first_enable_err = err;
                }
            };
            if (config_.enable_dxgi) {
                ULONG en_status = EnableTraceEx2(local_user_handle, &DXGI_PROVIDER_GUID, EVENT_CONTROL_CODE_ENABLE_PROVIDER,
                                                 TRACE_LEVEL_VERBOSE, ETW_KEYWORD_DXGI_DEFAULT, 0, 0, nullptr);
                if (en_status != ERROR_SUCCESS) {
                    record_enable_err(en_status);
                    std::cerr << "[ETW] Warning: Failed to enable DXGI provider (Error " << en_status << ")\n";
                } else {
                    local_status.dxgi_enabled = true;
                    any_user_provider_enabled = true;
                }
            }
            if (config_.enable_audio) {
                if (!validate_audio_glitch_schema(audio_glitch_schema_)) {
                    audio_glitch_schema_.valid = false;
                    std::cerr << "[ETW] Warning: Microsoft-Windows-Audio GlitchDetection schema validation failed on this Windows build; disabling audio glitch ingestion.\n";
                } else {
                    // Strict Event ID filter covering GlitchDetection events 26-49 (24 entries <= MAX_EVENT_FILTER_EVENT_ID_COUNT).
                    struct AudioGlitchEventIdFilter {
                        BOOLEAN FilterIn;
                        UCHAR   Reserved;
                        USHORT  Count;
                        USHORT  Events[audio_layout::glitch_detection::EVENT_ID_COUNT];
                    } id_filter{};
                    id_filter.FilterIn = TRUE;
                    id_filter.Count = audio_layout::glitch_detection::EVENT_ID_COUNT;
                    for (USHORT i = 0; i < audio_layout::glitch_detection::EVENT_ID_COUNT; ++i) {
                        id_filter.Events[i] = static_cast<USHORT>(audio_layout::glitch_detection::EVENT_ID_MIN + i);
                    }

                    EVENT_FILTER_DESCRIPTOR filter_desc{};
                    filter_desc.Ptr = reinterpret_cast<ULONGLONG>(&id_filter);
                    filter_desc.Size = sizeof(id_filter);
                    filter_desc.Type = EVENT_FILTER_TYPE_EVENT_ID;

                    ENABLE_TRACE_PARAMETERS enable_params{};
                    enable_params.Version = ENABLE_TRACE_PARAMETERS_VERSION_2;
                    enable_params.FilterDescCount = 1;
                    enable_params.EnableFilterDesc = &filter_desc;

                    ULONG en_status = EnableTraceEx2(local_user_handle, &AUDIO_PROVIDER_GUID, EVENT_CONTROL_CODE_ENABLE_PROVIDER,
                                                     TRACE_LEVEL_VERBOSE, audio_glitch_schema_.keyword, 0, 0, &enable_params);
                    if (en_status != ERROR_SUCCESS) {
                        // Graceful fallback if OS rejects the Event ID filter descriptor.
                        en_status = EnableTraceEx2(local_user_handle, &AUDIO_PROVIDER_GUID, EVENT_CONTROL_CODE_ENABLE_PROVIDER,
                                                   TRACE_LEVEL_VERBOSE, audio_glitch_schema_.keyword, 0, 0, nullptr);
                    }
                    if (en_status != ERROR_SUCCESS) {
                        record_enable_err(en_status);
                        std::cerr << "[ETW] Warning: Failed to enable Audio provider (Error " << en_status << ")\n";
                    } else {
                        local_status.audio_enabled = true;
                        any_user_provider_enabled = true;
                    }
                }
            }
            if (config_.enable_dxgkrnl) {
                ULONG en_status = EnableTraceEx2(local_user_handle, &DXGKRNL_PROVIDER_GUID, EVENT_CONTROL_CODE_ENABLE_PROVIDER,
                                                 TRACE_LEVEL_INFORMATION, ETW_KEYWORD_DXGKRNL_DEFAULT, 0, 0, nullptr);
                if (en_status != ERROR_SUCCESS) {
                    record_enable_err(en_status);
                    std::cerr << "[ETW] Warning: Failed to enable DxgKrnl provider (Error " << en_status << ")\n";
                } else {
                    local_status.dxgkrnl_enabled = true;
                    any_user_provider_enabled = true;
                }
            }
            if (config_.enable_dwm_core) {
                if (!validate_dwm_glitch_schema(dwm_glitch_schema_)) {
                    dwm_glitch_schema_.valid = false;
                    std::cerr << "[ETW] Warning: DWM-Core SCHEDULE_GLITCH schema validation failed on this Windows build; disabling DWM glitch ingestion.\n";
                } else {
                    // Strict keyword + Event ID filtering for SCHEDULE_GLITCH (Task 17, Id 24, Kw 0x4).
                    struct SingleEventIdFilter {
                        BOOLEAN FilterIn;
                        UCHAR   Reserved;
                        USHORT  Count;
                        USHORT  Events[1];
                    } id_filter{};
                    id_filter.FilterIn = TRUE;
                    id_filter.Count = 1;
                    id_filter.Events[0] = dwm_glitch_schema_.event_id;

                    EVENT_FILTER_DESCRIPTOR filter_desc{};
                    filter_desc.Ptr = reinterpret_cast<ULONGLONG>(&id_filter);
                    filter_desc.Size = sizeof(id_filter);
                    filter_desc.Type = EVENT_FILTER_TYPE_EVENT_ID;

                    ENABLE_TRACE_PARAMETERS enable_params{};
                    enable_params.Version = ENABLE_TRACE_PARAMETERS_VERSION_2;
                    enable_params.FilterDescCount = 1;
                    enable_params.EnableFilterDesc = &filter_desc;

                    ULONG en_status = EnableTraceEx2(local_user_handle, &DWM_CORE_PROVIDER_GUID, EVENT_CONTROL_CODE_ENABLE_PROVIDER,
                                                     TRACE_LEVEL_INFORMATION, ETW_KEYWORD_DWM_CORE_GLITCH, 0, 0, &enable_params);
                    if (en_status != ERROR_SUCCESS) {
                        // Graceful fallback if OS rejects the Event ID filter descriptor.
                        en_status = EnableTraceEx2(local_user_handle, &DWM_CORE_PROVIDER_GUID, EVENT_CONTROL_CODE_ENABLE_PROVIDER,
                                                   TRACE_LEVEL_INFORMATION, ETW_KEYWORD_DWM_CORE_GLITCH, 0, 0, nullptr);
                    }
                    if (en_status != ERROR_SUCCESS) {
                        record_enable_err(en_status);
                        std::cerr << "[ETW] Warning: Failed to enable DWM-Core provider (Error " << en_status << ")\n";
                    } else {
                        local_status.dwm_core_enabled = true;
                        any_user_provider_enabled = true;
                    }
                }
            }
            if (config_.enable_processor_power) {
                ULONG en_status = EnableTraceEx2(local_user_handle, &KERNEL_PROCESSOR_POWER_GUID, EVENT_CONTROL_CODE_ENABLE_PROVIDER,
                                                 TRACE_LEVEL_INFORMATION, ETW_KEYWORD_KERNEL_PROCESSOR_POWER, 0, 0, nullptr);
                if (en_status != ERROR_SUCCESS) {
                    record_enable_err(en_status);
                    std::cerr << "[ETW] Warning: Failed to enable Kernel-Processor-Power provider (Error " << en_status << ")\n";
                } else {
                    local_status.processor_power_enabled = true;
                    any_user_provider_enabled = true;
                }
            }
            if (config_.enable_antimalware) {
                ULONG en_status = EnableTraceEx2(local_user_handle, &ANTIMALWARE_ENGINE_GUID, EVENT_CONTROL_CODE_ENABLE_PROVIDER,
                                                 TRACE_LEVEL_INFORMATION, ETW_KEYWORD_ANTIMALWARE_ALL, 0, 0, nullptr);
                if (en_status != ERROR_SUCCESS) {
                    record_enable_err(en_status);
                    std::cerr << "[ETW] Warning: Failed to enable Antimalware-Engine provider (Error " << en_status << ")\n";
                } else {
                    local_status.antimalware_enabled = true;
                    any_user_provider_enabled = true;
                }
            }
            if (config_.enable_d3d12) {
                ULONG en_status = EnableTraceEx2(local_user_handle, &DIRECT3D12_PROVIDER_GUID, EVENT_CONTROL_CODE_ENABLE_PROVIDER,
                                                 TRACE_LEVEL_INFORMATION, ETW_KEYWORD_D3D12_DEFAULT, 0, 0, nullptr);
                if (en_status != ERROR_SUCCESS) {
                    record_enable_err(en_status);
                    std::cerr << "[ETW] Warning: Failed to enable Direct3D12 provider (Error " << en_status << ")\n";
                } else {
                    local_status.d3d12_enabled = true;
                    any_user_provider_enabled = true;
                }
            }
            if (config_.enable_kernel_memory) {
                ULONG en_status = EnableTraceEx2(local_user_handle, &KERNEL_MEMORY_PROVIDER_GUID, EVENT_CONTROL_CODE_ENABLE_PROVIDER,
                                                 TRACE_LEVEL_INFORMATION, ETW_KEYWORD_KERNEL_MEMORY_DEFAULT, 0, 0, nullptr);
                if (en_status != ERROR_SUCCESS) {
                    record_enable_err(en_status);
                    std::cerr << "[ETW] Warning: Failed to enable Microsoft-Windows-Kernel-Memory provider (Error " << en_status << ")\n";
                } else {
                    local_status.kernel_memory_enabled = true;
                    any_user_provider_enabled = true;
                }
            }
            if (config_.enable_kernel_process_events) {
                ULONG en_status = EnableTraceEx2(local_user_handle, &KERNEL_PROCESS_PROVIDER_GUID, EVENT_CONTROL_CODE_ENABLE_PROVIDER,
                                                 TRACE_LEVEL_INFORMATION, ETW_KEYWORD_KERNEL_PROCESS_DEFAULT, 0, 0, nullptr);
                if (en_status != ERROR_SUCCESS) {
                    record_enable_err(en_status);
                    std::cerr << "[ETW] Warning: Failed to enable Microsoft-Windows-Kernel-Process provider (Error " << en_status << ")\n";
                } else {
                    local_status.kernel_process_enabled = true;
                    any_user_provider_enabled = true;
                }
            }

            if (any_user_provider_enabled) {
                user_started = true;
            } else {
                const uint32_t err_to_store = (first_enable_err != ERROR_SUCCESS)
                    ? static_cast<uint32_t>(first_enable_err)
                    : static_cast<uint32_t>(ERROR_NOT_FOUND);
                user_start_error_.store(err_to_store, std::memory_order_release);
                std::cerr << "[ETW] Warning: User session started but no requested providers could be enabled ("
                          << format_etw_start_error(err_to_store) << ").\n";
                stop_trace_session_handle(user_session_handle_);
                user_started = false;
            }
        }
    }

    // 2. Configure Kernel Trace Session (DPC, ISR, Disk, CSwitch, PageFault, VirtualAlloc, Profile)
    const bool kernel_requested = config_.enable_kernel_dpc || config_.enable_kernel_disk || 
                                  config_.enable_kernel_cswitch || config_.enable_kernel_profile ||
                                  config_.enable_kernel_pagefault;
    if (kernel_requested) {
        std::vector<uint8_t> kernel_props_buf(prop_size, 0);
        auto p_kernel_props = reinterpret_cast<PEVENT_TRACE_PROPERTIES>(kernel_props_buf.data());

        ULONG flags = 0;
        if (config_.enable_kernel_dpc) {
            flags |= (EVENT_TRACE_FLAG_DPC | EVENT_TRACE_FLAG_INTERRUPT);
        }
        if (config_.enable_kernel_disk) {
            flags |= (EVENT_TRACE_FLAG_DISK_IO | EVENT_TRACE_FLAG_DISK_IO_INIT);
        }
        if (config_.enable_kernel_cswitch) {
            flags |= EVENT_TRACE_FLAG_CSWITCH;
        }
        if (config_.enable_kernel_cswitch || config_.enable_kernel_disk || config_.enable_kernel_pagefault) {
            flags |= EVENT_TRACE_FLAG_THREAD;
        }
        if (config_.enable_kernel_profile) {
            flags |= EVENT_TRACE_FLAG_PROFILE;
        }
        if (config_.enable_kernel_pagefault) {
            flags |= (EVENT_TRACE_FLAG_MEMORY_HARD_FAULTS | EVENT_TRACE_FLAG_VIRTUAL_ALLOC);
        }

        // Preferred path: dedicated named System Logger session (Windows 8+/10/11).
        // Avoids colliding with another tool holding the legacy singleton NT Kernel Logger.
        std::wstring target_kernel_name = get_kernel_session_name();

        // Clear any leftover session with our exact PID name before StartTraceW.
        p_kernel_props->Wnode.BufferSize = static_cast<ULONG>(prop_size);
        p_kernel_props->LoggerNameOffset = sizeof(EVENT_TRACE_PROPERTIES);
        ControlTraceW(0, target_kernel_name.c_str(), p_kernel_props, EVENT_TRACE_CONTROL_STOP);

        std::fill(kernel_props_buf.begin(), kernel_props_buf.end(), uint8_t{0});
        p_kernel_props->Wnode.BufferSize = static_cast<ULONG>(prop_size);
        p_kernel_props->Wnode.Guid = GUID{}; // Auto-generated GUID; never SYSTEM_TRACE_CONTROL_GUID for named loggers
        p_kernel_props->Wnode.ClientContext = 1; // QPC Clock
        p_kernel_props->Wnode.Flags = WNODE_FLAG_TRACED_GUID;
        p_kernel_props->LogFileMode = EVENT_TRACE_REAL_TIME_MODE | EVENT_TRACE_SYSTEM_LOGGER_MODE;
        p_kernel_props->FlushTimer = ETW_FLUSH_TIMER_SEC;
        p_kernel_props->BufferSize = ETW_BUFFER_SIZE_KB;
        p_kernel_props->MinimumBuffers = ETW_MIN_BUFFERS;
        p_kernel_props->MaximumBuffers = ETW_MAX_BUFFERS;
        p_kernel_props->LoggerNameOffset = sizeof(EVENT_TRACE_PROPERTIES);
        p_kernel_props->EnableFlags = flags;

        TRACEHANDLE local_kernel_handle = 0;
        ULONG status = StartTraceW(&local_kernel_handle, target_kernel_name.data(), p_kernel_props);
        if (status == ERROR_SUCCESS) {
            kernel_session_name_ = target_kernel_name;
            kernel_session_handle_.store(local_kernel_handle, std::memory_order_release);
            kernel_started = true;
            local_status.kernel_dpc_enabled = config_.enable_kernel_dpc;
            local_status.kernel_disk_enabled = config_.enable_kernel_disk;
            local_status.kernel_cswitch_enabled = config_.enable_kernel_cswitch;
            local_status.kernel_pagefault_enabled = config_.enable_kernel_pagefault;
        } else if (status == ERROR_NO_SYSTEM_RESOURCES) {
            // Dynamic system logger slots are full; try legacy singleton slot 0 once.
            std::fill(kernel_props_buf.begin(), kernel_props_buf.end(), uint8_t{0});
            p_kernel_props->Wnode.BufferSize = static_cast<ULONG>(prop_size);
            p_kernel_props->Wnode.Guid = SYSTEM_TRACE_CONTROL_GUID;
            p_kernel_props->Wnode.ClientContext = 1;
            p_kernel_props->Wnode.Flags = WNODE_FLAG_TRACED_GUID;
            p_kernel_props->LogFileMode = EVENT_TRACE_REAL_TIME_MODE;
            p_kernel_props->FlushTimer = ETW_FLUSH_TIMER_SEC;
            p_kernel_props->BufferSize = ETW_BUFFER_SIZE_KB;
            p_kernel_props->MinimumBuffers = ETW_MIN_BUFFERS;
            p_kernel_props->MaximumBuffers = ETW_MAX_BUFFERS;
            p_kernel_props->LoggerNameOffset = sizeof(EVENT_TRACE_PROPERTIES);
            p_kernel_props->EnableFlags = flags;

            local_kernel_handle = 0;
            ULONG fb_status = StartTraceW(&local_kernel_handle, KERNEL_SESSION_NAME, p_kernel_props);
            if (fb_status == ERROR_SUCCESS) {
                std::cerr << "[ETW] Notice: Dynamic system logger slots full; fell back to legacy NT Kernel Logger.\n";
                kernel_session_name_ = KERNEL_SESSION_NAME;
                kernel_session_handle_.store(local_kernel_handle, std::memory_order_release);
                kernel_started = true;
                local_status.kernel_dpc_enabled = config_.enable_kernel_dpc;
                local_status.kernel_disk_enabled = config_.enable_kernel_disk;
                local_status.kernel_cswitch_enabled = config_.enable_kernel_cswitch;
                local_status.kernel_pagefault_enabled = config_.enable_kernel_pagefault;
            } else {
                kernel_start_error_.store(
                    (fb_status == ERROR_ALREADY_EXISTS) ? ERROR_NO_SYSTEM_RESOURCES : fb_status,
                    std::memory_order_release
                );
                std::cerr << "[ETW] Warning: Failed to start Kernel System Logger ("
                          << format_etw_start_error(status)
                          << ") and fallback NT Kernel Logger ("
                          << format_etw_start_error(fb_status) << ").\n";
                kernel_session_handle_.store(0, std::memory_order_release);
            }
        } else {
            kernel_start_error_.store(status, std::memory_order_release);
            std::cerr << "[ETW] Warning: Failed to start Kernel System Logger ("
                      << format_etw_start_error(status) << ").\n";
            kernel_session_handle_.store(0, std::memory_order_release);
        }
    }

    // Publish provider status atomically
    user_providers_active_.store(user_started, std::memory_order_release);
    kernel_providers_active_.store(kernel_started, std::memory_order_release);
    provider_status_mask_.store(pack_provider_status(local_status), std::memory_order_release);

    if (!user_started && !kernel_started) {
        rollback.commit();
        return SessionStartResult::FAILED;
    }

    user_events_lost_base_.store(0, std::memory_order_release);
    kernel_events_lost_base_.store(0, std::memory_order_release);
    user_buffers_lost_base_.store(0, std::memory_order_release);
    kernel_buffers_lost_base_.store(0, std::memory_order_release);
    user_events_lost_.store(0, std::memory_order_release);
    kernel_events_lost_.store(0, std::memory_order_release);
    user_buffers_lost_.store(0, std::memory_order_release);
    kernel_buffers_lost_.store(0, std::memory_order_release);
    capture_start_qpc_.store(0, std::memory_order_release);
    active_recorder_.store(default_recorder_, std::memory_order_release);
    active_trigger_engine_.store(default_engine_, std::memory_order_release);
    capturing_.store(true, std::memory_order_release);
    running_.store(true, std::memory_order_release);

    flush_worker_thread_ = std::thread(&EtwSessionManager::active_flush_worker_loop, this);
    SetThreadPriority(flush_worker_thread_.native_handle(), THREAD_PRIORITY_NORMAL);

    if (user_session_handle_.load(std::memory_order_acquire)) {
        user_consumer_thread_ = std::thread(&EtwSessionManager::user_trace_consumer_loop, this);
        SetThreadPriority(user_consumer_thread_.native_handle(), THREAD_PRIORITY_ABOVE_NORMAL);
    }
    if (kernel_session_handle_.load(std::memory_order_acquire)) {
        kernel_consumer_thread_ = std::thread(&EtwSessionManager::kernel_trace_consumer_loop, this);
        const int kernel_prio = config_.enable_kernel_cswitch ? THREAD_PRIORITY_BELOW_NORMAL : THREAD_PRIORITY_NORMAL;
        SetThreadPriority(kernel_consumer_thread_.native_handle(), kernel_prio);
    }

    rollback.commit();

    if (user_requested && !user_started) {
        return SessionStartResult::DEGRADED_KERNEL_ONLY;
    }
    if (kernel_requested && !kernel_started) {
        return SessionStartResult::DEGRADED_USER_ONLY;
    }

    return SessionStartResult::SUCCESS;
}

ULONG EtwSessionManager::stop_trace_session_handle(std::atomic<TRACEHANDLE>& sess_atomic) noexcept {
    TRACEHANDLE sess = sess_atomic.exchange(0, std::memory_order_acq_rel);
    if (sess != 0 && sess != INVALID_PROCESSTRACE_HANDLE) {
        constexpr size_t PROP_SIZE = sizeof(EVENT_TRACE_PROPERTIES) + (2 * 512 * sizeof(wchar_t));
        alignas(EVENT_TRACE_PROPERTIES) uint8_t props_buf[PROP_SIZE]{};
        auto p_props = reinterpret_cast<PEVENT_TRACE_PROPERTIES>(props_buf);
        p_props->Wnode.BufferSize = static_cast<ULONG>(PROP_SIZE);
        p_props->LoggerNameOffset = sizeof(EVENT_TRACE_PROPERTIES);
        return ControlTraceW(sess, nullptr, p_props, EVENT_TRACE_CONTROL_STOP);
    }
    return ERROR_WMI_INSTANCE_NOT_FOUND;
}

void EtwSessionManager::close_trace_consumer_handle(std::atomic<TRACEHANDLE>& trace_atomic) noexcept {
    TRACEHANDLE trace = trace_atomic.exchange(INVALID_PROCESSTRACE_HANDLE, std::memory_order_seq_cst);
    if (trace != 0 && trace != INVALID_PROCESSTRACE_HANDLE) {
        CloseTrace(trace);
    }
}

void EtwSessionManager::stop_user_session() noexcept {
    user_stop_requested_.store(true, std::memory_order_seq_cst);
    stop_trace_session_handle(user_session_handle_);
    close_trace_consumer_handle(user_trace_handle_);
}

void EtwSessionManager::stop_kernel_session() noexcept {
    kernel_stop_requested_.store(true, std::memory_order_seq_cst);
    stop_trace_session_handle(kernel_session_handle_);
    close_trace_consumer_handle(kernel_trace_handle_);
}

void EtwSessionManager::stop() {
    std::lock_guard<std::mutex> lifecycle_lock(lifecycle_mutex_);

    running_.store(false, std::memory_order_seq_cst);
    capturing_.store(false, std::memory_order_seq_cst);
    user_providers_active_.store(false, std::memory_order_release);
    kernel_providers_active_.store(false, std::memory_order_release);
    capture_start_qpc_.store(0, std::memory_order_release);
    flush_stop_requested_.store(true, std::memory_order_release);
    user_stop_requested_.store(true, std::memory_order_seq_cst);
    kernel_stop_requested_.store(true, std::memory_order_seq_cst);
    {
        std::lock_guard<std::mutex> cv_lk(flush_cv_mutex_);
    }
    flush_cv_.notify_all();

    // 1. Join flush worker thread FIRST (guarantees no concurrent flushes remain in-flight while stopping sessions)
    try {
        if (flush_worker_thread_.joinable()) {
            flush_worker_thread_.join();
        }
    } catch (...) {}

    // 2. Stop ETW trace sessions first so ProcessTrace drains and exits cleanly.
    // If ControlTraceW(STOP) fails (e.g. session already stopped externally), close the
    // consumer handle immediately so ProcessTrace cannot deadlock waiting on an idle session.
    if (stop_trace_session_handle(user_session_handle_) != ERROR_SUCCESS) {
        close_trace_consumer_handle(user_trace_handle_);
    }
    if (stop_trace_session_handle(kernel_session_handle_) != ERROR_SUCCESS) {
        close_trace_consumer_handle(kernel_trace_handle_);
    }

    // 3. Unconditionally join consumer worker threads regardless of prior running_ state
    try {
        if (user_consumer_thread_.joinable()) {
            user_consumer_thread_.join();
        }
    } catch (...) {}
    try {
        if (kernel_consumer_thread_.joinable()) {
            kernel_consumer_thread_.join();
        }
    } catch (...) {}

    // 4. Wait for any in-flight callbacks to drain (defensive against synthetic direct calls).
    uint32_t spin = 0;
    while (in_flight_callbacks_.load(std::memory_order_seq_cst) != 0) {
        if (++spin < 64) {
            cpu_pause();
        } else {
            SwitchToThread();
        }
    }

    // 5. Close remaining trace consumer handles strictly after ProcessTrace has returned
    close_trace_consumer_handle(user_trace_handle_);
    close_trace_consumer_handle(kernel_trace_handle_);
    kernel_session_name_.clear();
    kernel_is_legacy_fallback_ = false;
    kernel_started_on_demand_ = false;
    provider_status_mask_.store(0, std::memory_order_release);

    // 6. Final drain of hot-path warning latches after both consumer threads have joined
    drain_hotpath_warnings();
}

void EtwSessionManager::drain_hotpath_warnings() {
    if (dxgi_layout_drift_pending_.exchange(false, std::memory_order_acq_rel)) {
        const uint16_t ev_id = dxgi_layout_drift_event_id_.load(std::memory_order_relaxed);
        const uint32_t raw_sync = dxgi_layout_drift_raw_sync_.load(std::memory_order_relaxed);
        std::cerr << "[ETW] Warning: DXGI event " << ev_id
                  << " SyncInterval decoded as " << raw_sync
                  << " (expected 0-4). Suspected layout drift; using sentinel.\n";
    }
    if (dxgi_short_payload_pending_.exchange(false, std::memory_order_acq_rel)) {
        const uint16_t ev_id = dxgi_short_payload_event_id_.load(std::memory_order_relaxed);
        const uint16_t len = dxgi_short_payload_len_.load(std::memory_order_relaxed);
        std::cerr << "[ETW] Warning: DXGI event " << ev_id
                  << " UserDataLength=" << len
                  << " (< 12/16). Using sentinel for sync_interval/present_flags.\n";
    }
    if (dxgkrnl_offset_drift_pending_.exchange(false, std::memory_order_acq_rel)) {
        const uint32_t vidpn = dxgkrnl_offset_drift_vidpn_.load(std::memory_order_relaxed);
        std::cerr << "[ETW] Warning: DxgKrnl MMIOFlip VidPnSourceId decoded as "
                  << vidpn << " (expected 0-64). Suspected offset drift in dxgkrnl_layout.hpp on this Windows build.\n";
    }
    if (filetime_fallback_pending_.exchange(false, std::memory_order_acq_rel)) {
        std::cerr << "[ETW] Warning: EventHeader.TimeStamp arrived in FILETIME domain despite RAW_TIMESTAMP; normalizing to QPC at ingestion.\n";
    }
    if (process_start_layout_drift_pending_.exchange(false, std::memory_order_acq_rel)) {
        const uint8_t ver = process_start_layout_drift_version_.load(std::memory_order_relaxed);
        const uint16_t len = process_start_layout_drift_len_.load(std::memory_order_relaxed);
        std::cerr << "[ETW] Warning: Kernel-Process ProcessStart (Event 1, v"
                  << static_cast<uint32_t>(ver) << ", UserDataLength=" << len
                  << ") ImageName failed layout sanity checks. Suspected Windows manifest drift.\n";
    }
    if (dwm_layout_drift_pending_.exchange(false, std::memory_order_acq_rel)) {
        const uint16_t ev_id = dwm_layout_drift_event_id_.load(std::memory_order_relaxed);
        const uint8_t ver = dwm_layout_drift_version_.load(std::memory_order_relaxed);
        const uint16_t len = dwm_layout_drift_len_.load(std::memory_order_relaxed);
        std::cerr << "[ETW] Warning: DWM-Core event " << ev_id << " (v"
                  << static_cast<uint32_t>(ver) << ", UserDataLength=" << len
                  << ") failed SCHEDULE_GLITCH schema/plausibility checks. Event ignored (fail-closed).\n";
    }
}

namespace detail {

bool parse_audio_glitch_manifest_info(
    const uint8_t* buf, size_t buf_size, AudioGlitchSchema& out_schema
) noexcept {
    if (!buf || buf_size < sizeof(TRACE_EVENT_INFO)) {
        return false;
    }
    const auto* tei = reinterpret_cast<const TRACE_EVENT_INFO*>(buf);
    if (tei->EventDescriptor.Task != audio_layout::glitch_detection::TASK_ID ||
        tei->EventDescriptor.Keyword == 0) {
        return false;
    }
    out_schema.valid   = true;
    out_schema.task    = tei->EventDescriptor.Task;
    out_schema.keyword = tei->EventDescriptor.Keyword;
    return true;
}

bool parse_dwm_glitch_manifest_info(
    const uint8_t* buf, size_t buf_size, DwmGlitchSchema& out_schema
) noexcept {
    if (!buf || buf_size < sizeof(TRACE_EVENT_INFO)) {
        return false;
    }
    const auto* tei = reinterpret_cast<const TRACE_EVENT_INFO*>(buf);
    if ((tei->EventDescriptor.Keyword & dwm_layout::schedule_glitch::KEYWORD) == 0) {
        return false;
    }

    constexpr size_t props_offset = offsetof(TRACE_EVENT_INFO, EventPropertyInfoArray);
    if (props_offset > buf_size) {
        return false;
    }
    const size_t avail_prop_bytes = buf_size - props_offset;
    if (static_cast<size_t>(tei->TopLevelPropertyCount) >
        avail_prop_bytes / sizeof(EVENT_PROPERTY_INFO)) {
        return false;
    }

    auto fixed_intype_size = [](USHORT in_type) noexcept -> uint16_t {
        switch (in_type) {
            case TDH_INTYPE_INT8:
            case TDH_INTYPE_UINT8:      return 1;
            case TDH_INTYPE_INT16:
            case TDH_INTYPE_UINT16:     return 2;
            case TDH_INTYPE_INT32:
            case TDH_INTYPE_UINT32:
            case TDH_INTYPE_FLOAT:
            case TDH_INTYPE_BOOLEAN:
            case TDH_INTYPE_HEXINT32:   return 4;
            case TDH_INTYPE_INT64:
            case TDH_INTYPE_UINT64:
            case TDH_INTYPE_DOUBLE:
            case TDH_INTYPE_POINTER:
            case TDH_INTYPE_FILETIME:
            case TDH_INTYPE_HEXINT64:   return 8;
            case TDH_INTYPE_GUID:
            case TDH_INTYPE_SYSTEMTIME: return 16;
            default:                    return 0;
        }
    };

    bool found_induced = false;
    bool found_tglitch = false;
    bool found_qpc_freq = false;
    bool found_qpc_period = false;
    uint16_t off_induced = 0;
    uint16_t off_tglitch = 0;
    uint16_t off_qpc_freq = 0;
    uint16_t off_qpc_period = 0;
    uint32_t running_off = 0;

    for (ULONG i = 0; i < tei->TopLevelPropertyCount; ++i) {
        const EVENT_PROPERTY_INFO& pi = tei->EventPropertyInfoArray[i];
        if ((pi.Flags & PropertyStruct) != 0 ||
            (pi.Flags & PropertyParamCount) != 0 ||
            (pi.Flags & PropertyParamLength) != 0) {
            // Stop walking once we reach the trailing variable struct array (e.g. rgcDXRefresh).
            break;
        }
        const USHORT in_type = pi.nonStructType.InType;
        const uint16_t elem_size = fixed_intype_size(in_type);
        if (elem_size == 0 || pi.count != 1) {
            break;
        }
        if (pi.NameOffset > 0 &&
            pi.NameOffset < buf_size &&
            (pi.NameOffset % alignof(wchar_t)) == 0) {
            const wchar_t* prop_name_ptr = reinterpret_cast<const wchar_t*>(buf + pi.NameOffset);
            const size_t max_chars = (buf_size - pi.NameOffset) / sizeof(wchar_t);
            const size_t name_len = wcsnlen(prop_name_ptr, max_chars);
            const std::wstring_view prop_name(prop_name_ptr, name_len);
            const bool is_u32_or_bool = (in_type == TDH_INTYPE_BOOLEAN ||
                                         in_type == TDH_INTYPE_UINT32 ||
                                         in_type == TDH_INTYPE_INT32);
            const bool is_u64_int     = (in_type == TDH_INTYPE_UINT64 ||
                                         in_type == TDH_INTYPE_INT64 ||
                                         in_type == TDH_INTYPE_HEXINT64);
            if (prop_name == L"Induced" && is_u32_or_bool) {
                off_induced = static_cast<uint16_t>(running_off);
                found_induced = true;
            } else if (prop_name == L"tGlitch" && is_u64_int) {
                off_tglitch = static_cast<uint16_t>(running_off);
                found_tglitch = true;
            } else if (prop_name == L"qpcFrequency" && is_u64_int) {
                off_qpc_freq = static_cast<uint16_t>(running_off);
                found_qpc_freq = true;
            } else if (prop_name == L"qpcPeriod" && is_u64_int) {
                off_qpc_period = static_cast<uint16_t>(running_off);
                found_qpc_period = true;
            }
        }
        running_off += elem_size;
        if (running_off > UINT16_MAX) {
            return false;
        }
    }

    if (!found_induced || !found_tglitch || !found_qpc_freq || !found_qpc_period) {
        return false;
    }

    DwmGlitchSchema resolved{};
    resolved.valid                = true;
    resolved.task                 = tei->EventDescriptor.Task;
    resolved.event_id             = tei->EventDescriptor.Id;
    resolved.opcode               = tei->EventDescriptor.Opcode;
    resolved.expected_version     = tei->EventDescriptor.Version;
    resolved.min_payload_len      = static_cast<uint16_t>(running_off);
    resolved.offset_induced       = off_induced;
    resolved.offset_tglitch       = off_tglitch;
    resolved.offset_qpc_frequency = off_qpc_freq;
    resolved.offset_qpc_period    = off_qpc_period;
    out_schema = resolved;
    return true;
}

} // namespace detail

bool EtwSessionManager::validate_audio_glitch_schema(AudioGlitchSchema& out_schema) noexcept {
    // Cold-path TDH manifest validation for Microsoft-Windows-Audio/GlitchDetection (called once in start()).
    try {
        EVENT_DESCRIPTOR desc{};
        desc.Id      = audio_layout::glitch_detection::VALIDATION_PROBE_EVENT_ID;
        desc.Version = audio_layout::glitch_detection::VALIDATION_PROBE_VERSION;
        desc.Channel = audio_layout::glitch_detection::CHANNEL_ID;
        desc.Level   = audio_layout::glitch_detection::LEVEL;
        desc.Opcode  = audio_layout::glitch_detection::VALIDATION_PROBE_OPCODE;
        desc.Task    = audio_layout::glitch_detection::TASK_ID;
        desc.Keyword = audio_layout::glitch_detection::KEYWORD;

        GUID prov_guid = AUDIO_PROVIDER_GUID;
        ULONG buf_size = 0;
        ULONG status = TdhGetManifestEventInformation(&prov_guid, &desc, nullptr, &buf_size);
        if (status != ERROR_INSUFFICIENT_BUFFER || buf_size < sizeof(TRACE_EVENT_INFO) || buf_size > (1U << 20)) {
            return false;
        }
        std::vector<uint8_t> buf(buf_size);
        auto* tei = reinterpret_cast<TRACE_EVENT_INFO*>(buf.data());
        status = TdhGetManifestEventInformation(&prov_guid, &desc, tei, &buf_size);
        if (status != ERROR_SUCCESS) {
            return false;
        }
        return detail::parse_audio_glitch_manifest_info(buf.data(), buf_size, out_schema);
    } catch (...) {
        return false;
    }
}

bool EtwSessionManager::validate_dwm_glitch_schema(DwmGlitchSchema& out_schema) noexcept {
    // Cold-path TDH manifest validation & property-name offset resolution (called once in start()).
    try {
        EVENT_DESCRIPTOR desc{};
        desc.Id      = dwm_layout::schedule_glitch::EVENT_ID;
        desc.Version = dwm_layout::schedule_glitch::VERSION;
        desc.Channel = 16; // Microsoft-Windows-Dwm-Core/Diagnostic
        desc.Level   = TRACE_LEVEL_INFORMATION;
        desc.Opcode  = dwm_layout::schedule_glitch::OPCODE;
        desc.Task    = dwm_layout::schedule_glitch::TASK_ID;
        desc.Keyword = 0x8000000000000000ULL | dwm_layout::schedule_glitch::KEYWORD;

        GUID prov_guid = DWM_CORE_PROVIDER_GUID;
        ULONG buf_size = 0;
        ULONG status = TdhGetManifestEventInformation(&prov_guid, &desc, nullptr, &buf_size);
        if (status != ERROR_INSUFFICIENT_BUFFER || buf_size < sizeof(TRACE_EVENT_INFO) || buf_size > (1U << 20)) {
            return false;
        }
        std::vector<uint8_t> buf(buf_size);
        auto* tei = reinterpret_cast<TRACE_EVENT_INFO*>(buf.data());
        status = TdhGetManifestEventInformation(&prov_guid, &desc, tei, &buf_size);
        if (status != ERROR_SUCCESS) {
            return false;
        }
        return detail::parse_dwm_glitch_manifest_info(buf.data(), buf_size, out_schema);
    } catch (...) {
        return false;
    }
}

void EtwSessionManager::flush_buffers() noexcept {
    if (!capturing_.load(std::memory_order_acquire)) return;

    constexpr size_t PROP_SIZE = sizeof(EVENT_TRACE_PROPERTIES) + (2 * 512 * sizeof(wchar_t));
    alignas(EVENT_TRACE_PROPERTIES) uint8_t props_buf[PROP_SIZE]{};
    auto p_props = reinterpret_cast<PEVENT_TRACE_PROPERTIES>(props_buf);

    TRACEHANDLE user_sess = user_session_handle_.load(std::memory_order_acquire);
    if (user_providers_active_.load(std::memory_order_acquire) &&
        !user_stop_requested_.load(std::memory_order_acquire) &&
        !user_consumer_failed_.load(std::memory_order_acquire) &&
        user_sess != 0 && user_sess != INVALID_PROCESSTRACE_HANDLE) {
        p_props->Wnode.BufferSize = static_cast<ULONG>(PROP_SIZE);
        p_props->LoggerNameOffset = sizeof(EVENT_TRACE_PROPERTIES);
        if (ControlTraceW(user_sess, nullptr, p_props, EVENT_TRACE_CONTROL_FLUSH) == ERROR_SUCCESS) {
            const uint32_t ev_base = user_events_lost_base_.load(std::memory_order_relaxed);
            const uint32_t buf_base = user_buffers_lost_base_.load(std::memory_order_relaxed);
            user_events_lost_.store(p_props->EventsLost >= ev_base ? p_props->EventsLost - ev_base : 0U, std::memory_order_relaxed);
            user_buffers_lost_.store(p_props->LogBuffersLost >= buf_base ? p_props->LogBuffersLost - buf_base : 0U, std::memory_order_relaxed);
        }
    }
    TRACEHANDLE kernel_sess = kernel_session_handle_.load(std::memory_order_acquire);
    if (kernel_providers_active_.load(std::memory_order_acquire) &&
        !kernel_stop_requested_.load(std::memory_order_acquire) &&
        !kernel_consumer_failed_.load(std::memory_order_acquire) &&
        kernel_sess != 0 && kernel_sess != INVALID_PROCESSTRACE_HANDLE) {
        std::memset(props_buf, 0, PROP_SIZE);
        p_props->Wnode.BufferSize = static_cast<ULONG>(PROP_SIZE);
        p_props->LoggerNameOffset = sizeof(EVENT_TRACE_PROPERTIES);
        if (ControlTraceW(kernel_sess, nullptr, p_props, EVENT_TRACE_CONTROL_FLUSH) == ERROR_SUCCESS) {
            const uint32_t ev_base = kernel_events_lost_base_.load(std::memory_order_relaxed);
            const uint32_t buf_base = kernel_buffers_lost_base_.load(std::memory_order_relaxed);
            kernel_events_lost_.store(p_props->EventsLost >= ev_base ? p_props->EventsLost - ev_base : 0U, std::memory_order_relaxed);
            kernel_buffers_lost_.store(p_props->LogBuffersLost >= buf_base ? p_props->LogBuffersLost - buf_base : 0U, std::memory_order_relaxed);
        }
    }
}

void EtwSessionManager::active_flush_worker_loop() {
    constexpr size_t PROP_SIZE = sizeof(EVENT_TRACE_PROPERTIES) + (2 * 512 * sizeof(wchar_t));
    alignas(EVENT_TRACE_PROPERTIES) uint8_t props_buf[PROP_SIZE]{};
    auto p_props = reinterpret_cast<PEVENT_TRACE_PROPERTIES>(props_buf);

    const uint32_t clamped_interval_ms = std::clamp<uint32_t>(config_.flush_interval_ms, 10U, 5000U);
    const auto interval = std::chrono::milliseconds(clamped_interval_ms);
    const uint64_t evict_interval_qpc = ms_to_qpc_delta(1600.0, qpc_freq_);
    uint64_t last_evict_qpc = get_current_qpc();
    uint64_t last_resync_qpc = sync_time_qpc_.load(std::memory_order_relaxed);

    while (running_.load(std::memory_order_acquire) &&
           !flush_stop_requested_.load(std::memory_order_acquire)) {
        TRACEHANDLE user_sess = user_session_handle_.load(std::memory_order_acquire);
        TRACEHANDLE kernel_sess = kernel_session_handle_.load(std::memory_order_acquire);

        // Active buffer flush for the user session only, keeping DXGI/DxgKrnl trigger detection
        // and live UI frame graphs real-time. The kernel session batches passively until full or
        // ETW_FLUSH_TIMER_SEC, and is flushed on-demand by capture_trigger_snapshot() on triggers.
        if (user_providers_active_.load(std::memory_order_acquire) &&
            !user_stop_requested_.load(std::memory_order_acquire) &&
            !user_consumer_failed_.load(std::memory_order_relaxed) &&
            user_sess != 0 && user_sess != INVALID_PROCESSTRACE_HANDLE) {
            std::memset(props_buf, 0, PROP_SIZE);
            p_props->Wnode.BufferSize = static_cast<ULONG>(PROP_SIZE);
            p_props->LoggerNameOffset = sizeof(EVENT_TRACE_PROPERTIES);
            if (ControlTraceW(user_sess, nullptr, p_props, EVENT_TRACE_CONTROL_FLUSH) == ERROR_SUCCESS) {
                const uint32_t ev_base = user_events_lost_base_.load(std::memory_order_relaxed);
                const uint32_t buf_base = user_buffers_lost_base_.load(std::memory_order_relaxed);
                user_events_lost_.store(p_props->EventsLost >= ev_base ? p_props->EventsLost - ev_base : 0U, std::memory_order_relaxed);
                user_buffers_lost_.store(p_props->LogBuffersLost >= buf_base ? p_props->LogBuffersLost - buf_base : 0U, std::memory_order_relaxed);
            }
        }

        const uint64_t current_qpc = get_current_qpc();

        // Periodic kernel stats query on an independent ~1.6s QPC timer
        if (current_qpc >= last_evict_qpc && (current_qpc - last_evict_qpc) >= evict_interval_qpc) {
            last_evict_qpc = current_qpc;
            if (kernel_providers_active_.load(std::memory_order_acquire) &&
                !kernel_stop_requested_.load(std::memory_order_acquire) &&
                !kernel_consumer_failed_.load(std::memory_order_relaxed) &&
                kernel_sess != 0 && kernel_sess != INVALID_PROCESSTRACE_HANDLE) {
                std::memset(props_buf, 0, PROP_SIZE);
                p_props->Wnode.BufferSize = static_cast<ULONG>(PROP_SIZE);
                p_props->LoggerNameOffset = sizeof(EVENT_TRACE_PROPERTIES);
                if (ControlTraceW(kernel_sess, nullptr, p_props, EVENT_TRACE_CONTROL_QUERY) == ERROR_SUCCESS) {
                    const uint32_t ev_base = kernel_events_lost_base_.load(std::memory_order_relaxed);
                    const uint32_t buf_base = kernel_buffers_lost_base_.load(std::memory_order_relaxed);
                    kernel_events_lost_.store(p_props->EventsLost >= ev_base ? p_props->EventsLost - ev_base : 0U, std::memory_order_relaxed);
                    kernel_buffers_lost_.store(p_props->LogBuffersLost >= buf_base ? p_props->LogBuffersLost - buf_base : 0U, std::memory_order_relaxed);
                }
            }
        }

        drain_hotpath_warnings();

        // Periodic wall-clock resynchronization (~3 seconds regardless of flush interval)
        if (current_qpc >= last_resync_qpc && (current_qpc - last_resync_qpc) >= (3 * qpc_freq_)) {
            FILETIME ft{};
            GetSystemTimePreciseAsFileTime(&ft);
            ULARGE_INTEGER uli{};
            uli.LowPart = ft.dwLowDateTime;
            uli.HighPart = ft.dwHighDateTime;
            const uint64_t new_utc = uli.QuadPart;
            const uint64_t new_qpc = get_current_qpc();

            update_sync_time(new_utc, new_qpc);
            last_resync_qpc = current_qpc;
            if (NdjsonWriter* w = ndjson_writer_.load(std::memory_order_acquire)) {
                w->notify_resync();
            }
        }

        std::unique_lock<std::mutex> cv_lock(flush_cv_mutex_);
        if (flush_cv_.wait_for(cv_lock, interval, [this]() {
                return flush_stop_requested_.load(std::memory_order_acquire) ||
                       !running_.load(std::memory_order_acquire);
            })) {
            break;
        }
    }
}

ULONG WINAPI EtwSessionManager::on_trace_buffer(PEVENT_TRACE_LOGFILEW p_log) noexcept {
    if (!p_log) return FALSE;
    const auto* mgr = reinterpret_cast<const EtwSessionManager*>(p_log->Context);
    if (!mgr || !mgr->running_.load(std::memory_order_acquire)) {
        return FALSE;
    }
    if (tl_consumer_mgr == mgr && tl_consumer_stop_flag != nullptr &&
        tl_consumer_stop_flag->load(std::memory_order_acquire)) {
        return FALSE;
    }
    return TRUE;
}

void EtwSessionManager::user_trace_consumer_loop() {
    if (!running_.load(std::memory_order_acquire) || user_stop_requested_.load(std::memory_order_acquire)) {
        return;
    }

    std::wstring user_session_name = get_user_session_name();
    EVENT_TRACE_LOGFILEW log_file{};
    log_file.LoggerName = user_session_name.data();
    log_file.ProcessTraceMode = PROCESS_TRACE_MODE_REAL_TIME | PROCESS_TRACE_MODE_EVENT_RECORD | PROCESS_TRACE_MODE_RAW_TIMESTAMP;
    log_file.EventRecordCallback = &EtwSessionManager::on_event_record;
    log_file.BufferCallback = &EtwSessionManager::on_trace_buffer;
    log_file.Context = this;

    TRACEHANDLE h = OpenTraceW(&log_file);
    if (h == INVALID_PROCESSTRACE_HANDLE) {
        std::cerr << "[ETW] Error: OpenTraceW failed for User Session (Error " << GetLastError() << ")\n";
        user_consumer_failed_.store(true, std::memory_order_release);
        return;
    }
    user_trace_handle_.store(h, std::memory_order_seq_cst);

    if (!running_.load(std::memory_order_seq_cst) ||
        user_stop_requested_.load(std::memory_order_seq_cst) ||
        user_trace_handle_.load(std::memory_order_seq_cst) != h) {
        TRACEHANDLE expected = h;
        if (user_trace_handle_.compare_exchange_strong(expected, INVALID_PROCESSTRACE_HANDLE, std::memory_order_seq_cst)) {
            CloseTrace(h);
        }
        return;
    }

    ConsumerWatermarkScope watermark_scope(this, &user_last_processed_qpc_, &user_stop_requested_);
    ULONG status = ProcessTrace(&h, 1, nullptr, nullptr);
    if (running_.load(std::memory_order_acquire) && !user_stop_requested_.load(std::memory_order_acquire)) {
        std::cerr << "[ETW] Error: ProcessTrace for User Session terminated unexpectedly (code " << status << ")\n";
        user_consumer_failed_.store(true, std::memory_order_release);
    }
}

void EtwSessionManager::kernel_trace_consumer_loop() {
    if (!running_.load(std::memory_order_acquire) || kernel_stop_requested_.load(std::memory_order_acquire)) {
        return;
    }

    std::wstring session_name = kernel_session_name_.empty()
        ? std::wstring(KERNEL_SESSION_NAME)
        : kernel_session_name_;
    EVENT_TRACE_LOGFILEW log_file{};
    log_file.LoggerName = session_name.data();
    log_file.ProcessTraceMode = PROCESS_TRACE_MODE_REAL_TIME | PROCESS_TRACE_MODE_EVENT_RECORD | PROCESS_TRACE_MODE_RAW_TIMESTAMP;
    log_file.EventRecordCallback = &EtwSessionManager::on_event_record;
    log_file.BufferCallback = &EtwSessionManager::on_trace_buffer;
    log_file.Context = this;

    TRACEHANDLE h = OpenTraceW(&log_file);
    if (h == INVALID_PROCESSTRACE_HANDLE) {
        std::cerr << "[ETW] Error: OpenTraceW failed for Kernel Session (Error " << GetLastError() << ")\n";
        kernel_consumer_failed_.store(true, std::memory_order_release);
        return;
    }
    kernel_trace_handle_.store(h, std::memory_order_seq_cst);

    if (!running_.load(std::memory_order_seq_cst) ||
        kernel_stop_requested_.load(std::memory_order_seq_cst) ||
        kernel_trace_handle_.load(std::memory_order_seq_cst) != h) {
        TRACEHANDLE expected = h;
        if (kernel_trace_handle_.compare_exchange_strong(expected, INVALID_PROCESSTRACE_HANDLE, std::memory_order_seq_cst)) {
            CloseTrace(h);
        }
        return;
    }

    ConsumerWatermarkScope watermark_scope(this, &kernel_last_processed_qpc_, &kernel_stop_requested_);
    ULONG status = ProcessTrace(&h, 1, nullptr, nullptr);
    if (running_.load(std::memory_order_acquire) && !kernel_stop_requested_.load(std::memory_order_acquire)) {
        std::cerr << "[ETW] Error: ProcessTrace for Kernel Session terminated unexpectedly (code " << status << ")\n";
        kernel_consumer_failed_.store(true, std::memory_order_release);
    }
}

void WINAPI EtwSessionManager::on_event_record(PEVENT_RECORD p_event) {
    if (!p_event) return;
#ifdef _DEBUG
    // UserDataLength is USHORT; documents the invariant for static analyzers.
    assert(p_event->UserDataLength <= 65535 && "ETW USHORT invariant");
#endif
    auto* mgr = reinterpret_cast<EtwSessionManager*>(p_event->UserContext);
    if (!mgr || !mgr->capturing_.load(std::memory_order_acquire)) return;

    mgr->in_flight_callbacks_.fetch_add(1, std::memory_order_seq_cst);
    struct CallbackGuard {
        EtwSessionManager* m;
        ~CallbackGuard() noexcept {
            m->in_flight_callbacks_.fetch_sub(1, std::memory_order_release);
        }
    } guard{mgr};

    if (!mgr->capturing_.load(std::memory_order_seq_cst)) return;
    FlightRecorder* rec_ptr = mgr->active_recorder_.load(std::memory_order_acquire);
    TriggerEngine* eng_ptr = mgr->active_trigger_engine_.load(std::memory_order_acquire);
    if (!rec_ptr || !eng_ptr) return;

    const int64_t raw_ts = p_event->EventHeader.TimeStamp.QuadPart;
    if (raw_ts < 0) {
        if (!mgr->filetime_fallback_latched_.exchange(true, std::memory_order_relaxed)) {
            mgr->filetime_fallback_pending_.store(true, std::memory_order_release);
        }
        return;
    }
    uint64_t timestamp = static_cast<uint64_t>(raw_ts);
    bool was_filetime_normalized = false;
    if (timestamp >= MIN_VALID_FILETIME) {
        // Defensive guard: RAW_TIMESTAMP was requested, but a FILETIME header arrived
        // (e.g. foreign session clock config or OS fallback). Normalize once into QPC
        // so all downstream tables, FlightRecorder, and TriggerEngine share one domain.
        uint64_t sync_utc = 0, sync_qpc = 0;
        mgr->read_sync_time(sync_utc, sync_qpc);
        const uint64_t norm = filetime_to_qpc(timestamp, sync_utc, sync_qpc, mgr->qpc_freq_);
        if (!mgr->filetime_fallback_latched_.exchange(true, std::memory_order_relaxed)) {
            mgr->filetime_fallback_pending_.store(true, std::memory_order_release);
        }
        if (norm == 0) {
            return;
        }
        timestamp = norm;
        was_filetime_normalized = true;
    }

    const uint32_t pid = p_event->EventHeader.ProcessId;
    const uint32_t tid = p_event->EventHeader.ThreadId;
    const uint8_t cpu = static_cast<uint8_t>(p_event->BufferContext.ProcessorNumber);
    const uint16_t event_id = p_event->EventHeader.EventDescriptor.Id;
    const uint8_t opcode = p_event->EventHeader.EventDescriptor.Opcode;
    const GUID& prov_guid = p_event->EventHeader.ProviderId;

    // Anti-bleed gate for persistent pre-warmed sessions: drop stale pre-capture buffered events
    // except THREAD_GUID Thread_DCStart (opcode 3 ONLY), which seeds tid_to_pid_ for threads that
    // were already alive before capture started. Never admit DCEND (opcode 4) or other providers.
    // Allow 2 ms QPC slack for FILETIME-normalized timestamps to absorb clock quantization.
    const uint64_t start_qpc = mgr->capture_start_qpc_.load(std::memory_order_acquire);
    const bool is_thread_dcstart =
        IsEqualGUID(prov_guid, THREAD_GUID) && (opcode == KERNEL_OPCODE_THREAD_DCSTART);
    const uint64_t filetime_slack_qpc = was_filetime_normalized ? (mgr->qpc_freq_ / 500ULL) : 0ULL;
    const uint64_t eff_ts = was_filetime_normalized ? (timestamp + filetime_slack_qpc) : timestamp;
    if (start_qpc > 0 && eff_ts < start_qpc && !is_thread_dcstart) {
        return;
    }
    const bool advance_watermark = !(start_qpc > 0 && is_thread_dcstart && timestamp < start_qpc);

    EventContext ctx{ timestamp, pid, tid, cpu, event_id, opcode, rec_ptr, eng_ptr };

    EtwEventRecord rec{};
    rec.qpc_timestamp = timestamp;
    rec.pid = pid;
    rec.tid = tid;
    rec.cpu_index = cpu;
    rec.event_id = event_id;
    rec.opcode = opcode;
    if (IsEqualGUID(prov_guid, DXGI_PROVIDER_GUID)) {
        mgr->handle_dxgi_event(p_event, rec, ctx);
    } else if (IsEqualGUID(prov_guid, AUDIO_PROVIDER_GUID)) {
        mgr->handle_audio_event(p_event, rec, ctx);
    } else if (IsEqualGUID(prov_guid, DXGKRNL_PROVIDER_GUID)) {
        const uint16_t task = p_event->EventHeader.EventDescriptor.Task;
        if (task == 17 && event_id == 116) { // Task 17 = MMIOFlip (Event 116) - WDDM authoritative flip
            mgr->handle_dxgkrnl_flip_event(p_event, rec, ctx);
        } else if (task == 17) {
            // Unknown Task 17 payload; forward to raw NDJSON only stamped as DXGKRNL_MMIOFLIP
            rec.category = static_cast<uint16_t>(EventCategory::DXGKRNL_MMIOFLIP);
            mgr->emit_ndjson_only(rec);
        } else if (task == 11 && event_id == 17 && opcode == 0) { // Task 11 = VSyncDPC (Event 17)
            mgr->handle_dxgkrnl_vsync_event(p_event, rec, ctx);
        } else if ((event_id == 370 && task == 222) || (event_id == 367 && task == 219)) {
            mgr->handle_dxgkrnl_vidmm_event(p_event, rec, ctx);
        } else if (event_id == 510 && task == 318 && opcode == 0) {
            mgr->handle_dxgkrnl_paging_event(p_event, rec, ctx);
        }
    } else if (IsEqualGUID(prov_guid, DWM_CORE_PROVIDER_GUID)) {
        const DwmGlitchSchema& schema = mgr->dwm_glitch_schema_;
        // Do NOT filter on Version here: let handle_dwm_event reject mismatched versions and latch drift.
        if (schema.valid &&
            p_event->EventHeader.EventDescriptor.Task == schema.task &&
            event_id == schema.event_id &&
            opcode == schema.opcode) {
            mgr->handle_dwm_event(p_event, rec, ctx);
        }
    } else if (IsEqualGUID(prov_guid, ANTIMALWARE_ENGINE_GUID)) {
        mgr->handle_antimalware_event(p_event, rec, ctx);
    } else if (IsEqualGUID(prov_guid, KERNEL_PROCESSOR_POWER_GUID)) {
        mgr->handle_power_event(p_event, rec, ctx);
    } else if (IsEqualGUID(prov_guid, DIRECT3D12_PROVIDER_GUID)) {
        mgr->handle_d3d12_event(p_event, rec, ctx);
    } else if (IsEqualGUID(prov_guid, KERNEL_MEMORY_PROVIDER_GUID)) {
        mgr->handle_kernel_memory_event(p_event, rec, ctx);
    } else if (IsEqualGUID(prov_guid, KERNEL_PROCESS_PROVIDER_GUID)) {
        mgr->handle_process_event(p_event, rec, ctx);
    } else if (IsEqualGUID(prov_guid, PERFINFO_GUID) ||
               IsEqualGUID(prov_guid, PERFINFO_MOF_GUID) ||
               IsEqualGUID(prov_guid, THREAD_GUID) ||
               IsEqualGUID(prov_guid, DISK_IO_GUID) ||
               IsEqualGUID(prov_guid, PAGE_FAULT_GUID)) {
        const bool is_perfinfo  = IsEqualGUID(prov_guid, PERFINFO_GUID) || IsEqualGUID(prov_guid, PERFINFO_MOF_GUID);
        const bool is_thread    = IsEqualGUID(prov_guid, THREAD_GUID);
        const bool is_disk      = IsEqualGUID(prov_guid, DISK_IO_GUID);
        const bool is_pagefault = IsEqualGUID(prov_guid, PAGE_FAULT_GUID);

        if (IsEqualGUID(prov_guid, THREAD_GUID) &&
            opcode >= KERNEL_OPCODE_THREAD_START && opcode <= KERNEL_OPCODE_THREAD_DCEND) {
            mgr->handle_nt_thread_event(p_event, ctx);
        } else if (is_perfinfo && (opcode == KERNEL_OPCODE_DPC_CLASSIC || event_id == KERNEL_OPCODE_DPC_CLASSIC || 
                            opcode == KERNEL_OPCODE_DPC || event_id == KERNEL_OPCODE_DPC || 
                            opcode == KERNEL_OPCODE_TIMER || event_id == KERNEL_OPCODE_TIMER || 
                            (p_event->EventHeader.EventDescriptor.Task == 1 && opcode == 2) ||
                            opcode == KERNEL_OPCODE_ISR_CLASSIC || event_id == KERNEL_OPCODE_ISR_CLASSIC || 
                            opcode == KERNEL_OPCODE_ISR_MSI || event_id == KERNEL_OPCODE_ISR_MSI || 
                            (p_event->EventHeader.EventDescriptor.Task == 2 && opcode == 2) ||
                            opcode == 46 || (p_event->EventHeader.EventDescriptor.Task == 7 && opcode == 2))) {
            mgr->handle_nt_dpc_isr_event(p_event, rec, ctx);
        } else if (is_thread && (event_id == KERNEL_OPCODE_CSWITCH || opcode == KERNEL_OPCODE_CSWITCH)) {
            mgr->handle_nt_cswitch_event(p_event, rec, ctx);
        } else if (is_disk && (opcode >= KERNEL_OPCODE_DISK_READ && opcode <= KERNEL_OPCODE_DISK_WRITE_INIT)) {
            mgr->handle_nt_disk_event(p_event, rec, ctx);
        } else if (is_pagefault && (opcode == KERNEL_OPCODE_HARDFAULT || opcode == KERNEL_OPCODE_VIRTUAL_ALLOC)) {
            mgr->handle_nt_fault_event(p_event, rec, ctx);
        }
    } else {
        // Do NOT emit UNKNOWN into NDJSON (high-frequency kernel noise)
    }

    // Monotonically advance per-consumer processed QPC watermark for deterministic post-trigger draining.
    // Published at the very end of on_event_record to guarantee all delivered events with timestamp <= to_qpc are published.
    if (advance_watermark) {
        if (tl_consumer_mgr == mgr && tl_consumer_watermark != nullptr) {
            // Live consumer threads are single-writer for their own watermark; avoid LOCK CMPXCHG per event.
            const uint64_t cur_qpc = tl_consumer_watermark->load(std::memory_order_relaxed);
            if (timestamp > cur_qpc) {
                tl_consumer_watermark->store(timestamp, std::memory_order_release);
            }
        } else {
            uint64_t cur_qpc = mgr->test_last_processed_qpc_.load(std::memory_order_relaxed);
            while (timestamp > cur_qpc &&
                   !mgr->test_last_processed_qpc_.compare_exchange_weak(
                       cur_qpc, timestamp, std::memory_order_release, std::memory_order_relaxed)) {}
        }
    }
}

bool run_environment_self_check(std::ostream& out) {
    bool has_critical_failure = false;

    out << "================================================================\n";
    out << " STUTTOMETER ENVIRONMENT & ETW PROVIDER SELF-CHECK\n";
    out << "================================================================\n";

    // 1. Administrator Privileges
    const bool is_admin = is_running_as_admin();
    if (is_admin) {
        out << "[PASS] Administrator Privileges: Elevated (Full kernel ETW capabilities)\n";
    } else {
        out << "[WARN] Administrator Privileges: Standard user (Kernel ETW requires elevation)\n";
    }

    // 2. QPC Clock Resolution
    LARGE_INTEGER freq{};
    if (QueryPerformanceFrequency(&freq) && freq.QuadPart > 0) {
        const double freq_mhz = static_cast<double>(freq.QuadPart) / 1000000.0;
        const double tick_ns = 1000000000.0 / static_cast<double>(freq.QuadPart);
        char buf[128];
        snprintf(buf, sizeof(buf), "[PASS] QPC Clock Resolution: %.2f MHz (%.1f ns tick granularity)", freq_mhz, tick_ns);
        out << buf << "\n";
    } else {
        out << "[FAIL] QPC Clock Resolution: Failed to query frequency\n";
        has_critical_failure = true;
    }

    // 3. Kernel System Logger Status (read-only)
    if (is_admin) {
        std::vector<ActiveEtwSessionInfo> sessions;
        ULONG query_status = ERROR_SUCCESS;
        if (!query_active_etw_sessions(sessions, query_status)) {
            out << "[WARN] Kernel System Logger: Session enumeration returned code " << query_status << "\n";
        } else {
            bool nt_kernel_logger_busy = false;
            bool ckcl_busy = false;
            size_t dynamic_count = 0;
            std::vector<std::string> active_sys_names;

            for (const auto& s : sessions) {
                if (!is_system_logger_session(s)) {
                    continue;
                }
                const bool is_nt_kl = IsEqualGUID(s.guid, SYSTEM_TRACE_CONTROL_GUID) ||
                                      (_wcsicmp(s.name.c_str(), KERNEL_LOGGER_NAMEW) == 0);
                const bool is_ckcl = IsEqualGUID(s.guid, CKCL_GUID) ||
                                     (_wcsicmp(s.name.c_str(), CKCL_SESSION_NAME) == 0);
                if (is_nt_kl) {
                    nt_kernel_logger_busy = true;
                } else if (is_ckcl) {
                    ckcl_busy = true;
                } else {
                    dynamic_count++;
                }
                if (!s.name.empty()) {
                    active_sys_names.push_back(wide_to_ascii_lossy(s.name));
                }
            }

            constexpr size_t MAX_DYNAMIC_SLOTS = 6;
            constexpr size_t MAX_TOTAL_SLOTS = 8;
            const size_t raw_total_active = (nt_kernel_logger_busy ? 1 : 0) + (ckcl_busy ? 1 : 0) + dynamic_count;
            const size_t total_active = std::min<size_t>(raw_total_active, MAX_TOTAL_SLOTS);
            const size_t dynamic_free = (dynamic_count < MAX_DYNAMIC_SLOTS) ? (MAX_DYNAMIC_SLOTS - dynamic_count) : 0;

            if (query_status == ERROR_MORE_DATA) {
                out << "[WARN] ETW session enumeration hit 256-session cap (ERROR_MORE_DATA); slot counts are lower bounds\n";
            }
            out << "[INFO] Total active ETW sessions: " << sessions.size()
                << (query_status == ERROR_MORE_DATA ? "+ (truncated)" : "") << "\n";

            if (dynamic_free > 0) {
                out << "[PASS] Kernel System Logger: Available (" << total_active
                    << "/8 system logger slots active, " << dynamic_free << "/6 dynamic slots free)\n";
                if (nt_kernel_logger_busy) {
                    out << "[INFO] Legacy NT Kernel Logger is in use by another tool (Stuttometer uses a dedicated system logger and is unaffected)\n";
                }
            } else {
                out << "[WARN] Kernel System Logger: All 6 dynamic system logger slots are in use ("
                    << total_active << "/8 total active)";
                if (!active_sys_names.empty()) {
                    out << " [";
                    for (size_t i = 0; i < active_sys_names.size(); ++i) {
                        if (i > 0) out << ", ";
                        out << active_sys_names[i];
                    }
                    out << "]";
                }
                out << "\n";
                if (!nt_kernel_logger_busy) {
                    out << "[INFO] Legacy NT Kernel Logger slot 0 is free and will be used as fallback\n";
                } else {
                    out << "[WARN] Legacy NT Kernel Logger slot 0 is also occupied; kernel ETW fallback unavailable\n";
                }
            }
        }

        // Elevated SeSystemprofilePrivilege + minimal user-session creation probe
        uint32_t priv_err = 0;
        if (enable_system_profile_privilege(&priv_err)) {
            out << "[PASS] SeSystemprofilePrivilege: Enabled\n";
        } else {
            out << "[WARN] SeSystemprofilePrivilege: Failed to enable (Error " << priv_err << ")\n";
        }

        const std::wstring probe_name = L"StuttometerSelfCheck_" + std::to_wstring(GetCurrentProcessId());
        const size_t probe_prop_size = sizeof(EVENT_TRACE_PROPERTIES) + (probe_name.size() + 1) * sizeof(wchar_t);
        std::vector<uint8_t> probe_buf(probe_prop_size, 0);
        auto* p_probe = reinterpret_cast<PEVENT_TRACE_PROPERTIES>(probe_buf.data());
        p_probe->Wnode.BufferSize = static_cast<ULONG>(probe_prop_size);
        p_probe->Wnode.ClientContext = 1;
        p_probe->Wnode.Flags = WNODE_FLAG_TRACED_GUID;
        p_probe->LogFileMode = EVENT_TRACE_REAL_TIME_MODE;
        p_probe->BufferSize = 4;
        p_probe->MinimumBuffers = 2;
        p_probe->MaximumBuffers = 4;
        p_probe->LoggerNameOffset = sizeof(EVENT_TRACE_PROPERTIES);

        TRACEHANDLE probe_handle = 0;
        const ULONG probe_status = StartTraceW(&probe_handle, probe_name.c_str(), p_probe);
        struct ProbeSessionGuard {
            TRACEHANDLE h;
            const wchar_t* name;
            std::vector<uint8_t>& buf;
            ~ProbeSessionGuard() {
                if (h != 0) {
                    auto* p = reinterpret_cast<PEVENT_TRACE_PROPERTIES>(buf.data());
                    ControlTraceW(h, name, p, EVENT_TRACE_CONTROL_STOP);
                }
            }
        } probe_guard{probe_handle, probe_name.c_str(), probe_buf};

        if (probe_status == ERROR_SUCCESS) {
            out << "[PASS] ETW Session Creation Probe: Succeeded\n";
        } else if (probe_status == ERROR_ACCESS_DENIED) {
            const std::string ac_hint = detect_loaded_anticheat_driver_hint();
            out << "[FAIL] ETW Session Creation Probe: " << format_etw_start_error(probe_status, true);
            if (!ac_hint.empty()) {
                out << " [detected driver: " << ac_hint << "]";
            }
            out << "\n";
            has_critical_failure = true;
        } else if (probe_status == ERROR_NO_SYSTEM_RESOURCES) {
            out << "[WARN] ETW Session Creation Probe: " << format_etw_start_error(probe_status, true) << "\n";
        } else {
            out << "[WARN] ETW Session Creation Probe: " << format_etw_start_error(probe_status, true) << "\n";
        }
    } else {
        out << "[INFO] Kernel System Logger: Requires Administrator privileges to query status\n";
    }

    // 4. ETW Manifest Providers (TDH)
    ULONG buffer_size = 0;
    ULONG status = TdhEnumerateProviders(nullptr, &buffer_size);
    std::vector<uint8_t> buffer;
    while (status == ERROR_INSUFFICIENT_BUFFER) {
        buffer.resize(buffer_size);
        auto* p_info = reinterpret_cast<PPROVIDER_ENUMERATION_INFO>(buffer.data());
        status = TdhEnumerateProviders(p_info, &buffer_size);
    }

    if (status != ERROR_SUCCESS) {
        out << "[WARN] ETW Provider Enumeration: TDH query failed (Error " << status << ")\n";
    } else if (!buffer.empty()) {
        auto* p_info = reinterpret_cast<PPROVIDER_ENUMERATION_INFO>(buffer.data());

        enum class ProviderSeverity {
            TIER_REQUIRED,
            TIER_STANDARD,
            TIER_OPTIONAL
        };

        struct ProviderCheck {
            const GUID* guid;
            const char* name;
            ProviderSeverity severity;
        };

        const ProviderCheck checks[] = {
            { &DXGI_PROVIDER_GUID, "Microsoft-Windows-DXGI", ProviderSeverity::TIER_REQUIRED },
            { &DXGKRNL_PROVIDER_GUID, "Microsoft-Windows-DxgKrnl", ProviderSeverity::TIER_REQUIRED },
            { &DWM_CORE_PROVIDER_GUID, "Microsoft-Windows-Dwm-Core", ProviderSeverity::TIER_STANDARD },
            { &AUDIO_PROVIDER_GUID, "Microsoft-Windows-Audio", ProviderSeverity::TIER_STANDARD },
            { &DIRECT3D12_PROVIDER_GUID, "Microsoft-Windows-Direct3D12", ProviderSeverity::TIER_STANDARD },
            { &KERNEL_MEMORY_PROVIDER_GUID, "Microsoft-Windows-Kernel-Memory", ProviderSeverity::TIER_STANDARD },
            { &KERNEL_PROCESS_PROVIDER_GUID, "Microsoft-Windows-Kernel-Process", ProviderSeverity::TIER_STANDARD },
            { &KERNEL_PROCESSOR_POWER_GUID, "Microsoft-Windows-Kernel-Processor-Power", ProviderSeverity::TIER_STANDARD },
            { &ANTIMALWARE_ENGINE_GUID, "Microsoft-Antimalware-Engine", ProviderSeverity::TIER_OPTIONAL },
        };

        constexpr size_t num_checks = sizeof(checks) / sizeof(checks[0]);
        bool found[num_checks] = { false };

        for (ULONG i = 0; i < p_info->NumberOfProviders; ++i) {
            const GUID& pguid = p_info->TraceProviderInfoArray[i].ProviderGuid;
            for (size_t c = 0; c < num_checks; ++c) {
                if (!found[c] && IsEqualGUID(pguid, *checks[c].guid)) {
                    found[c] = true;
                }
            }
        }

        for (size_t c = 0; c < num_checks; ++c) {
            const auto& item = checks[c];
            if (found[c]) {
                const char* tier_label = (item.severity == ProviderSeverity::TIER_REQUIRED) ? "Required" :
                                         (item.severity == ProviderSeverity::TIER_STANDARD) ? "Standard" : "Optional";
                out << "[PASS] ETW Provider (" << tier_label << "): " << item.name << "\n";
            } else {
                if (item.severity == ProviderSeverity::TIER_REQUIRED) {
                    out << "[FAIL] ETW Provider (Required): " << item.name << " is NOT registered\n";
                    has_critical_failure = true;
                } else if (item.severity == ProviderSeverity::TIER_STANDARD) {
                    out << "[WARN] ETW Provider (Standard): " << item.name << " is NOT registered\n";
                } else {
                    out << "[INFO] ETW Provider (Optional): " << item.name << " is NOT registered\n";
                }
            }
        }
    } else {
        out << "[INFO] ETW Provider Enumeration: No registered ETW providers found on system\n";
    }

    out << "================================================================\n";
    if (has_critical_failure) {
        out << " Self-check completed with CRITICAL FAILURES.\n";
    } else {
        out << " Self-check completed successfully. All critical requirements met.\n";
    }
    out << "================================================================\n";

    return !has_critical_failure;
}

} // namespace stuttometer
