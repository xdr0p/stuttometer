import {
  AttributionTag,
  AutoSaveMode,
  DEFAULT_60HZ_VBLANK_MS,
  DetectionPreset,
  FrameTriggerMode,
  GuiConfig,
  MetricSeverity,
  OsdPosition,
  PacingProfile,
  ProviderTier,
  ReportSeverity,
  TriggerInfo,
  TriggerReason,
  TriggerSource,
} from './types';

export function createDefaultGuiConfig(): GuiConfig {
  return {
    detection_preset: DetectionPreset.BALANCED,
    min_report_severity: ReportSeverity.WARNING,
    min_osd_severity: ReportSeverity.WARNING,
    list_severity_filter: ReportSeverity.WARNING,
    dwm_min_missed_vblanks: 2,
    kernel_frame_stall_min_missed_vblanks: 2,

    window_pre_ms: 250.0,
    window_post_ms: 30.0,
    present_threshold_ms: DEFAULT_60HZ_VBLANK_MS,
    cooldown_ms: 1000.0,
    enable_audio: true,
    provider_tier: 'standard',
    buffer_slots: 262144,

    dpc_threshold_us: 1000,
    isr_threshold_us: 500,
    disk_threshold_ms: 20,
    cswitch_preempt_ms: 5,
    smi_severity_threshold_ms: 33.3,
    d3d12_pso_threshold_ms: 5,
    vram_demoted_threshold_mb: 8,
    mem_alloc_threshold_mb: 16,
    mem_trim_threshold_mb: 4,
    mem_physical_latency_us: 1000,

    target_pid: 0,
    target_process_name: '',
    redact: false,
    auto_save_reports: false,
    auto_save_mode: AutoSaveMode.PER_TRIGGER,
    output_dir: '',

    frame_trigger_mode: FrameTriggerMode.HYBRID,
    pacing_profile: PacingProfile.AUTO_ADAPTIVE,
    spike_multiplier: 2.0,
    min_spike_delta_ms: 4.0,
    enable_judder_detection: true,
    judder_swing_ratio: 0.5,
    judder_min_alternations: 5,
    enable_transition_salience: false,

    enable_osd: false,
    osd_duration_ms: 3500,
    osd_position: OsdPosition.TOP_RIGHT,

    enable_sound_cues: true,
    hotkey_label: 'Ctrl+F11',
    advanced_unlocked: false,
    present_threshold_manual: false,
    target_fps_floor: null,
    spike_multiplier_manual: false,
    min_spike_delta_manual: false,
    ui_scale: 1.0,
  };
}

function clampNum(value: unknown, fallback: number, min: number, max: number, roundInt = false): number {
  const n = typeof value === 'number' ? value : Number(value);
  if (!Number.isFinite(n)) return fallback;
  const clamped = Math.max(min, Math.min(max, n));
  return roundInt ? Math.round(clamped) : clamped;
}

function pickEnum<T extends string>(value: unknown, allowed: readonly T[], fallback: T): T {
  return typeof value === 'string' && (allowed as readonly string[]).includes(value)
    ? (value as T)
    : fallback;
}

const ALLOWED_TIERS: readonly ProviderTier[] = ['minimal', 'standard', 'full'];
const ALLOWED_SCALES = [1.0, 1.15, 1.3];

/**
 * Validates and clamps any partial/untrusted GuiConfig (from localStorage or UI inputs)
 * strictly against Stuttometer's CLI and GUI option bounds.
 */
export function sanitizeGuiConfig(raw: unknown): GuiConfig {
  const def = createDefaultGuiConfig();
  if (!raw || typeof raw !== 'object') return def;
  const src = raw as Record<string, unknown>;

  const rawScale = clampNum(src.ui_scale, def.ui_scale, 1.0, 1.3);
  const nearestScale = ALLOWED_SCALES.reduce((best, s) =>
    Math.abs(s - rawScale) < Math.abs(best - rawScale) ? s : best,
  );

  const rawFpsFloor =
    src.target_fps_floor === null || src.target_fps_floor === '' || src.target_fps_floor === undefined
      ? null
      : clampNum(src.target_fps_floor, 60, 5, 500, true);

  return {
    detection_preset: pickEnum(src.detection_preset, Object.values(DetectionPreset), def.detection_preset),
    min_report_severity: pickEnum(src.min_report_severity, Object.values(ReportSeverity), def.min_report_severity),
    min_osd_severity: pickEnum(src.min_osd_severity, Object.values(ReportSeverity), def.min_osd_severity),
    list_severity_filter: pickEnum(src.list_severity_filter, Object.values(ReportSeverity), def.list_severity_filter),
    dwm_min_missed_vblanks: clampNum(src.dwm_min_missed_vblanks, def.dwm_min_missed_vblanks, 1, 10, true),
    kernel_frame_stall_min_missed_vblanks: clampNum(
      src.kernel_frame_stall_min_missed_vblanks,
      def.kernel_frame_stall_min_missed_vblanks,
      1,
      10,
      true,
    ),

    window_pre_ms: clampNum(src.window_pre_ms, def.window_pre_ms, 50.0, 1000.0),
    window_post_ms: clampNum(src.window_post_ms, def.window_post_ms, 0.0, 200.0),
    present_threshold_ms: clampNum(src.present_threshold_ms, def.present_threshold_ms, 2.0, 200.0),
    cooldown_ms: clampNum(src.cooldown_ms, def.cooldown_ms, 100.0, 10000.0, true),
    enable_audio: typeof src.enable_audio === 'boolean' ? src.enable_audio : def.enable_audio,
    provider_tier: pickEnum(src.provider_tier, ALLOWED_TIERS, def.provider_tier),
    buffer_slots: clampNum(src.buffer_slots, def.buffer_slots, 65536, 1048576, true),

    dpc_threshold_us: clampNum(src.dpc_threshold_us, def.dpc_threshold_us, 100, 50000, true),
    isr_threshold_us: clampNum(src.isr_threshold_us, def.isr_threshold_us, 50, 50000, true),
    disk_threshold_ms: clampNum(src.disk_threshold_ms, def.disk_threshold_ms, 1, 1000, true),
    cswitch_preempt_ms: clampNum(src.cswitch_preempt_ms, def.cswitch_preempt_ms, 1, 500, true),
    smi_severity_threshold_ms: clampNum(src.smi_severity_threshold_ms, def.smi_severity_threshold_ms, 10.0, 100.0),
    d3d12_pso_threshold_ms: clampNum(src.d3d12_pso_threshold_ms, def.d3d12_pso_threshold_ms, 1, 500, true),
    vram_demoted_threshold_mb: clampNum(src.vram_demoted_threshold_mb, def.vram_demoted_threshold_mb, 1, 1024, true),
    mem_alloc_threshold_mb: clampNum(src.mem_alloc_threshold_mb, def.mem_alloc_threshold_mb, 1, 1024, true),
    mem_trim_threshold_mb: clampNum(src.mem_trim_threshold_mb, def.mem_trim_threshold_mb, 1, 1024, true),
    mem_physical_latency_us: clampNum(src.mem_physical_latency_us, def.mem_physical_latency_us, 50, 50000, true),

    target_pid: clampNum(src.target_pid, def.target_pid, 0, 4294967295, true),
    target_process_name: typeof src.target_process_name === 'string' ? src.target_process_name.slice(0, 128) : def.target_process_name,
    redact: typeof src.redact === 'boolean' ? src.redact : def.redact,
    auto_save_reports: typeof src.auto_save_reports === 'boolean' ? src.auto_save_reports : def.auto_save_reports,
    auto_save_mode: pickEnum(src.auto_save_mode, Object.values(AutoSaveMode), def.auto_save_mode),
    output_dir: typeof src.output_dir === 'string' ? src.output_dir : def.output_dir,

    frame_trigger_mode: pickEnum(src.frame_trigger_mode, Object.values(FrameTriggerMode), def.frame_trigger_mode),
    pacing_profile: pickEnum(src.pacing_profile, Object.values(PacingProfile), def.pacing_profile),
    spike_multiplier: clampNum(src.spike_multiplier, def.spike_multiplier, 1.2, 10.0),
    min_spike_delta_ms: clampNum(src.min_spike_delta_ms, def.min_spike_delta_ms, 1.0, 50.0),
    enable_judder_detection:
      typeof src.enable_judder_detection === 'boolean' ? src.enable_judder_detection : def.enable_judder_detection,
    judder_swing_ratio: clampNum(src.judder_swing_ratio, def.judder_swing_ratio, 0.1, 1.0),
    judder_min_alternations: clampNum(src.judder_min_alternations, def.judder_min_alternations, 1, 50, true),
    enable_transition_salience:
      typeof src.enable_transition_salience === 'boolean'
        ? src.enable_transition_salience
        : def.enable_transition_salience,

    enable_osd: typeof src.enable_osd === 'boolean' ? src.enable_osd : def.enable_osd,
    osd_duration_ms: clampNum(src.osd_duration_ms, def.osd_duration_ms, 1000, 15000, true),
    osd_position: pickEnum(src.osd_position, Object.values(OsdPosition), def.osd_position),

    enable_sound_cues: typeof src.enable_sound_cues === 'boolean' ? src.enable_sound_cues : def.enable_sound_cues,
    hotkey_label: typeof src.hotkey_label === 'string' && src.hotkey_label.trim() ? src.hotkey_label : def.hotkey_label,
    advanced_unlocked: typeof src.advanced_unlocked === 'boolean' ? src.advanced_unlocked : def.advanced_unlocked,
    present_threshold_manual:
      typeof src.present_threshold_manual === 'boolean'
        ? src.present_threshold_manual
        : def.present_threshold_manual,
    target_fps_floor: rawFpsFloor,
    spike_multiplier_manual:
      typeof src.spike_multiplier_manual === 'boolean'
        ? src.spike_multiplier_manual
        : def.spike_multiplier_manual,
    min_spike_delta_manual:
      typeof src.min_spike_delta_manual === 'boolean'
        ? src.min_spike_delta_manual
        : def.min_spike_delta_manual,
    ui_scale: nearestScale,
  };
}

/**
 * Exact port of stuttometer::apply_detection_preset from src/detection_presets.cpp
 */
export function applyDetectionPreset(preset: DetectionPreset, config: GuiConfig): GuiConfig {
  const next: GuiConfig = { ...config, detection_preset: preset };
  switch (preset) {
    case DetectionPreset.BALANCED:
      next.pacing_profile = PacingProfile.AUTO_ADAPTIVE;
      next.min_report_severity = ReportSeverity.WARNING;
      next.judder_min_alternations = 5;
      next.judder_swing_ratio = 0.5;
      next.dwm_min_missed_vblanks = 2;
      next.kernel_frame_stall_min_missed_vblanks = 2;
      break;
    case DetectionPreset.COMPETITIVE:
      next.pacing_profile = PacingProfile.AUTO_ADAPTIVE;
      next.min_report_severity = ReportSeverity.WARNING;
      next.judder_min_alternations = 3;
      next.judder_swing_ratio = 0.35;
      next.dwm_min_missed_vblanks = 1;
      next.kernel_frame_stall_min_missed_vblanks = 1;
      break;
    case DetectionPreset.CONSERVATIVE:
      next.pacing_profile = PacingProfile.CONSERVATIVE;
      next.min_report_severity = ReportSeverity.DANGER;
      next.judder_min_alternations = 8;
      next.judder_swing_ratio = 0.6;
      next.dwm_min_missed_vblanks = 3;
      next.kernel_frame_stall_min_missed_vblanks = 3;
      break;
    case DetectionPreset.FORENSIC:
      next.pacing_profile = PacingProfile.AUTO_ADAPTIVE;
      next.min_report_severity = ReportSeverity.ALL;
      next.judder_min_alternations = 3;
      next.judder_swing_ratio = 0.35;
      next.dwm_min_missed_vblanks = 1;
      next.kernel_frame_stall_min_missed_vblanks = 1;
      break;
    case DetectionPreset.CUSTOM:
      return next;
  }
  return next;
}

export function fpsToPresentThresholdMs(fps: number): number {
  if (!Number.isFinite(fps) || fps <= 0) {
    return DEFAULT_60HZ_VBLANK_MS;
  }
  const ms = 1000.0 / fps;
  return Math.max(2.0, Math.min(200.0, ms));
}

export function calculateEffectiveStaticThreshold(presentThresholdMs: number): number {
  const base = Number.isFinite(presentThresholdMs) && presentThresholdMs > 0
    ? presentThresholdMs
    : DEFAULT_60HZ_VBLANK_MS;
  return base * 1.05;
}

export function classifySeverity(
  trigger: TriggerInfo,
  vblankIntervalMs: number = DEFAULT_60HZ_VBLANK_MS,
): MetricSeverity {
  const ref = vblankIntervalMs > 0 ? vblankIntervalMs : DEFAULT_60HZ_VBLANK_MS;

  if (trigger.source === TriggerSource.AUDIO_GLITCH) {
    return trigger.duration_ms >= 20.0 ? MetricSeverity.DANGER : MetricSeverity.WARNING;
  }

  if (
    trigger.source === TriggerSource.FRAME_PACING_JUDDER ||
    trigger.reason === TriggerReason.CADENCE_JUDDER
  ) {
    const swing = trigger.judder_max_swing_q100 ?? 50;
    const alts = trigger.judder_alternations ?? 5;
    if (swing >= 65 || alts >= 10 || trigger.duration_ms >= 400.0) {
      return MetricSeverity.DANGER;
    }
    if (swing >= 40 || alts >= 4) {
      return MetricSeverity.WARNING;
    }
    return MetricSeverity.NORMAL;
  }

  if (trigger.source === TriggerSource.DWM_GLITCH) {
    const missed = trigger.missed_vblanks ?? Math.round(trigger.duration_ms / ref);
    if (missed >= 3) return MetricSeverity.DANGER;
    if (missed >= 2) return MetricSeverity.WARNING;
    return MetricSeverity.NORMAL;
  }

  const effectiveRef =
    trigger.baseline_avg_ms > 0 ? Math.max(ref, trigger.baseline_avg_ms) : ref;
  if (trigger.duration_ms + 0.05 >= 3.0 * effectiveRef) {
    return MetricSeverity.DANGER;
  }
  if (trigger.duration_ms + 0.05 >= 1.5 * effectiveRef) {
    return MetricSeverity.WARNING;
  }
  return MetricSeverity.NORMAL;
}

export function meetsMinSeverity(
  triggerSev: MetricSeverity,
  minSev: ReportSeverity,
): boolean {
  switch (minSev) {
    case ReportSeverity.ALL:
      return true;
    case ReportSeverity.WARNING:
      return triggerSev >= MetricSeverity.WARNING;
    case ReportSeverity.DANGER:
      return triggerSev >= MetricSeverity.DANGER;
  }
}

export function attributionTagForHypothesis(hypothesis: string): AttributionTag {
  switch (hypothesis) {
    case 'dpc_isr_spike':
    case 'disk_io_stall':
    case 'context_switch_interference':
    case 'page_fault_stall':
    case 'thermal_throttle':
    case 'antimalware_interference':
    case 'low_memory_working_set_trim_stall':
    case 'physical_memory_allocation_latency':
    case 'unprofiled_hardware_or_smi_stall':
      return AttributionTag.EXTERNAL_CONTENTION;
    case 'dwm_compositor_stall':
      return AttributionTag.DWM_COMPOSITION;
    case 'gpu_pipeline_stall':
    case 'd3d12_shader_pso_compilation_stall':
    case 'vram_exhaustion_paging_stall':
    case 'virtual_memory_allocation_stall':
    case 'frame_pacing_judder':
      return AttributionTag.GAME_ENGINE;
    default:
      return AttributionTag.UNKNOWN;
  }
}

export function triggerReasonDisplay(raw: string): string {
  switch (raw) {
    case TriggerReason.STATIC_THRESHOLD:
    case 'Static Threshold':
      return 'Static Threshold';
    case TriggerReason.RELATIVE_SPIKE:
    case 'Relative Spike':
      return 'Relative Spike';
    case TriggerReason.STATISTICAL_OUTLIER:
    case 'Statistical Outlier':
      return 'Statistical Outlier';
    case TriggerReason.CADENCE_JUDDER:
    case 'Cadence Judder':
      return 'Cadence Judder';
    case TriggerReason.AUDIO_BUFFER_UNDERRUN:
    case 'Audio Underrun':
      return 'Audio Underrun';
    case TriggerReason.DWM_COMPOSITOR_GLITCH:
    case 'DWM Compositor Glitch':
      return 'DWM Compositor Glitch';
    case TriggerReason.NONE:
    case 'None':
    case '':
      return 'None';
    default:
      return raw;
  }
}

export function triggerSourceDisplay(raw: string): string {
  switch (raw) {
    case TriggerSource.DXGI_PRESENT_STUTTER:
    case 'DXGI Present':
      return 'DXGI Present';
    case TriggerSource.AUDIO_GLITCH:
    case 'Audio Glitch':
      return 'Audio Glitch';
    case TriggerSource.MANUAL:
    case 'Manual':
      return 'Manual';
    case TriggerSource.KERNEL_FRAME_STALL:
    case 'Kernel Frame Stall':
      return 'Kernel Frame Stall';
    case TriggerSource.DWM_GLITCH:
    case 'DWM Glitch':
      return 'DWM Glitch';
    case TriggerSource.FRAME_PACING_JUDDER:
    case 'Pacing Judder':
      return 'Pacing Judder';
    case TriggerSource.NONE:
    case 'None':
    case '':
      return 'None';
    default:
      return raw;
  }
}

export function hypothesisDisplay(raw: string): string {
  switch (raw) {
    case 'dpc_isr_spike':
      return 'DPC / ISR Execution Spike';
    case 'disk_io_stall':
      return 'Disk I/O Latency Stall';
    case 'context_switch_interference':
      return 'Thread Preemption & Scheduling Contention';
    case 'gpu_pipeline_stall':
      return 'GPU Pipeline / Shader Execution Stall';
    case 'dwm_compositor_stall':
      return 'Desktop Window Manager (DWM) Compositor Stall';
    case 'page_fault_stall':
      return 'Hard Page Fault Latency Stall';
    case 'thermal_throttle':
      return 'Hardware Thermal Throttling';
    case 'antimalware_interference':
      return 'Antimalware Real-Time Scan Contention';
    case 'd3d12_shader_pso_compilation_stall':
      return 'D3D12 Shader / PSO Compilation Stall';
    case 'vram_exhaustion_paging_stall':
      return 'VRAM Eviction & PCIe Paging Stall';
    case 'virtual_memory_allocation_stall':
      return 'VirtualAlloc Allocation Latency Stall';
    case 'low_memory_working_set_trim_stall':
      return 'Low-Memory Working Set Trim Stall';
    case 'physical_memory_allocation_latency':
      return 'Contiguous Physical Memory Allocation Stall';
    case 'frame_pacing_judder':
      return 'Presentation Frame Pacing Judder';
    case 'unprofiled_hardware_or_smi_stall':
      return 'Unprofiled Hardware or Firmware SMI Stall';
    case 'insufficient_evidence':
      return 'Insufficient Diagnostic Evidence';
    case 'unattributed':
      return 'Unattributed Anomaly';
    case 'none':
    case 'None':
    case '':
      return 'None';
    case 'Other':
      return 'Other';
    default:
      return raw;
  }
}

export function attributionDisplayLabel(tag: AttributionTag): string {
  switch (tag) {
    case AttributionTag.GAME_ENGINE:
      return 'GAME ENGINE';
    case AttributionTag.DWM_COMPOSITION:
      return 'DWM COMPOSITION';
    case AttributionTag.EXTERNAL_CONTENTION:
      return 'EXTERNAL CONTENTION';
    case AttributionTag.UNKNOWN:
    default:
      return 'UNKNOWN';
  }
}

export function attributionShortLabel(tag: AttributionTag): string {
  switch (tag) {
    case AttributionTag.GAME_ENGINE:
      return 'Game Engine';
    case AttributionTag.DWM_COMPOSITION:
      return 'DWM Composition';
    case AttributionTag.EXTERNAL_CONTENTION:
      return 'External Contention';
    case AttributionTag.UNKNOWN:
    default:
      return 'Unknown';
  }
}

export function attributionColorHex(tag: AttributionTag): string {
  switch (tag) {
    case AttributionTag.GAME_ENGINE:
      return '#A87A3C';
    case AttributionTag.DWM_COMPOSITION:
      return '#9A64CD';
    case AttributionTag.EXTERNAL_CONTENTION:
      return '#A85A4A';
    case AttributionTag.UNKNOWN:
    default:
      return '#697382';
  }
}

export function severityColorHex(sev: MetricSeverity): string {
  switch (sev) {
    case MetricSeverity.DANGER:
      return '#EF4444';
    case MetricSeverity.WARNING:
      return '#F59E0B';
    case MetricSeverity.NORMAL:
    default:
      return '#F1F5F9';
  }
}

export function detectionPresetDisplay(preset: DetectionPreset): string {
  switch (preset) {
    case DetectionPreset.BALANCED:
      return 'Balanced';
    case DetectionPreset.COMPETITIVE:
      return 'Competitive';
    case DetectionPreset.CONSERVATIVE:
      return 'Conservative';
    case DetectionPreset.FORENSIC:
      return 'Forensic';
    case DetectionPreset.CUSTOM:
      return 'Custom';
  }
}

export function pacingProfileDisplay(profile: PacingProfile): string {
  switch (profile) {
    case PacingProfile.AUTO_ADAPTIVE:
      return 'Auto-Adaptive';
    case PacingProfile.HIGH_REFRESH:
      return 'High-Refresh';
    case PacingProfile.CONSERVATIVE:
      return 'Conservative';
  }
}
