#pragma once

#include <windows.h>
#include <cstdarg>
#include <cstddef>
#include <cwchar>
#include <string>
#include <string_view>

#include "stuttometer/privilege_utils.hpp"

namespace stuttometer::gui {

// Stack-buffer wide-string formatting. Zero heap allocation for short strings.
// Returns character count written (excluding NUL), or 0 on failure.
template <std::size_t N>
inline int wfmt(wchar_t (&buf)[N], const wchar_t* fmt, ...) noexcept {
    if constexpr (N == 0) {
        return 0;
    }
    va_list args;
    va_start(args, fmt);
    const int n = _vsnwprintf_s(buf, N, _TRUNCATE, fmt, args);
    va_end(args);
    if (n >= 0) {
        return n;
    }
    return static_cast<int>(wcsnlen(buf, N - 1));
}

// Centralized UTF-8 to UTF-16 wide string conversion.
// Forwards to stuttometer::utf8_to_utf16.
inline std::wstring utf8_to_wide(std::string_view utf8) {
    return stuttometer::utf8_to_utf16(utf8);
}

// Parses UTC timestamp strings ("YYYY-MM-DDTHH:MM:SS[.mmm]Z" or "YYYY-MM-DD HH:MM:SS UTC") into SYSTEMTIME.
inline bool parse_utc_timestamp_to_systemtime(std::string_view ts, SYSTEMTIME& out_utc) noexcept {
    if (ts.size() < 19) return false;
    auto parse_digits = [&](size_t pos, size_t count, WORD& out) noexcept -> bool {
        if (pos + count > ts.size()) return false;
        unsigned val = 0;
        for (size_t i = 0; i < count; ++i) {
            const char ch = ts[pos + i];
            if (ch < '0' || ch > '9') return false;
            val = val * 10u + static_cast<unsigned>(ch - '0');
        }
        out = static_cast<WORD>(val);
        return true;
    };

    WORD year = 0, month = 0, day = 0, hour = 0, minute = 0, second = 0, ms = 0;
    if (ts[4] != '-' || ts[7] != '-' || (ts[10] != 'T' && ts[10] != ' ') ||
        ts[13] != ':' || ts[16] != ':') {
        return false;
    }
    if (!parse_digits(0, 4, year) || !parse_digits(5, 2, month) || !parse_digits(8, 2, day) ||
        !parse_digits(11, 2, hour) || !parse_digits(14, 2, minute) || !parse_digits(17, 2, second)) {
        return false;
    }
    if (year < 1601 || month < 1 || month > 12 || day < 1 || day > 31 ||
        hour > 23 || minute > 59 || second > 59) {
        return false;
    }

    size_t pos = 19;
    if (pos < ts.size() && ts[pos] == '.') {
        ++pos;
        size_t digits = 0;
        unsigned frac = 0;
        while (pos < ts.size() && ts[pos] >= '0' && ts[pos] <= '9') {
            if (digits < 3) {
                frac = frac * 10u + static_cast<unsigned>(ts[pos] - '0');
            }
            ++digits;
            ++pos;
        }
        if (digits == 0) return false;
        while (digits < 3) {
            frac *= 10u;
            ++digits;
        }
        ms = static_cast<WORD>(frac);
    }

    // Must terminate with Z / UTC suffix (or exact end of 19-char UTC timestamp)
    const std::string_view tail = ts.substr(pos);
    if (!tail.empty() && tail != "Z" && tail != "z" && tail != " UTC" && tail != "UTC") {
        return false;
    }

    SYSTEMTIME st{};
    st.wYear = year;
    st.wMonth = month;
    st.wDay = day;
    st.wHour = hour;
    st.wMinute = minute;
    st.wSecond = second;
    st.wMilliseconds = ms;

    FILETIME ft{};
    if (!SystemTimeToFileTime(&st, &ft)) return false;
    out_utc = st;
    return true;
}

// Formats a UTC timestamp string into local machine time (falls back to raw wide string if unparseable).
inline std::wstring format_utc_to_local_time(std::string_view ts) {
    SYSTEMTIME utc{};
    if (!parse_utc_timestamp_to_systemtime(ts, utc)) {
        return utf8_to_wide(ts);
    }
    SYSTEMTIME local{};
    if (!SystemTimeToTzSpecificLocalTime(nullptr, &utc, &local)) {
        return utf8_to_wide(ts);
    }
    wchar_t time_buf[64]{};
    const int n = GetTimeFormatEx(LOCALE_NAME_USER_DEFAULT, 0, &local, nullptr, time_buf, static_cast<int>(std::size(time_buf)));
    if (n <= 0) {
        return utf8_to_wide(ts);
    }
    return std::wstring(time_buf);
}

// Formats a UTC timestamp string into local machine date + time (falls back to raw wide string if unparseable).
inline std::wstring format_utc_to_local_datetime(std::string_view ts) {
    SYSTEMTIME utc{};
    if (!parse_utc_timestamp_to_systemtime(ts, utc)) {
        return utf8_to_wide(ts);
    }
    SYSTEMTIME local{};
    if (!SystemTimeToTzSpecificLocalTime(nullptr, &utc, &local)) {
        return utf8_to_wide(ts);
    }
    wchar_t date_buf[64]{};
    wchar_t time_buf[64]{};
    const int nd = GetDateFormatEx(LOCALE_NAME_USER_DEFAULT, DATE_SHORTDATE, &local, nullptr, date_buf, static_cast<int>(std::size(date_buf)), nullptr);
    const int nt = GetTimeFormatEx(LOCALE_NAME_USER_DEFAULT, 0, &local, nullptr, time_buf, static_cast<int>(std::size(time_buf)));
    if (nd <= 0 || nt <= 0) {
        return utf8_to_wide(ts);
    }
    return std::wstring(date_buf) + L" " + std::wstring(time_buf);
}

} // namespace stuttometer::gui
