#pragma once

#include "stuttometer/correlator.hpp"

#include <cctype>
#include <cstdint>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace stuttometer {

// Checks whether a decimal token at [match_pos, match_pos + id_len) is a standalone ID
// rather than part of a hex literal, floating-point number, or negative numerical value.
inline bool is_id_boundary_match(std::string_view text, size_t match_pos, size_t id_len) noexcept {
    bool prev_ok = true;
    if (match_pos > 0) {
        const unsigned char prev_c = static_cast<unsigned char>(text[match_pos - 1]);
        if (std::isxdigit(prev_c)) {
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
        if (std::isxdigit(next_c)) {
            next_ok = false;
        } else if (next_c == '.' && next_idx + 1 < text.size() && std::isdigit(static_cast<unsigned char>(text[next_idx + 1]))) {
            next_ok = false;
        }
    }

    return prev_ok && next_ok;
}

inline void extract_ids_from_text_impl(std::string_view text, std::vector<uint32_t>& out_ids) {
    if (text.empty()) return;
    std::string lower_text;
    lower_text.resize(text.size());
    for (size_t i = 0; i < text.size(); ++i) {
        lower_text[i] = static_cast<char>(std::tolower(static_cast<unsigned char>(text[i])));
    }

    const std::string_view markers[] = { "tid", "pid", "thread" };
    for (const auto& marker : markers) {
        size_t pos = 0;
        while ((pos = lower_text.find(marker, pos)) != std::string::npos) {
            if (pos > 0 && std::isalnum(static_cast<unsigned char>(lower_text[pos - 1]))) {
                pos += marker.size();
                continue;
            }
            pos += marker.size();
            if (pos >= lower_text.size() ||
                (lower_text[pos] != ' ' && lower_text[pos] != ':' && lower_text[pos] != '=' && lower_text[pos] != '#')) {
                continue;
            }
            while (pos < text.size() && (text[pos] == ' ' || text[pos] == ':' || text[pos] == '=' || text[pos] == '#')) {
                ++pos;
            }
            if (pos < text.size() && std::isdigit(static_cast<unsigned char>(text[pos]))) {
                uint64_t val = 0;
                while (pos < text.size() && std::isdigit(static_cast<unsigned char>(text[pos]))) {
                    val = val * 10 + static_cast<uint64_t>(text[pos] - '0');
                    if (val > 0xFFFFFFFFULL) break;
                    ++pos;
                }
                if (val > 0 && val <= 0xFFFFFFFFULL) {
                    out_ids.push_back(static_cast<uint32_t>(val));
                }
            }
        }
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
        (void)map_id(report.attribution_pid);

        for (const auto& diag : report.diagnoses) {
            for (const auto& ev : diag.evidence) {
                (void)map_id(ev.pid);
                (void)map_id(ev.secondary_pid);
                (void)map_id(ev.secondary_tid);
            }
        }

        std::vector<uint32_t> text_ids;
        for (const auto& diag : report.diagnoses) {
            text_ids.clear();
            extract_ids_from_text_impl(diag.summary, text_ids);
            for (uint32_t id : text_ids) {
                (void)map_id(id);
            }
            for (const auto& ev : diag.evidence) {
                text_ids.clear();
                extract_ids_from_text_impl(ev.extra_info, text_ids);
                for (uint32_t id : text_ids) {
                    (void)map_id(id);
                }
            }
        }
    }

    std::string remap_text(std::string_view text) {
        if (text.empty()) return {};

        // Ensure any marker-labeled IDs appearing in prose are registered before scanning.
        std::vector<uint32_t> text_ids;
        extract_ids_from_text_impl(text, text_ids);
        for (uint32_t id : text_ids) {
            (void)map_id(id);
        }

        if (map_.empty()) {
            return std::string(text);
        }

        std::string result;
        result.reserve(text.size());

        size_t i = 0;
        while (i < text.size()) {
            if (std::isdigit(static_cast<unsigned char>(text[i]))) {
                size_t end = i;
                uint64_t val = 0;
                bool overflow = false;
                while (end < text.size() && std::isdigit(static_cast<unsigned char>(text[end]))) {
                    if (!overflow) {
                        val = val * 10 + static_cast<uint64_t>(text[end] - '0');
                        if (val > 0xFFFFFFFFULL) {
                            overflow = true;
                        }
                    }
                    ++end;
                }

                const size_t len = end - i;
                if (!overflow && val > 0) {
                    auto it = map_.find(static_cast<uint32_t>(val));
                    if (it != map_.end() && is_id_boundary_match(text, i, len)) {
                        result.append(std::to_string(it->second));
                        i = end;
                        continue;
                    }
                }

                result.append(text.substr(i, len));
                i = end;
                continue;
            }

            result.push_back(text[i]);
            ++i;
        }

        return result;
    }

    [[nodiscard]] size_t size() const noexcept { return map_.size(); }

private:
    std::unordered_map<uint32_t, uint32_t> map_;
    uint32_t next_id_{1};
};

} // namespace stuttometer
