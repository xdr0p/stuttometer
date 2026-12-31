#include "stuttometer/privilege_utils.hpp"
#include <windows.h>
#include <tlhelp32.h>
#include <psapi.h>
#include <algorithm>
#include <unordered_map>
#include <mutex>
#include <chrono>
#include <cwctype>
#include <filesystem>
#include <climits>

namespace stuttometer {

bool is_running_as_admin() {
    BOOL is_admin = FALSE;
    PSID admin_group = nullptr;
    SID_IDENTIFIER_AUTHORITY nt_authority = SECURITY_NT_AUTHORITY;

    if (AllocateAndInitializeSid(
            &nt_authority, 2,
            SECURITY_BUILTIN_DOMAIN_RID, DOMAIN_ALIAS_RID_ADMINS,
            0, 0, 0, 0, 0, 0,
            &admin_group)) {
        CheckTokenMembership(nullptr, admin_group, &is_admin);
        FreeSid(admin_group);
    }
    return is_admin != FALSE;
}

bool enable_system_profile_privilege(uint32_t* out_err) {
    if (out_err) {
        *out_err = 0;
    }
    HANDLE token = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_ADJUST_PRIVILEGES | TOKEN_QUERY, &token)) {
        if (out_err) {
            *out_err = static_cast<uint32_t>(GetLastError());
        }
        return false;
    }

    LUID luid;
    if (!LookupPrivilegeValueW(nullptr, SE_SYSTEM_PROFILE_NAME, &luid)) {
        const DWORD err = GetLastError();
        CloseHandle(token);
        if (out_err) {
            *out_err = static_cast<uint32_t>(err);
        }
        return false;
    }

    TOKEN_PRIVILEGES tp{};
    tp.PrivilegeCount = 1;
    tp.Privileges[0].Luid = luid;
    tp.Privileges[0].Attributes = SE_PRIVILEGE_ENABLED;

    BOOL ok = AdjustTokenPrivileges(token, FALSE, &tp, sizeof(TOKEN_PRIVILEGES), nullptr, nullptr);
    const DWORD err = GetLastError();
    CloseHandle(token);

    if (ok && err == ERROR_SUCCESS) {
        return true;
    }
    if (out_err) {
        *out_err = static_cast<uint32_t>(err != ERROR_SUCCESS ? err : ERROR_ACCESS_DENIED);
    }
    return false;
}

std::string detect_loaded_anticheat_driver_hint() {
    DWORD cb_needed = 0;
    std::vector<LPVOID> drivers(1024);
    while (true) {
        if (!EnumDeviceDrivers(drivers.data(), static_cast<DWORD>(drivers.size() * sizeof(LPVOID)), &cb_needed)) {
            return {};
        }
        const size_t required_count = cb_needed / sizeof(LPVOID);
        if (required_count <= drivers.size()) {
            drivers.resize(required_count);
            break;
        }
        if (drivers.size() >= 16384) {
            drivers.resize(16384);
            break;
        }
        drivers.resize(required_count + 256);
    }

    static constexpr const wchar_t* kKnownAntiCheatSubstrings[] = {
        L"eaanticheat",
        L"vgk.sys",
        L"randgrid",
        L"bedaisy.sys",
        L"easyanticheat",
        L"faceit"
    };

    wchar_t base_name[MAX_PATH]{};
    for (LPVOID addr : drivers) {
        if (!addr) continue;
        const DWORD len = GetDeviceDriverBaseNameW(addr, base_name, MAX_PATH);
        if (len == 0) continue;
        std::wstring_view name_view(base_name, len);
        for (const wchar_t* pattern : kKnownAntiCheatSubstrings) {
            const std::wstring_view pat(pattern);
            if (name_view.size() < pat.size()) continue;
            auto it = std::search(
                name_view.begin(), name_view.end(),
                pat.begin(), pat.end(),
                [](wchar_t c1, wchar_t c2) {
                    return std::towlower(static_cast<wint_t>(c1)) == std::towlower(static_cast<wint_t>(c2));
                }
            );
            if (it != name_view.end()) {
                return utf16_to_utf8(name_view);
            }
        }
    }
    return {};
}

typedef LONG(WINAPI* RtlGetVersionPtr)(OSVERSIONINFOEXW*);

bool is_supported_windows_build() {
    HMODULE h_ntdll = GetModuleHandleW(L"ntdll.dll");
    if (!h_ntdll) return true;

    auto p_fn = reinterpret_cast<RtlGetVersionPtr>(GetProcAddress(h_ntdll, "RtlGetVersion"));
    if (!p_fn) return true;

    OSVERSIONINFOEXW vi{};
    vi.dwOSVersionInfoSize = sizeof(vi);
    if (p_fn(&vi) == 0) { // STATUS_SUCCESS (0)
        // Windows 10/11 build >= 19041 (20H1 and newer)
        return (vi.dwMajorVersion > 10) || (vi.dwMajorVersion == 10 && vi.dwBuildNumber >= 19041);
    }
    return true;
}

std::string get_os_build_string() {
    HMODULE h_ntdll = GetModuleHandleW(L"ntdll.dll");
    if (!h_ntdll) return {};

    auto p_fn = reinterpret_cast<RtlGetVersionPtr>(GetProcAddress(h_ntdll, "RtlGetVersion"));
    if (!p_fn) return {};

    OSVERSIONINFOEXW vi{};
    vi.dwOSVersionInfoSize = sizeof(vi);
    if (p_fn(&vi) == 0) {
        return "Windows " + std::to_string(vi.dwMajorVersion) + "." +
               std::to_string(vi.dwMinorVersion) + "." +
               std::to_string(vi.dwBuildNumber);
    }
    return {};
}

uint64_t get_qpc_frequency() {
    LARGE_INTEGER freq;
    QueryPerformanceFrequency(&freq);
    return static_cast<uint64_t>(freq.QuadPart);
}

uint64_t get_current_qpc() {
    LARGE_INTEGER counter;
    QueryPerformanceCounter(&counter);
    return static_cast<uint64_t>(counter.QuadPart);
}

double qpc_delta_to_ms(uint64_t delta_qpc, uint64_t qpc_freq) {
    if (qpc_freq == 0) return 0.0;
    return (static_cast<double>(delta_qpc) * 1000.0) / static_cast<double>(qpc_freq);
}

double qpc_delta_to_us(uint64_t delta_qpc, uint64_t qpc_freq) {
    if (qpc_freq == 0) return 0.0;
    return (static_cast<double>(delta_qpc) * 1000000.0) / static_cast<double>(qpc_freq);
}

uint64_t ms_to_qpc_delta(double ms, uint64_t qpc_freq) {
    if (std::isnan(ms) || ms <= 0.0 || qpc_freq == 0) {
        return 0;
    }
    return saturating_double_to_u64((ms * static_cast<double>(qpc_freq)) / 1000.0);
}

bool equals_case_insensitive(std::string_view a, std::string_view b) noexcept {
    if (a.size() != b.size()) return false;
    return std::equal(a.begin(), a.end(), b.begin(), [](char c1, char c2) {
        return std::tolower(static_cast<unsigned char>(c1)) == 
               std::tolower(static_cast<unsigned char>(c2));
    });
}

bool matches_process_name(std::string_view actual, std::string_view target) noexcept {
    if (actual.empty() || target.empty()) return false;
    if (equals_case_insensitive(actual, target)) return true;
    if (target.size() >= 4 && equals_case_insensitive(target.substr(target.size() - 4), ".exe")) {
        return false;
    }
    char buf[270];
    if (target.size() + 4 > sizeof(buf)) return false;
    std::memcpy(buf, target.data(), target.size());
    std::memcpy(buf + target.size(), ".exe", 4);
    return equals_case_insensitive(actual, std::string_view(buf, target.size() + 4));
}

std::string utf16_to_utf8(std::wstring_view wstr) {
    if (wstr.empty() || wstr.size() > static_cast<size_t>(INT_MAX)) return {};
    int size_needed = WideCharToMultiByte(CP_UTF8, 0, wstr.data(), static_cast<int>(wstr.size()), nullptr, 0, nullptr, nullptr);
    if (size_needed <= 0) return {};
    std::string result(size_needed, 0);
    int written = WideCharToMultiByte(CP_UTF8, 0, wstr.data(), static_cast<int>(wstr.size()), result.data(), size_needed, nullptr, nullptr);
    if (written <= 0) return {};
    result.resize(written);
    return result;
}

std::wstring utf8_to_utf16(std::string_view str) {
    if (str.empty() || str.size() > static_cast<size_t>(INT_MAX)) return {};
    int size_needed = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, str.data(), static_cast<int>(str.size()), nullptr, 0);
    if (size_needed <= 0) return {};
    std::wstring result(size_needed, 0);
    int written = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, str.data(), static_cast<int>(str.size()), result.data(), size_needed);
    if (written <= 0) return {};
    result.resize(written);
    return result;
}

DriverSymbolResolver::DriverSymbolResolver() {
    refresh(true);
}

void DriverSymbolResolver::refresh(bool force) const {
    std::lock_guard<std::mutex> lock(refresh_mutex_);
    refresh_locked(force);
}

void DriverSymbolResolver::refresh_locked(bool force) const {
    const uint64_t now_qpc = get_current_qpc();
    const uint64_t qpc_freq = get_qpc_frequency();
    if (!force) {
        const uint64_t last = last_refresh_qpc_.load(std::memory_order_relaxed);
        if (last > 0 && now_qpc >= last &&
            qpc_delta_to_ms(now_qpc - last, qpc_freq) < privilege_tuning::DRIVER_REFRESH_RATE_LIMIT_MS) {
            return; // Rate-limit: avoid spamming EnumDeviceDrivers more than once per 5 seconds
        }
    }
    DWORD cb_needed = 0;
    std::vector<LPVOID> drivers(1024);

    while (true) {
        if (!EnumDeviceDrivers(drivers.data(), static_cast<DWORD>(drivers.size() * sizeof(LPVOID)), &cb_needed)) {
            return;
        }

        const size_t num_drivers = cb_needed / sizeof(LPVOID);
        if (num_drivers <= drivers.size()) {
            drivers.resize(num_drivers);
            break;
        }
        drivers.resize(num_drivers * 2);
    }

    auto new_drivers = std::make_shared<std::vector<DriverEntry>>();
    new_drivers->reserve(drivers.size());
    wchar_t base_name[MAX_PATH];
    for (LPVOID drv : drivers) {
        if (drv && GetDeviceDriverBaseNameW(drv, base_name, static_cast<DWORD>(sizeof(base_name) / sizeof(wchar_t)))) {
            DriverEntry entry;
            entry.base_address = reinterpret_cast<uint64_t>(drv);
            entry.name = utf16_to_utf8(base_name);
            new_drivers->push_back(std::move(entry));
        }
    }

    // Sort descending by base address for binary search
    std::sort(new_drivers->begin(), new_drivers->end(), [](const DriverEntry& a, const DriverEntry& b) {
        return a.base_address > b.base_address;
    });

    drivers_.store(new_drivers, std::memory_order_release);
    last_refresh_qpc_.store(now_qpc, std::memory_order_relaxed);
}

std::string DriverSymbolResolver::resolve_driver_name_in_table(
    uint64_t routine_address,
    const std::vector<DriverEntry>& descending_drivers)
{
    if (routine_address == 0 || descending_drivers.empty()) {
        return {};
    }
    auto it = std::lower_bound(
        descending_drivers.begin(), descending_drivers.end(), routine_address,
        [](const DriverEntry& entry, uint64_t addr) {
            return entry.base_address > addr;
        }
    );
    if (it != descending_drivers.end()) {
        const size_t index = std::distance(descending_drivers.begin(), it);
        constexpr uint64_t MAX_DRIVER_SPAN = privilege_tuning::MAX_DRIVER_SPAN_BYTES; // 128 MB max driver text span
        const uint64_t span_cap = (it->base_address <= UINT64_MAX - MAX_DRIVER_SPAN)
            ? (it->base_address + MAX_DRIVER_SPAN)
            : UINT64_MAX;
        const uint64_t upper_bound = (index > 0)
            ? std::min(descending_drivers[index - 1].base_address, span_cap)
            : span_cap;
        if (routine_address >= it->base_address && routine_address < upper_bound) {
            return it->name;
        }
    }
    return {};
}

std::string DriverSymbolResolver::resolve_driver_name(uint64_t routine_address) const {
    if (routine_address == 0) {
        return "unknown_module";
    }

    auto lookup_in_current = [routine_address](const std::vector<DriverEntry>& drivers) -> std::string {
        return resolve_driver_name_in_table(routine_address, drivers);
    };

    auto current_drivers = drivers_.load(std::memory_order_acquire);
    if (current_drivers) {
        std::string name = lookup_in_current(*current_drivers);
        if (!name.empty()) {
            return name;
        }
    }

    // Cache miss / newly loaded driver: double-checked locking with single-threaded rate-limited refresh
    std::lock_guard<std::mutex> lock(refresh_mutex_);
    current_drivers = drivers_.load(std::memory_order_acquire);
    if (current_drivers) {
        std::string name = lookup_in_current(*current_drivers);
        if (!name.empty()) {
            return name;
        }
    }

    const uint64_t now_qpc = get_current_qpc();
    const uint64_t qpc_freq = get_qpc_frequency();
    const uint64_t last = last_refresh_qpc_.load(std::memory_order_relaxed);
    if (last == 0 || (now_qpc >= last && qpc_delta_to_ms(now_qpc - last, qpc_freq) >= privilege_tuning::DRIVER_REFRESH_FALLBACK_MS)) {
        refresh_locked(true);
        current_drivers = drivers_.load(std::memory_order_acquire);
        if (current_drivers) {
            std::string name = lookup_in_current(*current_drivers);
            if (!name.empty()) {
                return name;
            }
        }
    }

    return "unknown_kernel_address";
}

static bool query_process_image_path_w(HANDLE h_proc, std::wstring& out_path) {
    if (!h_proc) return false;
    DWORD cap = MAX_PATH;
    constexpr DWORD MAX_WIN32_PATH_CAP = 32768;
    std::wstring buf(cap, L'\0');
    while (true) {
        DWORD size = cap;
        if (QueryFullProcessImageNameW(h_proc, 0, buf.data(), &size)) {
            buf.resize(size);
            out_path = std::move(buf);
            return true;
        }
        if (GetLastError() != ERROR_INSUFFICIENT_BUFFER || cap >= MAX_WIN32_PATH_CAP) {
            return false;
        }
        cap = (cap <= MAX_WIN32_PATH_CAP / 2) ? (cap * 2) : MAX_WIN32_PATH_CAP;
        buf.resize(cap);
    }
}

struct CachedProcessName {
    std::string name;
    std::chrono::steady_clock::time_point cached_at;
};

struct SnapshotGuard {
    HANDLE h;
    ~SnapshotGuard() { if (h && h != INVALID_HANDLE_VALUE) CloseHandle(h); }
};

std::string get_process_name_by_pid(uint32_t pid) {
    if (pid == 0) return "System Idle";
    if (pid == 4) return "System";

    static std::unordered_map<uint32_t, CachedProcessName> cache;
    static std::mutex cache_mutex;

    const auto now = std::chrono::steady_clock::now();

    {
        std::lock_guard<std::mutex> lock(cache_mutex);
        auto it = cache.find(pid);
        if (it != cache.end()) {
            if (std::chrono::duration_cast<std::chrono::seconds>(now - it->second.cached_at).count() < privilege_tuning::PROCESS_NAME_TTL_SEC) {
                return it->second.name;
            }
        }
    }

    std::string name = "PID_" + std::to_string(pid);
    bool resolved = false;
    HANDLE raw_proc = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (raw_proc) {
        SnapshotGuard proc_guard{ raw_proc };
        std::wstring full_str;
        if (query_process_image_path_w(raw_proc, full_str)) {
            const size_t slash_pos = full_str.find_last_of(L"\\/");
            std::wstring exe_wstr = (slash_pos != std::wstring::npos) ? full_str.substr(slash_pos + 1) : full_str;
            std::string exe_utf8 = utf16_to_utf8(exe_wstr);
            if (!exe_utf8.empty()) {
                name = std::move(exe_utf8);
                resolved = true;
            }
        }
    }

    // Fallback for PPL / anti-cheat / system processes (e.g., dwm.exe, MsMpEng.exe)
    // where OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION) is denied.
    if (!resolved) {
        HANDLE raw_snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
        if (raw_snapshot != INVALID_HANDLE_VALUE) {
            SnapshotGuard snapshot_guard{ raw_snapshot };
            PROCESSENTRY32W pe{};
            pe.dwSize = sizeof(PROCESSENTRY32W);
            if (Process32FirstW(raw_snapshot, &pe)) {
                do {
                    if (pe.th32ProcessID == pid) {
                        std::string exe_utf8 = utf16_to_utf8(pe.szExeFile);
                        if (!exe_utf8.empty()) {
                            name = std::move(exe_utf8);
                        }
                        break;
                    }
                } while (Process32NextW(raw_snapshot, &pe));
            }
        }
    }

    {
        std::lock_guard<std::mutex> lock(cache_mutex);
        if (cache.size() >= privilege_tuning::PROCESS_NAME_CACHE_CAPACITY) {
            // Evict stale entries older than 15s
            for (auto it = cache.begin(); it != cache.end(); ) {
                if (std::chrono::duration_cast<std::chrono::seconds>(now - it->second.cached_at).count() > privilege_tuning::PROCESS_NAME_STALE_SEC) {
                    it = cache.erase(it);
                } else {
                    ++it;
                }
            }
            // If still full, prune the oldest 128 entries (25%) instead of nuking the entire cache
            if (cache.size() >= privilege_tuning::PROCESS_NAME_CACHE_CAPACITY) {
                std::vector<std::pair<uint32_t, std::chrono::steady_clock::time_point>> entries;
                entries.reserve(cache.size());
                for (const auto& [entry_pid, item] : cache) {
                    entries.emplace_back(entry_pid, item.cached_at);
                }
                std::sort(entries.begin(), entries.end(), [](const auto& a, const auto& b) {
                    return a.second < b.second;
                });
                for (size_t i = 0; i < privilege_tuning::PROCESS_NAME_PRUNE_COUNT && i < entries.size(); ++i) {
                    cache.erase(entries[i].first);
                }
            }
        }
        cache[pid] = { name, now };
    }
    return name;
}

static bool contains_case_insensitive_w(std::wstring_view haystack, std::wstring_view needle) {
    if (needle.empty()) return true;
    if (haystack.size() < needle.size()) return false;
    auto it = std::search(
        haystack.begin(), haystack.end(),
        needle.begin(), needle.end(),
        [](wchar_t ch1, wchar_t ch2) {
            return std::towlower(ch1) == std::towlower(ch2);
        }
    );
    return (it != haystack.end());
}

enum class ResolveMatchTier : uint8_t {
    NONE = 0,
    EXACT = 1,
    PREFIX = 2,
    SUBSTRING = 3
};

struct ProcessResolveCacheEntry {
    uint32_t pid{0};
    ResolveMatchTier tier{ResolveMatchTier::NONE};
    std::chrono::steady_clock::time_point cached_at;
};

uint32_t resolve_process_name_to_pid(const std::string& process_name) {
    if (process_name.empty()) return 0;
    // Slice filename directly on UTF-8 bytes to avoid Windows ANSI code-page conversion via std::filesystem::path.
    const size_t sep = process_name.find_last_of("/\\:");
    std::string clean_name = (sep != std::string::npos) ? process_name.substr(sep + 1) : process_name;
    if (clean_name.empty()) clean_name = process_name;

    static std::unordered_map<std::string, ProcessResolveCacheEntry> s_resolve_cache;
    static std::mutex s_resolve_mutex;

    const auto now = std::chrono::steady_clock::now();
    const std::wstring target_wname = utf8_to_utf16(clean_name);
    if (target_wname.empty()) {
        return 0;
    }
    const bool has_exe_ext = (clean_name.length() >= 4 && _stricmp(clean_name.c_str() + clean_name.length() - 4, ".exe") == 0);

    std::string cache_key = clean_name;
    std::transform(cache_key.begin(), cache_key.end(), cache_key.begin(), [](unsigned char c) {
        return static_cast<char>(std::tolower(c));
    });

    bool has_cached = false;
    ProcessResolveCacheEntry cached_entry{};
    {
        std::lock_guard<std::mutex> lock(s_resolve_mutex);
        auto it = s_resolve_cache.find(cache_key);
        if (it != s_resolve_cache.end()) {
            has_cached = true;
            cached_entry = it->second;
        }
    }

    if (has_cached) {
        const auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(now - cached_entry.cached_at).count();
        if (cached_entry.pid != 0) {
            const bool fuzzy_expired = (cached_entry.tier != ResolveMatchTier::EXACT && elapsed_ms >= 1000);
            if (!fuzzy_expired) {
                HANDLE raw_proc = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE, FALSE, cached_entry.pid);
                if (raw_proc) {
                    SnapshotGuard proc_guard{ raw_proc };
                    if (WaitForSingleObject(raw_proc, 0) == WAIT_TIMEOUT) {
                        std::wstring path_str;
                        if (query_process_image_path_w(raw_proc, path_str)) {
                            size_t slash = path_str.find_last_of(L"\\/");
                            std::wstring exe_name = (slash != std::wstring::npos) ? path_str.substr(slash + 1) : path_str;
                            bool tier_matched = false;
                            switch (cached_entry.tier) {
                                case ResolveMatchTier::EXACT:
                                    tier_matched = matches_process_name(utf16_to_utf8(exe_name), clean_name);
                                    break;
                                case ResolveMatchTier::PREFIX:
                                    tier_matched = !has_exe_ext &&
                                        _wcsnicmp(exe_name.c_str(), target_wname.c_str(), target_wname.length()) == 0;
                                    break;
                                case ResolveMatchTier::SUBSTRING:
                                    tier_matched = contains_case_insensitive_w(exe_name, target_wname);
                                    break;
                                case ResolveMatchTier::NONE:
                                default:
                                    break;
                            }
                            if (tier_matched) {
                                if (cached_entry.tier == ResolveMatchTier::EXACT) {
                                    std::lock_guard<std::mutex> lock(s_resolve_mutex);
                                    auto it = s_resolve_cache.find(cache_key);
                                    if (it != s_resolve_cache.end() &&
                                        it->second.pid == cached_entry.pid &&
                                        it->second.tier == cached_entry.tier) {
                                        it->second.cached_at = now;
                                    }
                                }
                                return cached_entry.pid;
                            }
                        }
                    }
                }
            }
        } else {
            if (elapsed_ms < privilege_tuning::PID_RESOLVE_NEGATIVE_TTL_MS) {
                return 0; // Short negative cache TTL
            }
        }
    }

    HANDLE raw_snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (raw_snapshot == INVALID_HANDLE_VALUE) {
        return 0;
    }
    SnapshotGuard snapshot_guard{ raw_snapshot };

    PROCESSENTRY32W pe{};
    pe.dwSize = sizeof(PROCESSENTRY32W);

    if (!Process32FirstW(raw_snapshot, &pe)) {
        return 0;
    }

    struct ProcessCandidate {
        DWORD pid;
        std::wstring exe_name;
    };
    std::vector<ProcessCandidate> candidates;

    uint32_t resolved_pid = 0;
    ResolveMatchTier resolved_tier = ResolveMatchTier::NONE;

    // Pass 1: Iterate snapshot and test exact/normalized match immediately
    do {
        if (pe.th32ProcessID == 0 || pe.th32ProcessID == 4 || pe.cntThreads == 0) continue;

        if (matches_process_name(utf16_to_utf8(pe.szExeFile), clean_name)) {
            resolved_pid = pe.th32ProcessID;
            resolved_tier = ResolveMatchTier::EXACT;
            break;
        }

        candidates.push_back({ pe.th32ProcessID, pe.szExeFile });
    } while (Process32NextW(raw_snapshot, &pe));

    if (resolved_pid == 0 && !has_exe_ext) {
        // Pass 2: Prefix match ranking fallback on in-memory candidates (only when .exe was not explicitly specified)
        std::vector<ProcessCandidate> prefix_matches;
        for (const auto& cand : candidates) {
            if (_wcsnicmp(cand.exe_name.c_str(), target_wname.c_str(), target_wname.length()) == 0) {
                prefix_matches.push_back(cand);
            }
        }
        if (!prefix_matches.empty()) {
            std::sort(prefix_matches.begin(), prefix_matches.end(), [](const ProcessCandidate& a, const ProcessCandidate& b) {
                if (a.exe_name.length() != b.exe_name.length()) {
                    return a.exe_name.length() < b.exe_name.length(); // Prefer shortest name (e.g. Game.exe over GameLauncher.exe)
                }
                return a.pid < b.pid; // Deterministic total ordering: lowest PID
            });
            resolved_pid = prefix_matches.front().pid;
            resolved_tier = ResolveMatchTier::PREFIX;
        }
    }

    if (resolved_pid == 0) {
        // Pass 3: General substring match fallback on in-memory candidates
        std::vector<ProcessCandidate> substr_matches;
        for (const auto& cand : candidates) {
            if (contains_case_insensitive_w(cand.exe_name, target_wname)) {
                substr_matches.push_back(cand);
            }
        }
        if (!substr_matches.empty()) {
            std::sort(substr_matches.begin(), substr_matches.end(), [](const ProcessCandidate& a, const ProcessCandidate& b) {
                if (a.exe_name.length() != b.exe_name.length()) {
                    return a.exe_name.length() < b.exe_name.length();
                }
                return a.pid < b.pid;
            });
            resolved_pid = substr_matches.front().pid;
            resolved_tier = ResolveMatchTier::SUBSTRING;
        }
    }

    {
        std::lock_guard<std::mutex> lock(s_resolve_mutex);
        if (s_resolve_cache.size() >= privilege_tuning::PID_RESOLVE_CACHE_CAPACITY) {
            for (auto it = s_resolve_cache.begin(); it != s_resolve_cache.end();) {
                if ((now - it->second.cached_at) > std::chrono::milliseconds(privilege_tuning::PID_RESOLVE_CACHE_STALE_MS)) {
                    it = s_resolve_cache.erase(it);
                } else {
                    ++it;
                }
            }
            if (s_resolve_cache.size() >= privilege_tuning::PID_RESOLVE_CACHE_CAPACITY) {
                std::vector<std::pair<std::string, std::chrono::steady_clock::time_point>> entries;
                entries.reserve(s_resolve_cache.size());
                for (const auto& [name_key, item] : s_resolve_cache) {
                    entries.emplace_back(name_key, item.cached_at);
                }
                std::sort(entries.begin(), entries.end(), [](const auto& a, const auto& b) {
                    return a.second < b.second;
                });
                for (size_t i = 0; i < (privilege_tuning::PID_RESOLVE_CACHE_CAPACITY / 4) && i < entries.size(); ++i) {
                    s_resolve_cache.erase(entries[i].first);
                }
            }
        }
        s_resolve_cache[cache_key] = { resolved_pid, resolved_tier, now };
    }

    return resolved_pid;
}

void rotate_directory_by_prefix(
    const std::filesystem::path& dir,
    const std::string& filename_prefix,
    const std::string& extension,
    size_t max_count,
    const std::filesystem::path& exclude_path
) {
    const std::wstring prefix_w = utf8_to_utf16(filename_prefix);
    const std::wstring ext_w = utf8_to_utf16(extension);
    if ((!filename_prefix.empty() && prefix_w.empty()) || (!extension.empty() && ext_w.empty())) {
        return;
    }

    std::error_code dir_ec;
    std::filesystem::path excl_canon;
    if (!exclude_path.empty()) {
        excl_canon = std::filesystem::weakly_canonical(exclude_path, dir_ec);
        if (dir_ec) {
            dir_ec.clear();
            excl_canon = exclude_path.filename();
        }
    }

    struct EntryInfo {
        std::filesystem::path path;
        std::filesystem::file_time_type mtime;
        bool is_excluded{false};
    };
    std::vector<EntryInfo> entries;
    std::filesystem::directory_iterator it(dir, dir_ec);
    const std::filesystem::directory_iterator end;
    for (; !dir_ec && it != end; it.increment(dir_ec)) {
        std::error_code ec;
        if (it->is_regular_file(ec) && !ec && it->path().extension().native() == ext_w) {
            const std::wstring fname_native = it->path().filename().native();
            if (fname_native.rfind(prefix_w, 0) == 0) {
                auto mtime = it->last_write_time(ec);
                if (!ec) {
                    bool is_excl = false;
                    if (!exclude_path.empty()) {
                        std::error_code eq_ec;
                        const auto cand_canon = std::filesystem::weakly_canonical(it->path(), eq_ec);
                        if (!eq_ec) {
                            is_excl = (cand_canon == excl_canon);
                        } else {
                            is_excl = (it->path().filename() == exclude_path.filename());
                        }
                    }
                    entries.push_back({it->path(), mtime, is_excl});
                }
            }
        }
    }
    if (entries.size() > max_count) {
        std::sort(entries.begin(), entries.end(), [](const EntryInfo& a, const EntryInfo& b) {
            if (a.mtime != b.mtime) return a.mtime < b.mtime;
            return a.path.filename() < b.path.filename();
        });
        size_t to_remove = entries.size() - max_count;
        for (size_t i = 0; i < entries.size() && to_remove > 0; ++i) {
            if (entries[i].is_excluded) {
                continue;
            }
            std::filesystem::remove(entries[i].path, dir_ec);
            --to_remove;
        }
    }
}

DisplayRefreshInfo query_display_refresh_info(uint32_t target_pid) noexcept {
    DisplayRefreshInfo info{};
    info.refresh_rate_hz = 60.0;
    info.vblank_interval_ms = DEFAULT_60HZ_VBLANK_MS;
    info.query_succeeded = false;

    auto query_monitor = [](HMONITOR hmon, DisplayRefreshInfo& out_info) noexcept -> bool {
        if (!hmon) return false;
        MONITORINFOEXW mi{};
        mi.cbSize = sizeof(mi);
        if (GetMonitorInfoW(hmon, &mi)) {
            DEVMODEW dm{};
            dm.dmSize = sizeof(dm);
            if (EnumDisplaySettingsW(mi.szDevice, ENUM_CURRENT_SETTINGS, &dm) && dm.dmDisplayFrequency > 1) {
                out_info.refresh_rate_hz = static_cast<double>(dm.dmDisplayFrequency);
                out_info.vblank_interval_ms = 1000.0 / static_cast<double>(dm.dmDisplayFrequency);
                out_info.query_succeeded = true;
                return true;
            }
        }
        return false;
    };

    if (target_pid != 0) {
        // 1. Fullscreen-exclusive / active foreground check
        HWND fg = GetForegroundWindow();
        if (fg != nullptr) {
            DWORD fg_pid = 0;
            GetWindowThreadProcessId(fg, &fg_pid);
            if (fg_pid == target_pid) {
                HMONITOR hmon = MonitorFromWindow(fg, MONITOR_DEFAULTTONEAREST);
                if (query_monitor(hmon, info)) {
                    return info;
                }
            }
        }

        // 2. Top-level window enumeration for target process
        struct WindowSearchContext {
            DWORD pid{0};
            HWND found_hwnd{nullptr};
        };
        WindowSearchContext ctx{ target_pid, nullptr };
        EnumWindows([](HWND hwnd, LPARAM lParam) -> BOOL {
            auto* pctx = reinterpret_cast<WindowSearchContext*>(lParam);
            DWORD wnd_pid = 0;
            GetWindowThreadProcessId(hwnd, &wnd_pid);
            if (wnd_pid == pctx->pid && IsWindowVisible(hwnd)) {
                pctx->found_hwnd = hwnd;
                return FALSE; // Found visible top-level window, stop enumeration
            }
            return TRUE;
        }, reinterpret_cast<LPARAM>(&ctx));

        if (ctx.found_hwnd != nullptr) {
            HMONITOR hmon = MonitorFromWindow(ctx.found_hwnd, MONITOR_DEFAULTTONEAREST);
            if (query_monitor(hmon, info)) {
                return info;
            }
        }
    }

    // 3. Desktop primary monitor fallback
    HMONITOR hmon_desktop = MonitorFromWindow(GetDesktopWindow(), MONITOR_DEFAULTTOPRIMARY);
    if (query_monitor(hmon_desktop, info)) {
        return info;
    }

    return info;
}

std::string get_current_username() {
#ifdef _WIN32
    static const std::string cached_user = []() -> std::string {
        wchar_t buf[257]{};
        DWORD size = 257;
        if (GetUserNameW(buf, &size) && size > 1) {
            int needed = WideCharToMultiByte(CP_UTF8, 0, buf, size - 1, nullptr, 0, nullptr, nullptr);
            if (needed > 0) {
                std::string u(needed, 0);
                WideCharToMultiByte(CP_UTF8, 0, buf, size - 1, u.data(), needed, nullptr, nullptr);
                return u;
            }
        }
        return {};
    }();
    return cached_user;
#else
    return {};
#endif
}

std::string redact_unicode_username_utf8(std::string_view text, std::string_view username) {
    if (text.empty() || username.empty()) {
        return std::string(text);
    }
#ifdef _WIN32
    const std::wstring wtext = utf8_to_utf16(text);
    const std::wstring wuser = utf8_to_utf16(username);
    if (wtext.empty() || wuser.size() < 4) {
        return std::string(text);
    }
    auto lower_invariant = [](const std::wstring& in) -> std::wstring {
        if (in.empty()) return {};
        const int needed = LCMapStringEx(
            LOCALE_NAME_INVARIANT, LCMAP_LOWERCASE,
            in.data(), static_cast<int>(in.size()),
            nullptr, 0, nullptr, nullptr, 0);
        if (needed <= 0) return in;
        std::wstring out(static_cast<size_t>(needed), L'\0');
        const int written = LCMapStringEx(
            LOCALE_NAME_INVARIANT, LCMAP_LOWERCASE,
            in.data(), static_cast<int>(in.size()),
            out.data(), needed, nullptr, nullptr, 0);
        if (written <= 0) return in;
        out.resize(static_cast<size_t>(written));
        return out;
    };
    const std::wstring wtext_low = lower_invariant(wtext);
    const std::wstring wuser_low = lower_invariant(wuser);
    if (wtext_low.size() != wtext.size() || wuser_low.empty()) {
        return std::string(text);
    }
    std::vector<WORD> ctypes(wtext.size(), 0);
    if (!GetStringTypeW(CT_CTYPE1, wtext.data(), static_cast<int>(wtext.size()), ctypes.data())) {
        return std::string(text);
    }
    auto is_word_char = [&](size_t idx) -> bool {
        return (ctypes[idx] & (C1_ALPHA | C1_DIGIT)) != 0;
    };
    std::wstring out;
    out.reserve(wtext.size());
    size_t i = 0;
    while (i < wtext.size()) {
        if (i + wuser_low.size() <= wtext_low.size() &&
            wtext_low.compare(i, wuser_low.size(), wuser_low) == 0) {
            const bool prev_ok = (i == 0 || !is_word_char(i - 1));
            const bool next_ok = (i + wuser_low.size() >= wtext.size() || !is_word_char(i + wuser_low.size()));
            if (prev_ok && next_ok) {
                out.append(L"REDACTED");
                i += wuser_low.size();
                continue;
            }
        }
        out.push_back(wtext[i]);
        ++i;
    }
    return utf16_to_utf8(out);
#else
    return std::string(text);
#endif
}

} // namespace stuttometer
