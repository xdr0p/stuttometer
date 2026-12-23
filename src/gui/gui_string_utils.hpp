#pragma once

#include <windows.h>
#include <cstdarg>
#include <cstddef>
#include <cwchar>
#include <string>
#include <string_view>

#include "stuttometer/privilege_utils.hpp"
#include "stuttometer/internal/i18n.hpp"

#include <initializer_list>
#include <utility>

namespace stuttometer::gui {

// Replace every occurrence of `token` in `text` with `value`.
inline void replace_all(std::wstring& text, std::wstring_view token, std::wstring_view value) {
    if (token.empty()) return;
    size_t pos = 0;
    while ((pos = text.find(token, pos)) != std::wstring::npos) {
        text.replace(pos, token.size(), value);
        pos += value.size();
    }
}

// Translate `key` and substitute `{placeholder}` tokens with the supplied values.
inline std::wstring tr_format(
    std::string_view key,
    std::initializer_list<std::pair<std::wstring_view, std::wstring_view>> args)
{
    std::wstring out = i18n::t(key);
    for (const auto& [token, value] : args) {
        replace_all(out, token, value);
    }
    return out;
}

// Build a Win32 file-dialog filter string (double-NUL terminated) from a
// localized template where filter entries are separated by '|'.
inline std::wstring tr_dialog_filter(std::string_view key) {
    std::wstring filter = i18n::t(key);
    for (wchar_t& ch : filter) {
        if (ch == L'|') {
            ch = L'\0';
        }
    }
    filter.push_back(L'\0');
    return filter;
}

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
