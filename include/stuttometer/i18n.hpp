#pragma once

#include <cstdint>
#include <string_view>

namespace stuttometer::i18n {

// UI language support. This header is platform-free (no <windows.h>); the
// system-language probe lives in src/i18n.cpp behind _WIN32.

enum class UiLanguage : uint8_t {
    English = 0,
    SimplifiedChinese = 1
};

// User preference as persisted in settings.json ("language" key).
enum class LanguagePreference : uint8_t {
    Auto = 0,               // Follow the Windows UI language
    English = 1,            // "en"
    SimplifiedChinese = 2   // "zh-CN"
};

[[nodiscard]] std::string_view language_preference_to_string(LanguagePreference p) noexcept;
// Accepts "auto", "en", "zh-CN" (also "zh", "zh_CN", case-insensitive prefix
// match on the primary subtag). Unknown values fall back to Auto.
[[nodiscard]] LanguagePreference language_preference_from_string(std::string_view s) noexcept;

// Returns SimplifiedChinese when the Windows UI language is a Simplified
// Chinese variant (zh-CN, zh-SG, zh-Hans), English otherwise. On
// non-Windows builds this always returns English.
[[nodiscard]] UiLanguage detect_system_language() noexcept;

[[nodiscard]] UiLanguage resolve_language(LanguagePreference p) noexcept;

// Process-wide active UI language. Set once at startup before any window is
// created; not thread-safe by design (UI thread only).
void set_ui_language(UiLanguage lang) noexcept;
[[nodiscard]] UiLanguage ui_language() noexcept;

// Identifiers for localized main-window strings. English is the source
// language; every id must have an entry in both tables in src/i18n.cpp.
enum class StringId : uint16_t {
    WindowTitle,
    BtnSettings,
    BtnSessionSummary,
    LblTarget,
    BtnBrowse,
    BtnStart,
    BtnStop,
    BtnClear,
    LblShow,
    FilterAllEvents,
    FilterNoticeableSevere,
    FilterSevereOnly,
    BtnCopyCard,
    BtnExportCard,
    BtnCopyJson,
    BtnExportJson,
    AllProcesses,
    ColTimeUtc,
    ColTargetProcess,
    ColTriggerReason,
    ColDuration,
    ColPrimaryCulprit,
    ColConfidence,
    InspectorTitle,
    EventPrefix,
    ConfSuffix,
    FramesSuffix,
    DetectionBalanced,
    DetectionCompetitive,
    DetectionConservative,
    DetectionForensic,
    DetectionCustom,
    TriggerStaticAutoFloor,
    TriggerStaticFpsFloorPrefix,
    TriggerStaticFpsFloorSuffix,
    SevFilterTooltip,
    SevFilterTooltipGatedSevere,
    SevFilterTooltipGatedNoticeable,
    SevFilterTooltipGatedSuffix,
    StatusIdleReady,
    StatusIdleComplete,
    StatusIdleCompleteDegraded,
    StatusIdleReadyDegraded,
    StatusStarting,
    StatusStopping,
    StatusCapturing,
    StatusDegradedUserOnly,
    StatusDegradedKernelOnly,
    StatusWaitingPrefix,
    StatusWaitingSuffix,
    StatusDegradedTag,
    MetricsTime,
    MetricsEvents,
    MetricsAudio,
    NoEventSelected,
    NoEventHint,
    EngineLogsHeading,
    InspectorHeading,
    FieldTargetProcess,
    FieldAudioOrigin,
    FieldAttribution,
    FieldRetainedFrames,
    FieldTriggerCause,
    FieldBaselineDelivery,
    FieldJudderSpan,
    FieldAudioGlitch,
    FieldStutterDuration,
    FieldCaptureWindow,
    FieldProviderTier,
    FieldEventContext,
    RedactedTag,
    SystemWideMonitorAll,
    DegradedKernelInactive,
    DiagnosisNone,
    DiagnosisRankedHeading,
    RankPrefix,
    ConfidenceLabel,
    SummaryLabel,
    EvidenceTimelinePrefix,
    EvidenceItemsSuffix,
    EvidenceModule,
    EvidenceDuration,
    EvidenceCore,
    EvidenceOffset,
    FlightRecorderHeading,
    TotalEventsLabel,
    InactiveTag,
    BufferDropsLabel,
    UpstreamLostLabel,
    EvictionsLabel,
    InsFailuresLabel,
    GlitchPrefix,
    CaptureAlreadyActive,
    CaptureNoticeTitle,
    ErrorTitle,
    FailedRegisterClass,
    FailedCreateWindow,
    SelectTargetExecutable,
    ExeFilesFilter,
    AllFilesFilter,
    Count
};

// Returns the localized wide string for id in the active UI language.
// Never returns nullptr; unknown ids return an empty string.
[[nodiscard]] const wchar_t* tr(StringId id) noexcept;

// Localized (UTF-8) display names for diagnosis keys. These mirror
// display::hypothesis_display / trigger_source_display /
// trigger_reason_display, returning the English name when the active
// language is English or the key is unknown.
[[nodiscard]] std::string_view hypothesis_display_localized(std::string_view raw) noexcept;
[[nodiscard]] std::string_view trigger_source_display_localized(std::string_view raw) noexcept;
[[nodiscard]] std::string_view trigger_reason_display_localized(std::string_view raw) noexcept;

} // namespace stuttometer::i18n
