export const TOOL_NAME = 'Stuttometer';
export const TOOL_VERSION = '0.16.2';
export const REPORT_SCHEMA_VERSION = '1.6';
export const BENCHMARK_SCHEMA_VERSION = '1.5';
export const SESSION_SCHEMA_VERSION = '1.1';
export const DEFAULT_60HZ_VBLANK_MS = 16.6667;
export const PAUSE_CEILING_MS = 2000.0;

export enum DetectionPreset {
  BALANCED = 'balanced',
  COMPETITIVE = 'competitive',
  CONSERVATIVE = 'conservative',
  FORENSIC = 'forensic',
  CUSTOM = 'custom',
}

export enum FrameTriggerMode {
  HYBRID = 'hybrid',
  DYNAMIC = 'dynamic',
  STATIC = 'static',
}

export enum PacingProfile {
  AUTO_ADAPTIVE = 'auto',
  HIGH_REFRESH = 'high-refresh',
  CONSERVATIVE = 'conservative',
}

export enum ReportSeverity {
  ALL = 'all',
  WARNING = 'warning',
  DANGER = 'danger',
}

export enum MetricSeverity {
  NORMAL = 0,
  WARNING = 1,
  DANGER = 2,
}

export enum AttributionTag {
  GAME_ENGINE = 'GAME_ENGINE',
  DWM_COMPOSITION = 'DWM_COMPOSITION',
  EXTERNAL_CONTENTION = 'EXTERNAL_CONTENTION',
  UNKNOWN = 'UNKNOWN',
}

export enum TriggerSource {
  NONE = 'NONE',
  DXGI_PRESENT_STUTTER = 'DXGI_PRESENT_STUTTER',
  AUDIO_GLITCH = 'AUDIO_GLITCH',
  MANUAL = 'MANUAL',
  KERNEL_FRAME_STALL = 'KERNEL_FRAME_STALL',
  DWM_GLITCH = 'DWM_GLITCH',
  FRAME_PACING_JUDDER = 'FRAME_PACING_JUDDER',
}

export enum TriggerReason {
  NONE = 'NONE',
  STATIC_THRESHOLD = 'STATIC_THRESHOLD',
  RELATIVE_SPIKE = 'RELATIVE_SPIKE',
  STATISTICAL_OUTLIER = 'STATISTICAL_OUTLIER',
  CADENCE_JUDDER = 'CADENCE_JUDDER',
  AUDIO_BUFFER_UNDERRUN = 'AUDIO_BUFFER_UNDERRUN',
  DWM_COMPOSITOR_GLITCH = 'DWM_COMPOSITOR_GLITCH',
}

export enum EventContextClass {
  UNCLASSIFIED = 'UNCLASSIFIED',
  GAMEPLAY = 'GAMEPLAY',
  STATE_TRANSITION = 'STATE_TRANSITION',
  LOADING_SCREEN = 'LOADING_SCREEN',
}

export enum OsdPosition {
  TOP_RIGHT = 'top-right',
  BOTTOM_RIGHT = 'bottom-right',
  TOP_LEFT = 'top-left',
  BOTTOM_LEFT = 'bottom-left',
}

export enum AutoSaveMode {
  PER_TRIGGER = 'per_trigger',
  SESSION_BUNDLE = 'session_bundle',
}

export type ProviderTier = 'minimal' | 'standard' | 'full';

export interface GuiConfig {
  detection_preset: DetectionPreset;
  min_report_severity: ReportSeverity;
  min_osd_severity: ReportSeverity;
  list_severity_filter: ReportSeverity;
  dwm_min_missed_vblanks: number;
  kernel_frame_stall_min_missed_vblanks: number;

  window_pre_ms: number;
  window_post_ms: number;
  present_threshold_ms: number;
  cooldown_ms: number;
  enable_audio: boolean;
  provider_tier: ProviderTier;
  buffer_slots: number;

  dpc_threshold_us: number;
  isr_threshold_us: number;
  disk_threshold_ms: number;
  cswitch_preempt_ms: number;
  smi_severity_threshold_ms: number;
  d3d12_pso_threshold_ms: number;
  vram_demoted_threshold_mb: number;
  mem_alloc_threshold_mb: number;
  mem_trim_threshold_mb: number;
  mem_physical_latency_us: number;

  target_pid: number;
  target_process_name: string;
  redact: boolean;
  auto_save_reports: boolean;
  auto_save_mode: AutoSaveMode;
  output_dir: string;

  frame_trigger_mode: FrameTriggerMode;
  pacing_profile: PacingProfile;
  spike_multiplier: number;
  min_spike_delta_ms: number;
  enable_judder_detection: boolean;
  judder_swing_ratio: number;
  judder_min_alternations: number;
  enable_transition_salience: boolean;

  enable_osd: boolean;
  osd_duration_ms: number;
  osd_position: OsdPosition;

  enable_sound_cues: boolean;
  hotkey_label: string;
  advanced_unlocked: boolean;
  present_threshold_manual: boolean;
  target_fps_floor: number | null;
  spike_multiplier_manual: boolean;
  min_spike_delta_manual: boolean;
  ui_scale: number;
}

export interface ConfidenceFactors {
  duration_severity: number;
  core_affinity_match: number;
  temporal_proximity: number;
}

export interface EvidenceItem {
  event_type: string;
  driver_module: string;
  routine_address: string;
  duration_us: number;
  cpu_core: number;
  offset_from_trigger_ms: number;
  extra_info: string;
  pid: number;
  secondary_pid?: number;
  secondary_tid?: number;
}

export interface Diagnosis {
  rank: number;
  hypothesis: string;
  confidence: number;
  summary: string;
  factors: ConfidenceFactors;
  evidence: EvidenceItem[];
}

export interface FrameTimelinePoint {
  frame_index: number;
  relative_index: number;
  duration_ms: number;
  offset_from_trigger_ms: number;
  is_trigger_frame: boolean;
  is_pacing_stall: boolean;
  is_relative_spike: boolean;
}

export interface TriggerInfo {
  source: TriggerSource;
  reason: TriggerReason;
  duration_ms: number;
  baseline_avg_ms: number;
  target_pid: number;
  target_tid: number;
  cpu_core: number;
  trigger_timestamp_ms: number;
  judder_alternations?: number;
  judder_max_swing_q100?: number;
  missed_vblanks?: number;
}

export interface EventContextInfo {
  classification: EventContextClass;
  confidence: number;
  policy_applied: boolean;
}

export interface DiagnosticReport {
  id: number;
  schema_version: string;
  tool_version: string;
  timestamp_utc: string;
  trigger: TriggerInfo;
  target_process: string;
  window_pre_ms: number;
  window_post_ms: number;
  present_threshold_ms: number;
  hardware_vblank_ms: number;
  provider_tier: ProviderTier;
  redacted: boolean;
  severity: MetricSeverity;
  diagnoses: Diagnosis[];
  attribution: AttributionTag;
  attribution_pid: number;
  attribution_process: string;
  frame_timeline: FrameTimelinePoint[];
  total_events: number;
  dropped_events: number;
  event_context: EventContextInfo;
}

export interface CulpritStat {
  hypothesis: string;
  top_driver_module: string;
  count: number;
  total_stall_ms: number;
  avg_confidence_pct: number;
  stall_pct: number;
}

export interface TagStat {
  tag: AttributionTag;
  count: number;
  total_stall_ms: number;
  stall_pct: number;
}

export interface BenchmarkFrametimes {
  avg_fps: number;
  p99_frametime_ms: number;
  low_1pct_fps: number;
  p999_frametime_ms: number;
  low_01pct_fps: number;
  max_frametime_ms: number;
}

export interface PeriodicTrend {
  detected: boolean;
  interval_sec: number;
  jitter_sec: number;
  matched_count: number;
  total_count: number;
  confidence: number;
}

export type BindingFloorSource = 'NONE' | 'DYNAMIC' | 'STATIC';

export interface BenchmarkSummary {
  schema_version: string;
  target_process: string;
  target_pid: number;
  is_monitor_all: boolean;
  duration_ms: number;
  total_frames: number;
  stutters_detected: number;
  minor_stutters: number;
  minor_stall_ms: number;
  suppressed_transitions: number;
  total_triggers: number;
  audio_glitches_detected: number;
  dropped_pause_frames: number;
  redacted: boolean;
  frametimes: BenchmarkFrametimes;
  net_stall_ms: number;
  worst_stutter_ms: number;
  worst_stutter_hypothesis: string;
  judder_episodes: number;
  judder_total_span_ms: number;
  worst_judder_span_ms: number;
  periodic_trend: PeriodicTrend;
  pacing_profile: PacingProfile;
  binding_floor_source: BindingFloorSource;
  rolling_baseline_ms: number;
  rolling_fps: number;
  estimated_dynamic_floor_ms: number;
  static_floor_ms: number;
  estimated_binding_floor_ms: number;
  spike_multiplier: number;
  present_threshold_ms: number;
  culprits: CulpritStat[];
  tag_stats: TagStat[];
}

export interface SessionBundle {
  session_schema: string;
  tool_version: string;
  exported_utc: string;
  redacted: boolean;
  config_snapshot: GuiConfig;
  benchmark_summary: BenchmarkSummary;
  reports: DiagnosticReport[];
}

export interface TargetProcessOption {
  pid: number;
  name: string;
  label: string;
  nominal_fps: number;
  display_hz: number;
}
