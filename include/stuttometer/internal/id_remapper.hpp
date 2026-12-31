#pragma once

#include "stuttometer/correlator.hpp"

#include <cctype>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace stuttometer {

// Checks whether a decimal token at [match_pos, match_pos + id_len) is a standalone ID
// rather than part of a hex literal, floating-point number, or negative numerical value.
inline bool is_id_boundary_match(std::string_view text, size_t match_pos, size_t id_len) noexcept {
    auto has_hex_prefix_before = [&](size_t pos) noexcept -> bool {
        size_t scan = pos;
        while (scan > 0 && std::isxdigit(static_cast<unsigned char>(text[scan - 1]))) {
            --scan;
        }
        return scan >= 2 &&
               (text[scan - 1] == 'x' || text[scan - 1] == 'X') &&
               text[scan - 2] == '0';
    };

    const bool has_hex_prefix = has_hex_prefix_before(match_pos);

    bool prev_ok = true;
    if (match_pos > 0) {
        const unsigned char prev_c = static_cast<unsigned char>(text[match_pos - 1]);
        if (std::isdigit(prev_c)) {
            prev_ok = false;
        } else if (std::isxdigit(prev_c) && has_hex_prefix) {
            prev_ok = false;
        } else if (prev_c == '.' && match_pos > 1 && std::isdigit(static_cast<unsigned char>(text[match_pos - 2]))) {
            prev_ok = false;
        } else if ((prev_c == 'x' || prev_c == 'X') && match_pos > 1 && text[match_pos - 2] == '0') {
            prev_ok = false;
        } else if (prev_c == '-') {
            // Unary minus (start of string, whitespace, or non-alphanumeric) is a negative number;
            // alphanumeric prefix (e.g. "Thread-12") is a hyphenated ID.
            if (match_pos == 1) {
                prev_ok = false;
            } else {
                const unsigned char before_minus = static_cast<unsigned char>(text[match_pos - 2]);
                if (!std::isalnum(before_minus)) {
                    prev_ok = false;
                }
            }
        }
    }

    const size_t next_idx = match_pos + id_len;
    bool next_ok = true;
    if (next_idx < text.size()) {
        const unsigned char next_c = static_cast<unsigned char>(text[next_idx]);
        if (std::isdigit(next_c)) {
            next_ok = false;
        } else if (std::isxdigit(next_c) && has_hex_prefix) {
            next_ok = false;
        } else if (next_c == '.' && next_idx + 1 < text.size() && std::isdigit(static_cast<unsigned char>(text[next_idx + 1]))) {
            next_ok = false;
        }
    }

    return prev_ok && next_ok;
}

inline constexpr bool is_id_marker_sep(char c) noexcept {
    return c == ' ' || c == '\t' || c == ':' || c == '=' || c == '#' || c == '-' || c == '_' || c == '(' || c == '[';
}

inline size_t match_id_marker_at(std::string_view text, size_t pos) noexcept {
    if (pos > 0) {
        const unsigned char prev = static_cast<unsigned char>(text[pos - 1]);
        if (std::isalnum(prev) || prev == '_') {
            return 0;
        }
    }
    constexpr std::string_view kMarkers[] = { "thread", "tid", "pid" };
    for (std::string_view marker : kMarkers) {
        if (pos + marker.size() >= text.size()) continue;
        bool match = true;
        for (size_t k = 0; k < marker.size(); ++k) {
            if (static_cast<char>(std::tolower(static_cast<unsigned char>(text[pos + k]))) != marker[k]) {
                match = false;
                break;
            }
        }
        const char next = text[pos + marker.size()];
        if (match && (is_id_marker_sep(next) || std::isdigit(static_cast<unsigned char>(next)))) {
            return marker.size();
        }
    }
    return 0;
}

template <typename Replacer>
inline std::string replace_marker_adjacent_ids(std::string_view text, Replacer&& replacer) {
    if (text.empty()) return {};
    std::string result;
    result.reserve(text.size());

    size_t i = 0;
    while (i < text.size()) {
        const size_t marker_len = match_id_marker_at(text, i);
        if (marker_len > 0) {
            size_t num_start = i + marker_len;
            while (num_start < text.size() && is_id_marker_sep(text[num_start])) {
                ++num_start;
            }
            if (num_start < text.size() && std::isdigit(static_cast<unsigned char>(text[num_start]))) {
                size_t num_end = num_start;
                uint64_t val = 0;
                bool overflow = false;
                while (num_end < text.size() && std::isdigit(static_cast<unsigned char>(text[num_end]))) {
                    if (!overflow) {
                        val = val * 10 + static_cast<uint64_t>(text[num_end] - '0');
                        if (val > 0xFFFFFFFFULL) {
                            overflow = true;
                        }
                    }
                    ++num_end;
                }
                const size_t num_len = num_end - num_start;
                if (!overflow && val > 0 && is_id_boundary_match(text, num_start, num_len)) {
                    if (auto replacement = replacer(static_cast<uint32_t>(val))) {
                        result.append(text.substr(i, num_start - i));
                        result.append(*replacement);
                        i = num_end;
                        continue;
                    }
                }
            }
        }
        result.push_back(text[i]);
        ++i;
    }
    return result;
}

inline void extract_ids_from_text_impl(std::string_view text, std::vector<uint32_t>& out_ids) {
    if (text.empty()) return;
    size_t i = 0;
    while (i < text.size()) {
        const size_t marker_len = match_id_marker_at(text, i);
        if (marker_len > 0) {
            size_t num_start = i + marker_len;
            while (num_start < text.size() && is_id_marker_sep(text[num_start])) {
                ++num_start;
            }
            if (num_start < text.size() && std::isdigit(static_cast<unsigned char>(text[num_start]))) {
                size_t num_end = num_start;
                uint64_t val = 0;
                bool overflow = false;
                while (num_end < text.size() && std::isdigit(static_cast<unsigned char>(text[num_end]))) {
                    if (!overflow) {
                        val = val * 10 + static_cast<uint64_t>(text[num_end] - '0');
                        if (val > 0xFFFFFFFFULL) {
                            overflow = true;
                        }
                    }
                    ++num_end;
                }
                const size_t num_len = num_end - num_start;
                if (!overflow && val > 0 && is_id_boundary_match(text, num_start, num_len)) {
                    out_ids.push_back(static_cast<uint32_t>(val));
                }
                i = num_end;
                continue;
            }
        }
        ++i;
    }
}

// Deterministic, session-consistent PID/TID remapper for privacy-safe replayable exports.
// Preserves 0 (unset/all) and 4 (Windows System PID), and maps all other IDs to 1, 2, 3, 5, ...
class IdRemapper {
public:
    uint32_t map_id(uint32_t id) {
        if (id == 0 || id == 4) return id;
        auto it = map_.find(id);
        if (it != map_.end()) {
            return it->second;
        }
        if (next_id_ == 4) {
            ++next_id_;
        }
        const uint32_t mapped = next_id_++;
        map_.emplace(id, mapped);
        return mapped;
    }

    void seed_from_report(const DiagnosticReport& report) {
        (void)map_id(report.trigger.target_pid);
        (void)map_id(report.trigger.target_tid);
        (void)map_id(report.trigger.audio_origin_pid);
        (void)map_id(report.attribution_pid);

        for (const auto& diag : report.diagnoses) {
            for (const auto& ev : diag.evidence) {
                (void)map_id(ev.pid);
                (void)map_id(ev.secondary_pid);
                (void)map_id(ev.secondary_tid);
            }
        }

        std::vector<uint32_t> text_ids;
        auto seed_text = [&](std::string_view sv) {
            text_ids.clear();
            extract_ids_from_text_impl(sv, text_ids);
            for (uint32_t id : text_ids) {
                (void)map_id(id);
            }
        };
        seed_text(report.target_process);
        seed_text(report.attribution_process);
        for (const auto& diag : report.diagnoses) {
            seed_text(diag.summary);
            for (const auto& ev : diag.evidence) {
                seed_text(ev.driver_module);
                seed_text(ev.extra_info);
            }
        }
    }

    std::string remap_text(std::string_view text) {
        if (text.empty()) return {};

        return replace_marker_adjacent_ids(text, [this](uint32_t val) -> std::optional<std::string> {
            const uint32_t mapped = map_id(val);
            return std::to_string(mapped);
        });
    }

private:
    std::unordered_map<uint32_t, uint32_t> map_;
    uint32_t next_id_{1};
};

} // namespace stuttometer
