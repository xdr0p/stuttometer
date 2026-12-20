#pragma once
#include <cstdint>
#include <string_view>

namespace stuttometer::audio_layout::glitch_detection {
    // Verified via wevtutil + live ETW capture on Windows 11 26H2 (26300) and Windows 10 manifests.
    // Provider: Microsoft-Windows-Audio ({AE4BD3BE-F36F-45B6-8D21-BDD6FB832853})
    // Channel:  Microsoft-Windows-Audio/GlitchDetection (Channel 20, Task 123, Level 5, Events 26-49)
    inline constexpr uint16_t TASK_ID                    = 123;
    inline constexpr uint8_t  CHANNEL_ID                 = 20;
    inline constexpr uint8_t  LEVEL                      = 5; // TRACE_LEVEL_VERBOSE
    inline constexpr uint64_t KEYWORD                    = 0x0400000000000000ULL;

    inline constexpr uint16_t EVENT_ID_MIN               = 26;
    inline constexpr uint16_t EVENT_ID_MAX               = 49;
    inline constexpr uint16_t EVENT_ID_COUNT             = EVENT_ID_MAX - EVENT_ID_MIN + 1; // 24

    inline constexpr uint16_t VALIDATION_PROBE_EVENT_ID  = 38; // KS Endpoint Glitch: BASE Output Unexpected Buffer Completed
    inline constexpr uint8_t  VALIDATION_PROBE_VERSION   = 0;
    inline constexpr uint8_t  VALIDATION_PROBE_OPCODE    = 27;

    inline constexpr uint16_t EVENT_BASE_END_GLITCH      = 41; // KS Endpoint Glitch: BASE End Glitch (closing marker)

    // Hardware / Kernel Streaming render and I/O manager glitches (emitted by audiodg.exe).
    [[nodiscard]] constexpr bool is_ks_render_glitch_event(uint16_t id) noexcept {
        switch (id) {
            case 36: // KS Endpoint: IOMGR No Outstanding Packets
            case 37: // KS Endpoint: IOMGR Ioctl Time Limit Exceeded
            case 38: // KS Endpoint: BASE Output Unexpected Buffer Completed
            case 44: // KS Endpoint: RTREN WritePos Exceeds TotalPos
            case 48: // KS Endpoint: STREN Device Starved
            case 49: // KS Endpoint: STREN EXCL PULL Invalid Buffer Count
                return true;
            default:
                return false;
        }
    }

    // Client-side cross-process render ring glitches (emitted in client app PID).
    [[nodiscard]] constexpr bool is_client_render_glitch_event(uint16_t id) noexcept {
        return id == 31 || id == 32;
    }

    [[nodiscard]] constexpr std::string_view glitch_event_description(uint16_t id) noexcept {
        switch (id) {
            case 26: return "Capture Monitor Render Glitch";
            case 27: return "Capture Monitor Capture Glitch";
            case 28: return "APO Glitch: Format Converter INF detected";
            case 29: return "Engine Glitch: CP Client Input Endpoint - No Messages in queue";
            case 30: return "Engine Glitch: CP Client Input Endpoint - Queue item size mismatch";
            case 31: return "Engine Glitch: CP Client Output Endpoint - Server Overread";
            case 32: return "Engine Glitch: CP Client Output Endpoint - Read Pointer Overwrite";
            case 33: return "Engine Glitch: CP Server Input Endpoint - Starvation";
            case 34: return "Engine Glitch: CP Server Output Endpoint - Queue Full Packet Drop";
            case 35: return "Engine Glitch: CP Server Output Endpoint - Read Pointer Overwrite";
            case 36: return "KS Endpoint Glitch: IOMGR No Outstanding Packets";
            case 37: return "KS Endpoint Glitch: IOMGR Ioctl Time Limit Exceeded";
            case 38: return "KS Endpoint Glitch: BASE Output Unexpected Buffer Completed";
            case 39: return "KS Endpoint Glitch: BASE Input Null Last Buffer";
            case 40: return "KS Endpoint Glitch: BASE Input Buffer Index Mismatch";
            case 41: return "KS Endpoint Glitch: BASE End Glitch";
            case 42: return "KS Endpoint Glitch: RTCAP StreamPos Ahead of HW Pos";
            case 43: return "KS Endpoint Glitch: RTCAP StreamPos Too Far Behind";
            case 44: return "KS Endpoint Glitch: RTREN WritePos Exceeds TotalPos";
            case 45: return "KS Endpoint Glitch: STCAP Capture Ahead";
            case 46: return "KS Endpoint Glitch: STCAP Capture Behind";
            case 47: return "KS Endpoint Glitch: STCAP Device Starved";
            case 48: return "KS Endpoint Glitch: STREN Device Starved";
            case 49: return "KS Endpoint Glitch: STREN EXCL PULL Invalid Buffer Count";
            default: return "Unknown Audio Glitch Event";
        }
    }
} // namespace stuttometer::audio_layout::glitch_detection

namespace stuttometer {

// Trivially-copyable POD schema resolved/verified once on the cold path inside EtwSessionManager::start().
// Default-initialized to verified Win10/11 GlitchDetection values so unit tests invoking
// on_event_record() directly without start() remain deterministic.
struct AudioGlitchSchema {
    bool     valid{true};
    uint16_t task{audio_layout::glitch_detection::TASK_ID};
    uint64_t keyword{audio_layout::glitch_detection::KEYWORD};
};

} // namespace stuttometer
