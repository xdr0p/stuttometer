#pragma once

#include <string>
#include <string_view>
#include <vector>

namespace stuttometer::i18n {

// Set the active UI language by ISO 639-1 code ("en", "ru", etc.).
// Returns true if the language is supported and was activated.
bool set_language(std::string_view lang);

// Get the currently active language code (e.g. "en", "ru").
std::string_view current_language() noexcept;

// Translate a string key to the active language.
// Falls back to English if the key or language translation is missing.
// Returns a wide string (copy) valid for the caller's use.
std::wstring t(std::string_view key);

// Return all supported language codes.
std::vector<std::string> supported_languages();

// Detect system UI language (Win32 GetUserDefaultUILanguage).
// Returns "ru" for Russian, "en" for everything else (safe fallback).
std::string detect_system_language() noexcept;

} // namespace stuttometer::i18n
