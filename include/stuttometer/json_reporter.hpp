#pragma once

#include "correlator.hpp"
#include <nlohmann/json.hpp>
#include <string>
#include <iostream>
#include <filesystem>

namespace stuttometer {

class IdRemapper;

class JsonReporter {
public:
    explicit JsonReporter(bool redact_addresses = false) noexcept
        : redact_addresses_(redact_addresses) {}
    ~JsonReporter() = default;

    void set_redact_addresses(bool val) noexcept { redact_addresses_ = val; }
    [[nodiscard]] bool redact_addresses() const noexcept { return redact_addresses_; }

    // Serializes report to nlohmann::json object conforming to schema v1.6.
    // When redact is true, numeric PIDs/TIDs are deterministically remapped via remapper
    // (or a local per-report IdRemapper if nullptr) while paths/usernames are scrubbed.
    nlohmann::json to_json(const DiagnosticReport& report, bool redact = false, IdRemapper* remapper = nullptr) const;

    // Serializes report to formatted JSON string
    std::string to_json_string(const DiagnosticReport& report, bool redact = false, int indent = 2, IdRemapper* remapper = nullptr) const;

    // Writes report to file path
    bool save_to_file(const DiagnosticReport& report, const std::filesystem::path& file_path, bool redact = false, IdRemapper* remapper = nullptr) const;
    bool save_to_file(const DiagnosticReport& report, const std::string& file_path, bool redact = false, IdRemapper* remapper = nullptr) const;

    // Prints human-readable summary to standard console with optional redaction
    void print_console_summary(const DiagnosticReport& report, std::ostream& out = std::cout, bool redact = false) const;

private:
    bool redact_addresses_{false};
};

} // namespace stuttometer
