#pragma once

#include "stuttometer/correlator.hpp"
#include "stuttometer/privilege_utils.hpp"
#include "stuttometer/internal/id_remapper.hpp"

#include <string>
#include <string_view>
#include <vector>
#include <cctype>

namespace stuttometer {

inline std::string redact_paths_and_usernames_in_text_with_user(std::string_view text, std::string_view username) {
    if (text.empty()) return {};

    std::string result;
    result.reserve(text.size());

    size_t i = 0;
    while (i < text.size()) {
        // Check for drive letter path, e.g. "C:\" or "C:/"
        bool is_drive_path = (i + 2 < text.size() &&
                              (i == 0 || !std::isalnum(static_cast<unsigned char>(text[i - 1]))) &&
                              std::isalpha(static_cast<unsigned char>(text[i])) &&
                              text[i + 1] == ':' &&
                              (text[i + 2] == '\\' || text[i + 2] == '/'));

        // Check for UNC path, e.g. "\\server\share" or "//server/share"
        bool is_unc_path = false;
        size_t unc_slash_pos = 0;
        const bool backslash_unc =
            (i + 3 < text.size() &&
             text[i] == '\\' && text[i + 1] == '\\' &&
             (i == 0 || (!std::isalnum(static_cast<unsigned char>(text[i - 1])) && text[i - 1] != '\\')));
        const bool fwdslash_unc =
            (i + 3 < text.size() &&
             text[i] == '/' && text[i + 1] == '/' &&
             (i == 0 || (!std::isalnum(static_cast<unsigned char>(text[i - 1])) &&
                         text[i - 1] != ':' && text[i - 1] != '/')));
        if (backslash_unc || fwdslash_unc) {
            size_t s = i + 2;
            while (s < text.size() && text[s] != '\\' && text[s] != '/' &&
                   text[s] != ' ' && text[s] != '\t' && text[s] != '\r' && text[s] != '\n' &&
                   text[s] != '"' && text[s] != '\'' && text[s] != '`') {
                ++s;
            }
            if (s > i + 2 && s < text.size() && (text[s] == '\\' || text[s] == '/')) {
                is_unc_path = true;
                unc_slash_pos = s;
            }
        }

        // Check for NT device / object-namespace / registry / volume-less Users paths & file:/smb: URIs (A-17)
        bool is_nt_path = false;
        size_t nt_min_end = 0;
        auto starts_with_ci_at = [&](size_t pos, std::string_view pfx) -> bool {
            if (pos + pfx.size() > text.size()) return false;
            for (size_t k = 0; k < pfx.size(); ++k) {
                if (std::tolower(static_cast<unsigned char>(text[pos + k])) !=
                    std::tolower(static_cast<unsigned char>(pfx[k]))) {
                    return false;
                }
            }
            return true;
        };
        const bool at_token_start = (i == 0 || (!std::isalnum(static_cast<unsigned char>(text[i - 1])) &&
                                                text[i - 1] != '\\' && text[i - 1] != '/'));
        if (at_token_start && (text[i] == '\\' || text[i] == '/')) {
            constexpr std::string_view kNtPrefixes[] = {
                "\\Device\\", "/Device/",
                "\\??\\", "/??/",
                "\\SystemRoot\\", "/SystemRoot/",
                "\\DosDevices\\", "/DosDevices/",
                "\\Global??\\", "/Global??/",
                "\\Registry\\", "/Registry/",
                "\\Users\\", "/Users/"
            };
            for (std::string_view pfx : kNtPrefixes) {
                if (starts_with_ci_at(i, pfx)) {
                    is_nt_path = true;
                    nt_min_end = i + pfx.size();
                    break;
                }
            }
        }
        if (!is_nt_path && at_token_start) {
            constexpr std::string_view kRegAndUriPrefixes[] = {
                "HKEY_LOCAL_MACHINE\\", "HKEY_CURRENT_USER\\", "HKEY_USERS\\",
                "HKEY_CLASSES_ROOT\\", "HKEY_CURRENT_CONFIG\\",
                "HKLM\\", "HKCU\\", "HKU\\", "HKCR\\", "HKCC\\",
                "file://", "smb://"
            };
            for (std::string_view pfx : kRegAndUriPrefixes) {
                if (starts_with_ci_at(i, pfx)) {
                    is_nt_path = true;
                    nt_min_end = i + pfx.size();
                    break;
                }
            }
        }
        // Prevent file:// / smb:// from being double-classified as a drive or UNC path
        const bool is_uri = is_nt_path && (starts_with_ci_at(i, "file://") || starts_with_ci_at(i, "smb://"));
        if (is_uri) {
            is_drive_path = false;
            is_unc_path = false;
        }

        if (is_drive_path || is_unc_path || is_nt_path) {
            char quote_char = 0;
            if (i > 0 && (text[i - 1] == '"' || text[i - 1] == '\'' || text[i - 1] == '`')) {
                if (text[i - 1] != '\'' || i == 1 || !std::isalnum(static_cast<unsigned char>(text[i - 2]))) {
                    quote_char = text[i - 1];
                }
            }

            auto is_embedded_apostrophe = [&](size_t pos, size_t start, bool allow_plural_possessive) -> bool {
                if (text[pos] != '\'' ||
                    pos <= start ||
                    !std::isalnum(static_cast<unsigned char>(text[pos - 1])) ||
                    pos + 1 >= text.size()) {
                    return false;
                }
                const char next = text[pos + 1];
                if (std::isalnum(static_cast<unsigned char>(next)) ||
                    next == '\\' ||
                    next == '/') {
                    return true;
                }
                if (allow_plural_possessive && next == ' ' && pos + 2 < text.size()) {
                    const char after_space = text[pos + 2];
                    return std::isalnum(static_cast<unsigned char>(after_space)) ||
                           after_space == '\\' ||
                           after_space == '/';
                }
                return false;
            };

            size_t close_quote_pos = std::string_view::npos;
            if (quote_char != 0) {
                size_t search_pos = i;
                while (search_pos < text.size()) {
                    size_t candidate = text.find(quote_char, search_pos);
                    if (candidate == std::string_view::npos) {
                        break;
                    }
                    if (quote_char == '\'' && is_embedded_apostrophe(candidate, i, true)) {
                        const size_t next_q = text.find('\'', candidate + 1);
                        const size_t eol = text.find_first_of("\r\n", candidate + 1);
                        if (next_q != std::string_view::npos && (eol == std::string_view::npos || next_q < eol)) {
                            search_pos = candidate + 1;
                            continue;
                        }
                    }
                    close_quote_pos = candidate;
                    break;
                }
                if (close_quote_pos != std::string_view::npos) {
                    if (text.substr(i, close_quote_pos - i).find_first_of("\r\n") != std::string_view::npos) {
                        close_quote_pos = std::string_view::npos;
                    }
                }
            }

            if (quote_char != 0 && close_quote_pos != std::string_view::npos) {
                // Quoted Path: consume all characters until the matching closing quote
                result.append("[PATH_REDACTED]");
                i = close_quote_pos;
                continue;
            }

            if (quote_char != 0 && close_quote_pos == std::string_view::npos) {
                // Unterminated quote fallback: strip unclosed opening quote from result
                if (!result.empty() && result.back() == quote_char) {
                    result.pop_back();
                }
            }

            // Unquoted Path: scan until hard delimiter with balanced paren/bracket/brace tracking
            const size_t min_end = is_drive_path ? (i + 3) : (is_unc_path ? (unc_slash_pos + 1) : nt_min_end);
            size_t end = min_end;
            int paren_depth = 0;
            int bracket_depth = 0;
            int brace_depth = 0;
            auto has_later_sep_before_ws = [&](size_t from) -> bool {
                for (size_t k = from + 1; k < text.size(); ++k) {
                    const char ch = text[k];
                    if (ch == ' ' || ch == '\t' || ch == '\r' || ch == '\n' ||
                        ch == '"' || ch == '`' || ch == '>' || ch == '<') {
                        return false;
                    }
                    if (ch == '\\' || ch == '/') {
                        return true;
                    }
                }
                return false;
            };
            while (end < text.size()) {
                char c = text[end];
                if (c == '\'') {
                    if (!is_embedded_apostrophe(end, i, true)) {
                        break;
                    }
                } else if (c == '\n' || c == '\r' || c == '\t' || c == '"' || c == '`' ||
                    c == '>' || c == '<' || (is_uri && c == ' ')) {
                    break;
                } else if (c == ',' || c == ';') {
                    if (!has_later_sep_before_ws(end)) {
                        break;
                    }
                } else if (c == '(') {
                    ++paren_depth;
                } else if (c == ')') {
                    if (paren_depth > 0) {
                        --paren_depth;
                    } else if (!has_later_sep_before_ws(end)) {
                        // Unbalanced closing paren opened before path
                        break;
                    }
                } else if (c == '[') {
                    ++bracket_depth;
                } else if (c == ']') {
                    if (bracket_depth > 0) {
                        --bracket_depth;
                    } else if (!has_later_sep_before_ws(end)) {
                        break;
                    }
                } else if (c == '{') {
                    ++brace_depth;
                } else if (c == '}') {
                    if (brace_depth > 0) {
                        --brace_depth;
                    } else if (!has_later_sep_before_ws(end)) {
                        break;
                    }
                }
                ++end;
            }

            // Trailing punctuation & whitespace trimming
            while (end > min_end) {
                char last = text[end - 1];
                if (last == '.' || last == ':' || last == '!' || last == '?' ||
                    last == ' ' || last == '\t' || last == '\r' || last == '\n') {
                    --end;
                } else {
                    break;
                }
            }

            result.append("[PATH_REDACTED]");
            i = end;
            continue;
        }

        // Check for case-insensitive username match (skip <= 3 char usernames in prose to
        // avoid corrupting units/terms like "ms", "id", "io", "gpu"; path regex still covers C:\Users\<short>\...)
        if (username.size() >= 4 && (i + username.size() <= text.size())) {
            bool matches_user = true;
            for (size_t u = 0; u < username.size(); ++u) {
                if (std::tolower(static_cast<unsigned char>(text[i + u])) !=
                    std::tolower(static_cast<unsigned char>(username[u]))) {
                    matches_user = false;
                    break;
                }
            }
            if (matches_user) {
                // Verify word/path boundary before and after
                bool prev_ok = (i == 0 || !std::isalnum(static_cast<unsigned char>(text[i - 1])));
                bool next_ok = (i + username.size() >= text.size() || !std::isalnum(static_cast<unsigned char>(text[i + username.size()])));
                if (prev_ok && next_ok) {
                    result.append("REDACTED");
                    i += username.size();
                    continue;
                }
            }
        }

        result.push_back(text[i]);
        ++i;
    }

    // Delegate non-ASCII username matching to UTF-16 case-folding helper (A-18)
    bool has_non_ascii_user = false;
    for (unsigned char ch : username) {
        if (ch >= 0x80) {
            has_non_ascii_user = true;
            break;
        }
    }
    if (has_non_ascii_user) {
        return redact_unicode_username_utf8(result, username);
    }
    return result;
}

inline std::string redact_paths_and_usernames_in_text(std::string_view text) {
    if (text.empty()) return {};
    return redact_paths_and_usernames_in_text_with_user(text, get_current_username());
}

inline std::string redact_id_in_text(std::string_view text, uint32_t id) {
    if (id == 0 || text.empty()) return std::string(text);
    return replace_marker_adjacent_ids(text, [id](uint32_t val) -> std::optional<std::string> {
        if (val == id) {
            return std::string("REDACTED");
        }
        return std::nullopt;
    });
}

inline std::string get_redacted_module_name(std::string_view module_name, bool redact) {
    if (!redact) return std::string(module_name);
    if (module_name.empty()) return {};

    bool is_sys = false;
    if (module_name.size() >= 4) {
        auto ends_with_ci = [](std::string_view str, std::string_view suffix) {
            if (str.size() < suffix.size()) return false;
            size_t offset = str.size() - suffix.size();
            for (size_t i = 0; i < suffix.size(); ++i) {
                if (std::tolower(static_cast<unsigned char>(str[offset + i])) !=
                    std::tolower(static_cast<unsigned char>(suffix[i]))) {
                    return false;
                }
            }
            return true;
        };
        std::string_view base = module_name;
        const size_t paren_pos = module_name.find(" (");
        if (paren_pos != std::string_view::npos) {
            base = module_name.substr(0, paren_pos);
        }
        is_sys = ends_with_ci(base, ".sys");
    }
    return is_sys ? "driver_REDACTED.sys" : "module_REDACTED";
}

inline bool is_token_ident_char(unsigned char c) noexcept {
    return std::isalnum(c) || c == '_';
}

inline bool is_driver_token_char(unsigned char c) noexcept {
    return std::isalnum(c) || c == '_' || c == '-' || c == '.';
}

inline bool iequals_sv(std::string_view a, std::string_view b) noexcept {
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); ++i) {
        if (std::tolower(static_cast<unsigned char>(a[i])) !=
            std::tolower(static_cast<unsigned char>(b[i]))) {
            return false;
        }
    }
    return true;
}

inline std::string replace_token_ci(std::string_view text, std::string_view needle, std::string_view replacement) {
    if (text.empty() || needle.empty() || text.size() < needle.size()) {
        return std::string(text);
    }
    std::string out;
    out.reserve(text.size());
    size_t i = 0;
    while (i < text.size()) {
        if (i + needle.size() <= text.size() &&
            iequals_sv(text.substr(i, needle.size()), needle)) {
            const bool prev_ok = (i == 0) || !is_token_ident_char(static_cast<unsigned char>(text[i - 1]));
            const bool next_ok = (i + needle.size() == text.size()) ||
                                 !is_token_ident_char(static_cast<unsigned char>(text[i + needle.size()]));
            if (prev_ok && next_ok) {
                out.append(replacement);
                i += needle.size();
                continue;
            }
        }
        out.push_back(text[i]);
        ++i;
    }
    return out;
}

inline std::string mask_sys_tokens_in_text(std::string_view text) {
    if (text.size() < 5) return std::string(text);
    std::string out;
    out.reserve(text.size());
    size_t i = 0;
    while (i < text.size()) {
        if (is_driver_token_char(static_cast<unsigned char>(text[i]))) {
            size_t end = i;
            while (end < text.size() && is_driver_token_char(static_cast<unsigned char>(text[end]))) {
                ++end;
            }
            // Trim trailing dots that are sentence punctuation, not part of ".sys"
            size_t tok_end = end;
            while (tok_end > i && text[tok_end - 1] == '.') {
                --tok_end;
            }
            std::string_view tok = text.substr(i, tok_end - i);
            if (tok.size() > 4 && iequals_sv(tok.substr(tok.size() - 4), ".sys")) {
                out.append("driver_REDACTED.sys");
                out.append(text.substr(tok_end, end - tok_end));
            } else {
                out.append(text.substr(i, end - i));
            }
            i = end;
        } else {
            out.push_back(text[i]);
            ++i;
        }
    }
    return out;
}

inline void extract_ids_from_text(std::string_view text, std::vector<uint32_t>& out_ids) {
    extract_ids_from_text_impl(text, out_ids);
}

inline std::string redact_text_with_ids(std::string_view text, const std::vector<uint32_t>& ids_to_redact) {
    std::string s = redact_paths_and_usernames_in_text(text);
    for (uint32_t id : ids_to_redact) {
        if (id != 0) {
            s = redact_id_in_text(s, id);
        }
    }
    std::vector<uint32_t> text_ids;
    extract_ids_from_text(s, text_ids);
    for (uint32_t id : text_ids) {
        if (id != 0) {
            s = redact_id_in_text(s, id);
        }
    }
    return s;
}

inline std::vector<uint32_t> collect_report_ids(const DiagnosticReport& report) {
    std::vector<uint32_t> ids;
    if (report.trigger.target_tid != 0) ids.push_back(report.trigger.target_tid);
    if (report.trigger.target_pid != 0) ids.push_back(report.trigger.target_pid);
    if (report.trigger.audio_origin_pid != 0) ids.push_back(report.trigger.audio_origin_pid);
    if (report.attribution_pid != 0) ids.push_back(report.attribution_pid);
    for (const auto& diag : report.diagnoses) {
        for (const auto& ev : diag.evidence) {
            if (ev.secondary_tid != 0) ids.push_back(ev.secondary_tid);
            if (ev.secondary_pid != 0) ids.push_back(ev.secondary_pid);
            if (ev.pid != 0) ids.push_back(ev.pid);
        }
    }
    return ids;
}

inline std::string redact_diagnosis_summary(
    const DiagnosticReport& report,
    const Diagnosis& diag,
    const std::vector<uint32_t>& ids_to_redact
) {
    // Run module/process masking BEFORE redact_text_with_ids so paths/usernames and
    // numeric tokens do not break module/process matching (A-45).
    std::string s = diag.summary;

    auto mask_module_candidate = [&](std::string_view token) {
        while (!token.empty() && token.front() == ' ') token.remove_prefix(1);
        while (!token.empty() && token.back() == ' ') token.remove_suffix(1);
        if (const size_t slash = token.find_last_of("\\/"); slash != std::string_view::npos) {
            token.remove_prefix(slash + 1);
        }
        if (const size_t paren = token.find(" ("); paren != std::string_view::npos) {
            std::string_view before_paren = token.substr(0, paren);
            if (before_paren.find('.') != std::string_view::npos) {
                token = before_paren; // Strip annotation suffix like " (System)" while preserving "Game (Beta).exe"
            }
        }
        // Require a dot extension (e.g., .sys/.dll/.exe) so generic labels like
        // "System", "Unknown", "NT Kernel", or "mm" are never replaced inside prose.
        if (token.empty() || token.find('.') == std::string_view::npos) {
            return;
        }
        s = replace_token_ci(s, token, get_redacted_module_name(token, true));
    };

    for (const auto& ev : diag.evidence) {
        if (ev.driver_module.empty()) continue;
        std::string_view mod = ev.driver_module;
        // Split composite module strings such as "dwm.exe / dwmcore.dll" or "ntoskrnl.exe / mm"
        size_t pos = 0;
        while (pos < mod.size()) {
            const size_t sep = mod.find(" / ", pos);
            const std::string_view part = (sep == std::string_view::npos)
                ? mod.substr(pos)
                : mod.substr(pos, sep - pos);
            mask_module_candidate(part);
            if (sep == std::string_view::npos) break;
            pos = sep + 3;
        }
    }

    if (!report.attribution_process.empty()) {
        mask_module_candidate(report.attribution_process);
    }

    if (!report.target_process.empty()) {
        const bool is_generic =
            (report.target_process == "Unknown" ||
             report.target_process == "Target Process" ||
             report.target_process == "System" ||
             report.target_process.rfind("Target Process (PID ", 0) == 0);
        if (!is_generic &&
            (report.target_process.find('.') != std::string::npos || report.target_process.size() >= 4)) {
            s = replace_token_ci(s, report.target_process, "Process_REDACTED");
        }
    }

    s = redact_text_with_ids(s, ids_to_redact);
    return mask_sys_tokens_in_text(s);
}

} // namespace stuttometer
