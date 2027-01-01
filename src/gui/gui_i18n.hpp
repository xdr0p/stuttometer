#pragma once

#include <cstdint>
#include <initializer_list>
#include <string>
#include <string_view>

namespace stuttometer::gui::i18n {

enum class UiLanguage : uint8_t {
    EN = 0,
    RU = 1,
    ZH_CN = 2,
    COUNT = 3
};

enum class StrId : uint16_t {
    // General / Common
    AppTitle,
    Ok,
    Cancel,
    Save,
    Close,
    Apply,
    ResetDefaults,
    Browse,
    Copy,
    Export,
    Yes,
    No,
    None,
    Unknown,
    Other,
    AutoDetect,
    Enabled,
    Disabled,

    // Language Names (self-names for dropdown)
    LangAuto,
    LangEn,
    LangRu,
    LangZhCn,

    // Main Window - Header & Controls
    BtnStart,
    BtnStop,
    BtnStarting,
    BtnStopping,
    BtnSettings,
    BtnBenchmark,
    BtnExportJson,
    BtnCopyJson,
    BtnExportCsv,
    BtnExportCard,
    BtnClear,
    BtnOpenReports,
    LblTargetProcess,
    LblSeverityFilter,
    ProcessAllSystemWide,
    ProcessWaitingSuffix,
    FilterAll,
    FilterWarningDanger,
    FilterDangerOnly,
    TooltipStart,
    TooltipStop,
    TooltipSettings,
    TooltipBenchmark,
    TooltipRefreshProcesses,
    TooltipSeverityFilter,
    TooltipTargetProcess,
    TooltipClear,
    TooltipExportCard,
    TooltipExportJson,
    TooltipExportCsv,

    // Main Window - Status / Metrics / Banners
    StatusIdle,
    StatusStarting,
    StatusRunning,
    StatusDegradedUserOnly,
    StatusDegradedKernelOnly,
    StatusStopping,
    StatusNoTarget,
    StatusWaitingTarget,
    StatusAttachedTarget,
    MetricsSummaryFmt,
    BannerCaptureFailedFmt,
    BannerPrewarmUnavailableFmt,
    BannerKernelInactiveFmt,
    BannerUserInactiveFmt,
    BannerDriverHintFmt,
    BannerStartBeforeGameHint,
    TagLoading,
    TagTransition,
    TagMinor,

    // Main Window - ListView Columns
    ColTime,
    ColProcess,
    ColSeverity,
    ColDuration,
    ColAttribution,
    ColReason,
    ColHypothesis,
    ColConfidence,

    // Main Window - Inspector
    InspectorTitle,
    InspectorEmptyPrompt,
    InspectorProcess,
    InspectorTrigger,
    InspectorDuration,
    InspectorAttribution,
    InspectorConfidence,
    InspectorHypothesis,
    InspectorDetails,
    InspectorEvidence,
    InspectorFrameTimeline,
    InspectorRawEvents,
    InspectorCulprit,
    InspectorDurationBreakdown,
    InspectorDroppedEvents,

    // Main Window - Dialogs / Messages
    MsgNoStutterSelected,
    MsgExportSuccessFmt,
    MsgExportFailedFmt,
    MsgCopiedToClipboard,
    MsgConfirmClearTitle,
    MsgConfirmClearBody,
    MsgBenchmarkUnavailable,

    // Attribution Tags
    AttrGameEngine,
    AttrDwmComposition,
    AttrExternalContention,
    AttrUnknown,

    // Severity Levels
    SevNormal,
    SevWarning,
    SevDanger,

    // Display Reasons (from TriggerReason)
    ReasonStaticThreshold,
    ReasonRelativeSpike,
    ReasonStatisticalOutlier,
    ReasonCadenceJudder,
    ReasonAudioUnderrun,
    ReasonDwmCompositorGlitch,

    // Display Sources (from TriggerSource)
    SourceDxgiPresent,
    SourceAudioGlitch,
    SourceManual,
    SourceKernelFrameStall,
    SourceDwmGlitch,
    SourcePacingJudder,

    // Display Hypotheses
    HypDpcIsrSpike,
    HypDiskIoStall,
    HypContextSwitchInterference,
    HypGpuPipelineStall,
    HypDwmCompositorStall,
    HypPageFaultStall,
    HypThermalThrottle,
    HypAntimalwareInterference,
    HypD3d12ShaderCompile,
    HypVramExhaustion,
    HypVirtualAllocStall,
    HypWorkingSetTrimStall,
    HypPhysicalAllocStall,
    HypFramePacingJudder,
    HypUnprofiledHardwareSmi,
    HypInsufficientEvidence,
    HypUnattributed,

    // Process Names (synthetic)
    ProcSystemAudio,
    ProcDesktopDwm,
    ProcSystemWide,

    // ETW Errors
    EtwErrSuccess,
    EtwErrAccessDeniedElevated,
    EtwErrAccessDeniedNotElevated,
    EtwErrInvalidParam,
    EtwErrAlreadyExists,
    EtwErrNoSystemResources,
    EtwErrNotFound,
    EtwErrGenericFmt,

    // Settings Dialog
    SettingsTitle,
    SettingsTabGeneral,
    SettingsTabDetection,
    SettingsTabPacing,
    SettingsTabAlerts,
    SettingsTabCapture,
    SettingsTabAdvanced,
    SettingsLanguage,
    SettingsLanguageHint,
    SettingsUiScale,
    SettingsAutoStart,
    SettingsMinimizeToTray,
    SettingsStartMinimized,
    SettingsPrewarmEtw,
    SettingsPrewarmEtwHint,
    SettingsPreset,
    SettingsProviderTier,
    SettingsMinFps,
    SettingsCooldownSec,
    SettingsMinSeverity,
    SettingsSuppressTransitions,
    SettingsPacingProfile,
    SettingsSpikeMultiplier,
    SettingsMinDeltaMs,
    SettingsMinMissedVblanks,
    SettingsAudioAlerts,
    SettingsOsdEnabled,
    SettingsOsdDurationMs,
    SettingsOsdPosition,
    SettingsReportsDir,
    SettingsAutoExportJson,
    SettingsRedactIds,
    SettingsRedactAddresses,
    SettingsNdjsonDump,
    SettingsSavedNotice,
    SettingsRestartRequiredNotice,
    SettingsInvalidValueTitle,

    // Benchmark View
    BenchTitle,
    BenchNoData,
    BenchDuration,
    BenchTotalTriggers,
    BenchStuttersDetected,
    BenchMinorStutters,
    BenchSuppressedTransitions,
    BenchAvgFrametime,
    BenchMaxFrametime,
    BenchP99Frametime,
    BenchFgMultiplier,
    BenchTopHypotheses,
    BenchTopCulprits,
    BenchExportJson,
    BenchExportCsv,
    BenchCopySummary,
    BenchRedactToggle,
    BenchRefresh,

    // Card Renderer
    CardTitlePrefix,
    CardDurationLabel,
    CardThresholdLabel,
    CardVblankLabel,
    CardConfidenceLabel,
    CardCulpritLabel,
    CardSourceLabel,
    CardReasonLabel,
    CardHypothesisLabel,
    CardTimelineTitle,
    CardTriggerFrame,
    CardPreWindow,
    CardPostWindow,
    CardDroppedWarningFmt,
    CardFooterBrand,
    CardEvidenceTitle,

    // OSD Toast
    OsdStutterDetected,
    OsdGlitchCountFmt,
    OsdConfidenceFmt,
    OsdCulpritFmt,
    OsdSourceLabel,

    // Export Utils
    ExportFilterJson,
    ExportFilterCsv,
    ExportFilterPng,
    ExportTitleJson,
    ExportTitleCsv,
    ExportTitlePng,

    // Controller / Log messages
    LogNotElevatedWarning,
    LogPrewarmStarted,
    LogPrewarmFailedFmt,
    LogSessionStarted,
    LogSessionStopped,
    LogSessionStartFailedFmt,
    LogTargetAttachedFmt,
    LogTargetDetachedFmt,
    LogKernelDegraded,
    LogUserDegraded,
    LogConsumerFailed,

    // Additional UI feedback & cadence labels
    FeedbackCopied,
    FeedbackExported,
    FeedbackFailed,
    BtnCopyCard,
    BtnBrowseShort,
    BenchNoActiveSession,
    BenchCadenceTitle,
    BenchCadenceNoTarget,
    BenchCadenceMonitorAll,
    BenchCadenceWaiting,
    BenchCadenceWaitingTarget,
    MetricsSummaryNoAudioFmt,
    OsdAudioGlitchFmt,
    GlitchCountFmt,
    EmptyActiveTitle,
    EmptyActiveSub,
    EmptyStartingTitle,
    EmptyStartingSub,
    EmptyStoppingTitle,
    EmptyStoppingSub,
    EmptyIdleTitle,
    EmptyIdleSubFmt,
    AttrTitleGameEngine,
    AttrTitleDwmComposition,
    AttrTitleExternalContention,
    AttrTitleUnknown,

    // Phase R3A: Main Window status, modes, tooltips, Inspector & dialogs
    StatusIdleReady,
    StatusIdleComplete,
    StatusIdleCompleteDegraded,
    StatusIdleReadyDegraded,
    StatusIdleStartFailed,
    StatusWaitingArmedFmt,
    StatusWaitingArmedDegradedFmt,
    ModeStaticAuto,
    ModeStaticFpsFmt,
    ModeDetBalanced,
    ModeDetCompetitive,
    ModeDetConservative,
    ModeDetForensic,
    ModeDetCustom,
    SevTooltipBase,
    SevTooltipNoteFmt,
    SevTooltipBelowSevere,
    SevTooltipBelowNoticeable,
    InspectorHeaderTitle,
    InspectorEventTitleFmt,
    InspectorConfBadgeFmt,
    InspectorFramesBadgeFmt,
    InspectorNoSelection,
    InspectorSelectHint,
    InspectorLogsHeader,
    InspectorBannerFmt,
    InspectorLblTargetProcess,
    InspectorLblAudioOrigin,
    InspectorLblAttribution,
    InspectorLblRetainedFrames,
    InspectorLblTriggerCause,
    InspectorLblBaselineDelivery,
    InspectorLblJudderSpan,
    InspectorLblAudioGlitch,
    InspectorLblStutterDuration,
    InspectorLblCaptureWindow,
    InspectorLblProviderTier,
    InspectorLblEventContext,
    InspectorNoAnomalies,
    InspectorRankedDiagnoses,
    InspectorRankFmt,
    InspectorConfidenceFmt,
    InspectorSummaryLbl,
    InspectorEvidenceHeaderFmt,
    InspectorMetricsHeader,
    InspectorTotalEventsFmt,
    InspectorInactiveTag,
    MsgCaptureAlreadyActive,
    MsgCaptureNoticeTitle,
    BrowseExeFilter,
    BrowseAllFilter,
    BrowseTargetTitle,

    // Phase R3A: Card Renderer & OSD Toast
    CardStallDuration,
    CardJudderSpan,
    CardEffectiveFramerate,
    CardTriggerLabel,
    CardExecutionThread,
    CardUnconfirmed,
    CardConfidencePctFmt,
    CardNoConclusiveDiag,
    CardWarnDegradedAndLossFmt,
    CardWarnLossFmt,
    CardWarnDegradedFull,
    CardWarnDegradedStd,
    CardAudioUnderrunSub,
    CardJudderSubFmt,
    CardRatioOverBaseFmt,
    CardSpikeRatioFmt,
    CardSingleFrameStall,
    CardAudioOnlyEvent,
    CardNoTimelineSamples,
    CardZeroFrameDuration,
    CardBaselineUnavailable,
    CardDropDuringStallFmt,
    CardWithinBaseline,
    CardLoadingScreen,
    CardStateTransition,
    CardCpuCoreFmt,
    CardAudioTimelineTitle,
    CardFrameTimelineTitle,
    CardAudioCapturedVia,
    CardNoTimelinePoints,
    CardTriggerAxisMs,
    CardTriggerAxisSec,
    CardFooterDesc,
    CardMetaFramesFmt,
    CardMetaWindowFmt,
    CardMetaAvgFmt,
    OsdNoDiagnosis,

    // Phase R3A: Controller logs
    LogWatcherAttachedFmt,
    LogWatcherDetachedFmt,
    LogAutoSaveDirFailedFmt,
    LogAutoSaveBundleEnabled,
    LogAutoSaveBundleFailed,
    LogAutoSaveReportsEnabled,
    LogAllConsumersStopped,

    // Phase R3B: Benchmark View
    BenchResetBtn,
    BenchKpiAvgFps,
    BenchKpi1PctLow,
    BenchKpi01PctLow,
    BenchKpiTotalStall,
    BenchKpiWorstStutter,
    BenchKpiMinorFiltered,
    BenchColHypothesis,
    BenchColTopDriver,
    BenchColCount,
    BenchColTotalStall,
    BenchColStallPct,
    BenchSubMonitorAllAudioFmt,
    BenchSubMonitorAllFmt,
    BenchSubWaitingTargetFmt,
    BenchSubActiveSystemWide,
    BenchSubActiveWaitingFrames,
    BenchSubIdleStart,
    BenchSubMetricsAudioFmt,
    BenchSubMetricsFmt,
    BenchCadenceBaseline,
    BenchCadenceDynTrigger,
    BenchCadenceStaticThresh,
    BenchCadenceActiveProfile,
    BenchCadenceBindingFloor,
    BenchCadenceUnfocusedSkip,
    BenchCadencePendingWarmup,
    BenchCadenceDynamic,
    BenchCadenceStatic,
    BenchCadenceMarginFmt,
    BenchCadenceFramesFmt,
    BenchProfAutoAdaptive,
    BenchProfHighRefresh,
    BenchProfConservative,
    BenchProfCustom,
    BenchEmptyNoTelemetry,
    BenchEmptySmooth,
    BenchResetConfirmTitle,
    BenchResetConfirmBody,
    BenchMetaJudderPeriodicFmt,
    BenchMetaJudderFmt,
    BenchMetaPeriodicFmt,

    // Phase R3B: Settings Dialog
    SettingsWindowTitle,
    SettingsUnlockAdvanced,
    SettingsComboScaleSmall,
    SettingsComboScaleMedium,
    SettingsComboScaleLarge,
    SettingsLblHotkey,
    SettingsLblScale,
    SettingsChkSoundCues,
    SettingsChkRedactPii,
    SettingsChkAudioGlitch,
    SettingsChkAutoSave,
    SettingsLblFormat,
    SettingsLblOutputFolder,
    SettingsChkOsdToast,
    SettingsLblPosition,
    SettingsLblOsdSeverity,
    SettingsLblProviderTier,
    SettingsLblBufferCapacity,
    SettingsSubCaptureWindows,
    SettingsLblPreWindow,
    SettingsLblPostWindow,
    SettingsLblCooldown,
    SettingsLblDetPreset,
    SettingsLblTrigMode,
    SettingsLblSensProfile,
    SettingsLblTargetFps,
    SettingsLblSpikeMult,
    SettingsLblMinDelta,
    SettingsChkJudder,
    SettingsLblMinAlt,
    SettingsChkSuppressTrans,
    SettingsSubCpuGpu,
    SettingsSubMemStorage,
    SettingsLblDpcSpike,
    SettingsLblIsrSpike,
    SettingsLblCswitchPreempt,
    SettingsLblSmiGap,
    SettingsLblD3d12Pso,
    SettingsLblDiskIo,
    SettingsLblVirtualAlloc,
    SettingsLblWsTrim,
    SettingsLblPhysMem,
    SettingsLblVramEviction,
    SettingsHintStaticNa,
    SettingsHintCustomLocked,
    SettingsHintPresetLocked,
    SettingsHintTargetDisplayFmt,
    SettingsHintPrimaryDisplayFmt,
    SettingsHintHighFpsFloor,
    SettingsHintManualFpsFloor,
    SettingsSafeguardTitle,
    SettingsSafeguardUnlockBody,
    SettingsSafeguardCustomPresetBody,
    SettingsSafeguardCustomProfileBody,
    SettingsInvalidTargetFps,
    SettingsInvalidSpikeMult,
    SettingsInvalidMinDelta,
    SettingsInvalidJudderAlt,
    SettingsHotkeyConflictTitle,
    SettingsHotkeyConflictBodyFmt,
    SettingsBrowseAutoSaveTitle,
    SettingsComboPresetBalanced,
    SettingsComboPresetCompetitive,
    SettingsComboPresetConservative,
    SettingsComboPresetForensic,
    SettingsComboPresetCustom,
    SettingsComboModeHybrid,
    SettingsComboModeDynamic,
    SettingsComboModeStatic,
    SettingsComboProfAuto,
    SettingsComboProfHighRefreshFmt,
    SettingsComboProfConservativeFmt,
    SettingsComboProfCustom,
    SettingsComboTierStandard,
    SettingsComboTierFull,
    SettingsComboTierMinimal,
    SettingsComboAutoSavePerTrigger,
    SettingsComboAutoSaveBundle,
    SettingsComboOsdTopRight,
    SettingsComboOsdBottomRight,
    SettingsComboOsdTopLeft,
    SettingsComboOsdBottomLeft,
    SettingsTipBuffer,
    SettingsTipTier,
    SettingsTipDpc,
    SettingsTipIsr,
    SettingsTipDisk,
    SettingsTipCswitch,
    SettingsTipSmi,
    SettingsTipMemAlloc,
    SettingsTipMemTrim,
    SettingsTipMemPhys,
    SettingsTipD3d12Pso,
    SettingsTipVramDemoted,
    SettingsTipSpikeMult,
    SettingsTipMinDelta,
    SettingsTipJudderAlt,
    SettingsTipSound,
    SettingsTipRedact,
    SettingsTipAudio,
    SettingsTipOsd,

    COUNT
};

inline constexpr std::size_t kLangCount = static_cast<std::size_t>(UiLanguage::COUNT);
inline constexpr std::size_t kStrCount = static_cast<std::size_t>(StrId::COUNT);

// Returns the currently active UI language (defaults statically to EN).
[[nodiscard]] UiLanguage active_language() noexcept;

// Explicitly sets the active UI language.
void set_active_language(UiLanguage lang) noexcept;

// Detects the OS UI language via GetUserDefaultUILanguage().
// Maps Russian -> RU, Simplified Chinese (CHS/SG) -> ZH_CN, all others -> EN.
[[nodiscard]] UiLanguage detect_system_language() noexcept;

// Resolves a GuiConfig::ui_language string ("auto", "en", "ru", "zh-CN") to UiLanguage.
[[nodiscard]] UiLanguage resolve_config_language(std::string_view lang_cfg) noexcept;

// Resolves and activates a GuiConfig::ui_language string. Returns the resolved UiLanguage.
UiLanguage apply_config_language(std::string_view lang_cfg) noexcept;

// Returns the canonical config string ("en", "ru", "zh-CN") for a concrete UiLanguage.
[[nodiscard]] std::string_view language_config_key(UiLanguage lang) noexcept;

// Returns the primary UI font family for the active language:
// L"Microsoft YaHei UI" for ZH_CN, L"Segoe UI" for EN and RU.
[[nodiscard]] const wchar_t* ui_font_family() noexcept;

// Zero-allocation string lookup for the active UI language.
// Falls back to EN if an entry is empty or out of range.
[[nodiscard]] std::wstring_view tr(StrId id) noexcept;

// Zero-allocation lookup for an explicit language.
[[nodiscard]] std::wstring_view tr_lang(UiLanguage lang, StrId id) noexcept;

// Positional formatter replacing {0}, {1}, ... in the translated template.
[[nodiscard]] std::wstring tr_fmt(StrId id, std::initializer_list<std::wstring_view> args);

// Translates canonical core display strings (falls back to empty string_view if unknown).
[[nodiscard]] std::wstring_view tr_display_reason(std::string_view raw) noexcept;
[[nodiscard]] std::wstring_view tr_display_source(std::string_view raw) noexcept;
[[nodiscard]] std::wstring_view tr_display_hypothesis(std::string_view raw) noexcept;

// Translates AttributionTag / MetricSeverity labels.
[[nodiscard]] std::wstring_view tr_attribution(std::uint8_t tag_value) noexcept;
[[nodiscard]] std::wstring_view tr_attribution_title(std::uint8_t tag_value) noexcept;
[[nodiscard]] std::wstring_view tr_severity(std::uint8_t sev_value) noexcept;

// Formats a Win32 ETW start error code into a localized human-readable message.
[[nodiscard]] std::wstring format_etw_error_localized(
    std::uint32_t win32_err,
    bool is_elevated,
    std::string_view anticheat_driver_hint = {});

// RAII helper to temporarily switch the active language (primarily for tests).
class ScopedLanguageOverride {
public:
    explicit ScopedLanguageOverride(UiLanguage lang) noexcept
        : prev_(active_language()) {
        set_active_language(lang);
    }
    ~ScopedLanguageOverride() noexcept {
        set_active_language(prev_);
    }
    ScopedLanguageOverride(const ScopedLanguageOverride&) = delete;
    ScopedLanguageOverride& operator=(const ScopedLanguageOverride&) = delete;
private:
    UiLanguage prev_;
};

} // namespace stuttometer::gui::i18n
