#pragma once
#include <cstddef>
#include <cstdint>

namespace stuttometer::dwm_layout::schedule_glitch {
    // Verified via wevtutil + TdhGetManifestEventInformation on Windows 11 26H2 (26300).
    // Provider: Microsoft-Windows-Dwm-Core ({9E9BBA3C-2E38-40CB-99F4-9E8281425164})
    // Event:    SCHEDULE_GLITCH (Task 17, Event ID 24, Opcode 0, Version 0, Keyword 0x4)
    inline constexpr uint16_t TASK_ID               = 17;
    inline constexpr uint16_t EVENT_ID              = 24;
    inline constexpr uint8_t  OPCODE                = 0;
    inline constexpr uint8_t  VERSION               = 0;
    inline constexpr uint64_t KEYWORD               = 0x0000000000000004ULL; // FrameDrawInconsistencyInformation

    // Fixed binary offsets (preceded by fixed-size fields only; variable struct array rgcDXRefresh begins at @96).
    inline constexpr uint16_t OFFSET_INDUCED        = 24; // win:Boolean (4 bytes)
    inline constexpr uint16_t OFFSET_TGLITCH        = 68; // win:UInt64 (8 bytes)
    inline constexpr uint16_t OFFSET_QPC_FREQUENCY  = 76; // win:UInt64 (8 bytes)
    inline constexpr uint16_t OFFSET_QPC_PERIOD     = 84; // win:UInt64 (8 bytes)
    inline constexpr uint16_t MIN_FIXED_PAYLOAD_LEN = 96;

    // Runtime plausibility ceiling to fail closed on any unknown unit/layout drift.
    inline constexpr double MAX_PLAUSIBLE_GLITCH_MS = 10000.0;
} // namespace stuttometer::dwm_layout::schedule_glitch

namespace stuttometer {

// Trivially-copyable POD schema resolved/verified once on the cold path inside EtwSessionManager::start().
// Default-initialized to the verified Win11 SCHEDULE_GLITCH (Id=24) layout so unit tests invoking
// on_event_record() directly without start() remain deterministic.
struct DwmGlitchSchema {
    bool     valid{true};
    uint16_t task{dwm_layout::schedule_glitch::TASK_ID};
    uint16_t event_id{dwm_layout::schedule_glitch::EVENT_ID};
    uint8_t  opcode{dwm_layout::schedule_glitch::OPCODE};
    uint8_t  expected_version{dwm_layout::schedule_glitch::VERSION};
    uint16_t min_payload_len{dwm_layout::schedule_glitch::MIN_FIXED_PAYLOAD_LEN};
    uint16_t offset_induced{dwm_layout::schedule_glitch::OFFSET_INDUCED};
    uint16_t offset_tglitch{dwm_layout::schedule_glitch::OFFSET_TGLITCH};
    uint16_t offset_qpc_frequency{dwm_layout::schedule_glitch::OFFSET_QPC_FREQUENCY};
    uint16_t offset_qpc_period{dwm_layout::schedule_glitch::OFFSET_QPC_PERIOD};
};

} // namespace stuttometer
