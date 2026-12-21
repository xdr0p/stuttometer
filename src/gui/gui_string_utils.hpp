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

} // namespace stuttometer::gui
