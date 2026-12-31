#pragma once

#include <string>
#include <cstdint>
#include <cmath>
#include <vector>
#include <memory>
#include <atomic>
#include <mutex>
#include <filesystem>
#include "constants.hpp"

namespace stuttometer {

namespace privilege_tuning {
    inline constexpr size_t   PROCESS_NAME_CACHE_CAPACITY   = 512;
    inline constexpr int      PROCESS_NAME_STALE_SEC        = 15;
    inline constexpr size_t   PROCESS_NAME_PRUNE_COUNT      = 128;
    inline constexpr int      PROCESS_NAME_TTL_SEC          = 3;
    inline constexpr size_t   PID_RESOLVE_CACHE_CAPACITY    = 64;
    inline constexpr int      PID_RESOLVE_CACHE_STALE_MS    = 2000;
    inline constexpr int      PID_RESOLVE_NEGATIVE_TTL_MS   = 250;
    inline constexpr double   DRIVER_REFRESH_RATE_LIMIT_MS  = 5000.0;  // rate limit inside refresh()
    inline constexpr double   DRIVER_REFRESH_FALLBACK_MS    = 3000.0;  // force-refresh threshold in resolve_driver_name
    inline constexpr uint64_t MAX_DRIVER_SPAN_BYTES         = 128ULL * 1024 * 1024;
}

// Check if current process has Administrator elevation
bool is_running_as_admin();

// Returns human-readable OS build string (e.g., "Windows 10.0.26200")
std::string get_os_build_string();

// Check and enable SeSystemprofilePrivilege for kernel ETW tracing
bool enable_system_profile_privilege(uint32_t* out_err = nullptr);

// Detect loaded kernel anti-cheat driver basename hint (empty if none detected).
// Called only on elevated ERROR_ACCESS_DENIED paths.
std::string detect_loaded_anticheat_driver_hint();

// Validate Windows OS version is Windows 10/11 x64 (build >= 19041)
bool is_supported_windows_build();

// Display refresh rate and physical vblank cadence query
struct DisplayRefreshInfo {
    double refresh_rate_hz{60.0};
    double vblank_interval_ms{DEFAULT_60HZ_VBLANK_MS};
    bool query_succeeded{false};
};
[[nodiscard]] DisplayRefreshInfo query_display_refresh_info(uint32_t target_pid = 0) noexcept;

// High-resolution QPC helpers
uint64_t get_qpc_frequency();
uint64_t get_current_qpc();
double qpc_delta_to_ms(uint64_t delta_qpc, uint64_t qpc_freq);
double qpc_delta_to_us(uint64_t delta_qpc, uint64_t qpc_freq);
uint64_t ms_to_qpc_delta(double ms, uint64_t qpc_freq);

// Saturating double-to-unsigned conversions (NaN/negative -> 0, overflow/+inf -> max).
[[nodiscard]] inline uint32_t saturating_double_to_u32(double v) noexcept {
    if (std::isnan(v) || v <= 0.0) {
        return 0;
    }
    constexpr double kMaxU32 = static_cast<double>(UINT32_MAX);
    if (v >= kMaxU32) {
        return UINT32_MAX;
    }
    return static_cast<uint32_t>(v);
}

[[nodiscard]] inline uint64_t saturating_double_to_u64(double v) noexcept {
    if (std::isnan(v) || v <= 0.0) {
        return 0;
    }
    // 2^64 exact IEEE-754 double; avoids static_cast<double>(UINT64_MAX) rounding up to 2^64.
    constexpr double kTwoPow64 = 18446744073709551616.0;
    if (v >= kTwoPow64) {
        return UINT64_MAX;
    }
    return static_cast<uint64_t>(v);
}

// Kernel driver address to module name resolver
class DriverSymbolResolver {
public:
    struct DriverEntry {
        uint64_t base_address{0};
        std::string name;
    };

    DriverSymbolResolver();
    ~DriverSymbolResolver() = default;

    void refresh(bool force = false) const;
    std::string resolve_driver_name(uint64_t routine_address) const;
    static std::string resolve_driver_name_in_table(
        uint64_t routine_address,
        const std::vector<DriverEntry>& descending_drivers
    );

private:
    void refresh_locked(bool force) const;

    mutable std::mutex refresh_mutex_;
    mutable std::atomic<std::shared_ptr<const std::vector<DriverEntry>>> drivers_{nullptr};
    mutable std::atomic<uint64_t> last_refresh_qpc_{0};
};

// String helpers
bool equals_case_insensitive(std::string_view a, std::string_view b) noexcept;
bool matches_process_name(std::string_view actual, std::string_view target) noexcept;
std::string utf16_to_utf8(std::wstring_view wstr);
std::wstring utf8_to_utf16(std::string_view str);
[[nodiscard]] std::string get_current_username();
[[nodiscard]] std::string redact_unicode_username_utf8(std::string_view text, std::string_view username);

// Process ID to process name resolver with TTL cache
std::string get_process_name_by_pid(uint32_t pid);

// Process name to Process ID resolver
uint32_t resolve_process_name_to_pid(const std::string& process_name);

// Retains up to max_count most recent files matching filename_prefix and extension in dir
void rotate_directory_by_prefix(
    const std::filesystem::path& dir,
    const std::string& filename_prefix,
    const std::string& extension,
    size_t max_count,
    const std::filesystem::path& exclude_path = {}
);

} // namespace stuttometer
