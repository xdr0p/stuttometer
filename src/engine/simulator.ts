import {
  AttributionTag,
  DiagnosticReport,
  EventContextClass,
  FrameTimelinePoint,
  GuiConfig,
  MetricSeverity,
  ProviderTier,
  REPORT_SCHEMA_VERSION,
  TOOL_VERSION,
  TargetProcessOption,
  TriggerReason,
  TriggerSource,
} from './types';
import { CorrelateCandidate, correlateWindow } from './correlator';
import { attributionTagForHypothesis, classifySeverity, meetsMinSeverity } from './presets';

export const SIMULATED_PROCESSES: TargetProcessOption[] = [
  {
    pid: 0,
    name: '',
    label: 'All Processes (System-Wide)',
    nominal_fps: 142,
    display_hz: 200,
  },
  {
    pid: 14280,
    name: 'Cyberpunk2077.exe',
    label: 'Cyberpunk2077.exe (PID: 14280)',
    nominal_fps: 142,
    display_hz: 200,
  },
  {
    pid: 9844,
    name: 'EldenRing.exe',
    label: 'EldenRing.exe (PID: 9844)',
    nominal_fps: 60,
    display_hz: 200,
  },
  {
    pid: 6120,
    name: 'VALORANT-Win64-Shipping.exe',
    label: 'VALORANT-Win64-Shipping.exe (PID: 6120)',
    nominal_fps: 240,
    display_hz: 240,
  },
  {
    pid: 18420,
    name: 'AlanWake2.exe',
    label: 'AlanWake2.exe (PID: 18420)',
    nominal_fps: 96,
    display_hz: 144,
  },
];

interface StutterScenario {
  label: string;
  source: TriggerSource;
  reason: TriggerReason;
  durationMultiplier: number;
  fixedDurationMs?: number;
  cpuCore: number;
  tidOffset: number;
  eventContext: EventContextClass;
  buildCandidates: (
    proc: TargetProcessOption,
    durMs: number,
    core: number,
    config: GuiConfig,
  ) => CorrelateCandidate[];
  judderAlternations?: number;
  judderMaxSwingQ100?: number;
  missedVblanks?: number;
}

const SCENARIOS: StutterScenario[] = [
  {
    label: 'GPU Driver DPC Spike',
    source: TriggerSource.DXGI_PRESENT_STUTTER,
    reason: TriggerReason.RELATIVE_SPIKE,
    durationMultiplier: 4.8,
    cpuCore: 2,
    tidOffset: 312,
    eventContext: EventContextClass.GAMEPLAY,
    buildCandidates: (proc, durMs, core, config) => [
      {
        hypothesis: 'dpc_isr_spike',
        summary: `Long kernel DPC execution in nvlddmkm.sys delayed frame flip on Core ${core}`,
        threshold_ms: config.dpc_threshold_us / 1000,
        observed_ms: Math.max(2.4, durMs * 0.24),
        core_match: true,
        offset_ms: -4.2,
        evidence: [
          {
            event_type: 'DPC_EXECUTION',
            driver_module: 'nvlddmkm.sys',
            routine_address: '0xfffff8046c318a40',
            duration_us: Math.round(Math.max(2400, durMs * 240)),
            cpu_core: core,
            offset_from_trigger_ms: -4.2,
            extra_info: 'Deferred Procedure Call preempted DXGI present worker thread',
            pid: 4,
          },
          {
            event_type: 'ISR_EXECUTION',
            driver_module: 'nvlddmkm.sys',
            routine_address: '0xfffff8046c2910c0',
            duration_us: 840,
            cpu_core: core,
            offset_from_trigger_ms: -6.8,
            extra_info: 'Interrupt service routine burst ahead of DPC queue',
            pid: 4,
          },
        ],
      },
      {
        hypothesis: 'context_switch_interference',
        summary: `Render thread preempted on Core ${core} while driver DPC drained`,
        threshold_ms: config.cswitch_preempt_ms,
        observed_ms: Math.max(5.5, durMs * 0.19),
        core_match: true,
        offset_ms: -2.1,
        evidence: [
          {
            event_type: 'CSWITCH_PREEMPT',
            driver_module: 'ntoskrnl.exe',
            routine_address: '0xfffff80431044b10',
            duration_us: Math.round(Math.max(5500, durMs * 190)),
            cpu_core: core,
            offset_from_trigger_ms: -2.1,
            extra_info: `Preempted ${proc.name} render thread`,
            pid: 4,
            secondary_pid: proc.pid,
          },
        ],
      },
    ],
  },
  {
    label: 'Render Thread Game Engine Stall',
    source: TriggerSource.DXGI_PRESENT_STUTTER,
    reason: TriggerReason.RELATIVE_SPIKE,
    durationMultiplier: 3.1,
    cpuCore: 4,
    tidOffset: 1024,
    eventContext: EventContextClass.GAMEPLAY,
    buildCandidates: (proc, durMs, core, config) => [
      {
        hypothesis: 'gpu_pipeline_stall',
        summary: `Render thread execution stall on Core ${core}`,
        threshold_ms: config.present_threshold_ms,
        observed_ms: durMs,
        core_match: true,
        offset_ms: -1.4,
        evidence: [
          {
            event_type: 'DXGI_PRESENT_STALL',
            driver_module: proc.name,
            routine_address: '0x00007ff7a4182200',
            duration_us: Math.round(durMs * 1000),
            cpu_core: core,
            offset_from_trigger_ms: -1.4,
            extra_info: `Main thread stalled waiting on render command queue sync in ${proc.name}`,
            pid: proc.pid,
          },
        ],
      },
    ],
  },
  {
    label: 'D3D12 PSO Shader Compilation',
    source: TriggerSource.DXGI_PRESENT_STUTTER,
    reason: TriggerReason.RELATIVE_SPIKE,
    durationMultiplier: 4.1,
    cpuCore: 3,
    tidOffset: 540,
    eventContext: EventContextClass.GAMEPLAY,
    buildCandidates: (proc, durMs, core, config) => [
      {
        hypothesis: 'd3d12_shader_pso_compilation_stall',
        summary: 'Synchronous D3D12CreatePipelineState compilation stalled frame delivery',
        threshold_ms: config.d3d12_pso_threshold_ms,
        observed_ms: Math.max(12.0, durMs * 0.72),
        core_match: true,
        offset_ms: -8.6,
        evidence: [
          {
            event_type: 'D3D12_PSO_CREATE',
            driver_module: 'd3d12core.dll',
            routine_address: '0x00007ffca14089e0',
            duration_us: Math.round(Math.max(12000, durMs * 720)),
            cpu_core: core,
            offset_from_trigger_ms: -8.6,
            extra_info: `Runtime graphics PSO cache miss in C:\\Users\\Player\\AppData\\Local\\${proc.name.replace('.exe', '')}\\ShaderCache\\pso_0x4f9a.bin`,
            pid: proc.pid,
          },
        ],
      },
    ],
  },
  {
    label: 'DWM Compositor Glitch',
    source: TriggerSource.DWM_GLITCH,
    reason: TriggerReason.DWM_COMPOSITOR_GLITCH,
    durationMultiplier: 2.3,
    cpuCore: 1,
    tidOffset: 188,
    missedVblanks: 3,
    eventContext: EventContextClass.GAMEPLAY,
    buildCandidates: (_proc, durMs, core, config) => [
      {
        hypothesis: 'dwm_compositor_stall',
        summary: 'Desktop Window Manager missed 3 consecutive vblank composition deadlines',
        threshold_ms: config.present_threshold_ms,
        observed_ms: durMs,
        core_match: true,
        offset_ms: -0.9,
        evidence: [
          {
            event_type: 'DWM_SCHEDULE_GLITCH',
            driver_module: 'dwm.exe',
            routine_address: '0x00007ffcb4021910',
            duration_us: Math.round(durMs * 1000),
            cpu_core: core,
            offset_from_trigger_ms: -0.9,
            extra_info: 'Microsoft-Windows-Dwm-Core Task 17 Event 24 (missed_vblanks=3)',
            pid: 1624,
          },
        ],
      },
    ],
  },
  {
    label: 'Disk I/O Asset Streaming Stall',
    source: TriggerSource.DXGI_PRESENT_STUTTER,
    reason: TriggerReason.STATIC_THRESHOLD,
    durationMultiplier: 3.6,
    cpuCore: 5,
    tidOffset: 790,
    eventContext: EventContextClass.GAMEPLAY,
    buildCandidates: (proc, durMs, core, config) => [
      {
        hypothesis: 'disk_io_stall',
        summary: 'Synchronous storage read latency in storport.sys blocked asset streaming thread',
        threshold_ms: config.disk_threshold_ms,
        observed_ms: Math.max(24.0, durMs * 0.85),
        core_match: false,
        offset_ms: -18.5,
        evidence: [
          {
            event_type: 'DISK_IO_READ',
            driver_module: 'storport.sys',
            routine_address: '0xfffff8042e905f20',
            duration_us: Math.round(Math.max(24000, durMs * 850)),
            cpu_core: core,
            offset_from_trigger_ms: -18.5,
            extra_info: `Read 4.2 MB from C:\\Users\\Player\\Games\\${proc.name.replace('.exe', '')}\\archive\\chunk_042.pak`,
            pid: proc.pid,
          },
        ],
      },
    ],
  },
  {
    label: 'VRAM Eviction & PCIe Paging',
    source: TriggerSource.DXGI_PRESENT_STUTTER,
    reason: TriggerReason.RELATIVE_SPIKE,
    durationMultiplier: 4.3,
    cpuCore: 0,
    tidOffset: 412,
    eventContext: EventContextClass.GAMEPLAY,
    buildCandidates: (proc, durMs, core, config) => [
      {
        hypothesis: 'vram_exhaustion_paging_stall',
        summary: 'VidMm demoted 24 MB of active GPU allocations across PCIe bus',
        threshold_ms: Math.max(4.0, config.vram_demoted_threshold_mb),
        observed_ms: 24.0,
        core_match: true,
        offset_ms: -11.3,
        evidence: [
          {
            event_type: 'VIDMM_DEMOTION',
            driver_module: 'dxgmms2.sys',
            routine_address: '0xfffff80455a12300',
            duration_us: Math.round(durMs * 640),
            cpu_core: core,
            offset_from_trigger_ms: -11.3,
            extra_info: `VidMm budget overcommit: 24 MB demoted to system memory for ${proc.name}`,
            pid: proc.pid,
          },
        ],
      },
    ],
  },
  {
    label: 'Cadence Judder Episode',
    source: TriggerSource.FRAME_PACING_JUDDER,
    reason: TriggerReason.CADENCE_JUDDER,
    durationMultiplier: 1.0,
    fixedDurationMs: 268.4,
    cpuCore: 2,
    tidOffset: 224,
    judderAlternations: 7,
    judderMaxSwingQ100: 58,
    eventContext: EventContextClass.GAMEPLAY,
    buildCandidates: (proc, durMs, core) => [
      {
        hypothesis: 'frame_pacing_judder',
        summary: 'Sustained 7-frame alternating cadence swing (58% variance) detected across 268.4 ms',
        threshold_ms: 120.0,
        observed_ms: durMs,
        core_match: true,
        offset_ms: 0.0,
        evidence: [
          {
            event_type: 'CADENCE_JUDDER_EPISODE',
            driver_module: proc.name,
            routine_address: '0x00007ff7a4180040',
            duration_us: Math.round(durMs * 1000),
            cpu_core: core,
            offset_from_trigger_ms: 0.0,
            extra_info: 'Alternating short/long present intervals (58% max swing, 7 alternations)',
            pid: proc.pid,
          },
        ],
      },
    ],
  },
  {
    label: 'Audio Buffer Underrun Glitch',
    source: TriggerSource.AUDIO_GLITCH,
    reason: TriggerReason.AUDIO_BUFFER_UNDERRUN,
    durationMultiplier: 1.0,
    fixedDurationMs: 22.8,
    cpuCore: 0,
    tidOffset: 112,
    eventContext: EventContextClass.GAMEPLAY,
    buildCandidates: (_proc, durMs, core, config) => [
      {
        hypothesis: 'dpc_isr_spike',
        summary: 'Audio render underrun correlated with NDIS network driver DPC burst',
        threshold_ms: config.dpc_threshold_us / 1000,
        observed_ms: 4.1,
        core_match: true,
        offset_ms: -3.1,
        evidence: [
          {
            event_type: 'AUDIO_GLITCH_RENDER',
            driver_module: 'audiodg.exe',
            routine_address: '0x00007ffcb1204c80',
            duration_us: Math.round(durMs * 1000),
            cpu_core: core,
            offset_from_trigger_ms: 0.0,
            extra_info: 'Microsoft-Windows-Audio/GlitchDetection Event 36 (KS render underrun)',
            pid: 2840,
          },
          {
            event_type: 'DPC_EXECUTION',
            driver_module: 'ndis.sys',
            routine_address: '0xfffff8042b771490',
            duration_us: 4120,
            cpu_core: core,
            offset_from_trigger_ms: -3.1,
            extra_info: 'NDIS network miniport DPC delayed audio engine period',
            pid: 4,
          },
        ],
      },
    ],
  },
  {
    label: 'Loading Screen State Transition',
    source: TriggerSource.DXGI_PRESENT_STUTTER,
    reason: TriggerReason.STATIC_THRESHOLD,
    durationMultiplier: 5.4,
    cpuCore: 4,
    tidOffset: 902,
    eventContext: EventContextClass.LOADING_SCREEN,
    buildCandidates: (proc, durMs, core, config) => [
      {
        hypothesis: 'disk_io_stall',
        summary: 'Scene transition asset load and shader state teardown',
        threshold_ms: config.disk_threshold_ms,
        observed_ms: Math.max(30.0, durMs * 0.9),
        core_match: true,
        offset_ms: -12.0,
        evidence: [
          {
            event_type: 'DISK_IO_READ',
            driver_module: 'storport.sys',
            routine_address: '0xfffff8042e905f20',
            duration_us: Math.round(Math.max(30000, durMs * 900)),
            cpu_core: core,
            offset_from_trigger_ms: -12.0,
            extra_info: `Level stream read burst during scene transition for ${proc.name}`,
            pid: proc.pid,
          },
        ],
      },
    ],
  },
];

export function buildFrameTimeline(
  baselineMs: number,
  spikeDurationMs: number,
  presentThresholdMs: number,
  isJudder: boolean,
  pointCount: number = 128,
): FrameTimelinePoint[] {
  const points: FrameTimelinePoint[] = [];
  const anchorIdx = Math.floor(pointCount / 2);

  for (let i = 0; i < pointCount; i++) {
    const rel = i - anchorIdx;
    const wave = Math.sin(i * 0.65) * (baselineMs * 0.08);
    let dur = Math.max(1.5, baselineMs + wave);

    if (isJudder && rel >= -12 && rel <= 0) {
      dur = rel % 2 === 0 ? baselineMs * 1.55 : baselineMs * 0.68;
    } else if (i === anchorIdx) {
      dur = spikeDurationMs;
    }

    const offsetMs = rel * baselineMs;
    points.push({
      frame_index: i,
      relative_index: rel,
      duration_ms: Math.round(dur * 100) / 100,
      offset_from_trigger_ms: Math.round(offsetMs * 10) / 10,
      is_trigger_frame: i === anchorIdx,
      is_pacing_stall: dur >= baselineMs * 1.5,
      is_relative_spike: dur >= presentThresholdMs,
    });
  }

  return points;
}

export function generateSimulatedBatchFrames(
  nominalFps: number,
  count: number,
  seedOffset: number,
): number[] {
  const baseMs = 1000.0 / Math.max(30, nominalFps);
  const out: number[] = [];
  for (let i = 0; i < count; i++) {
    const jitter =
      Math.sin((seedOffset + i) * 0.91) * baseMs * 0.06 +
      Math.cos((seedOffset + i) * 0.37) * baseMs * 0.03;
    out.push(Math.max(1.8, baseMs + jitter));
  }
  return out;
}

export function generateSimulatedReport(params: {
  nextId: number;
  scenarioIndex: number;
  target: TargetProcessOption;
  config: GuiConfig;
  nowMs?: number;
}): DiagnosticReport | null {
  const { nextId, config } = params;
  const activeProc =
    params.target.pid !== 0
      ? params.target
      : SIMULATED_PROCESSES[1 + (params.scenarioIndex % (SIMULATED_PROCESSES.length - 1))];

  const availableScenarios = SCENARIOS.filter((s) => {
    if (s.source === TriggerSource.AUDIO_GLITCH && !config.enable_audio) return false;
    if (s.source === TriggerSource.FRAME_PACING_JUDDER && !config.enable_judder_detection) return false;
    return true;
  });

  const scenario = availableScenarios[params.scenarioIndex % availableScenarios.length];
  const baselineMs = 1000.0 / activeProc.nominal_fps;
  const vblankMs = 1000.0 / activeProc.display_hz;

  const durationMs =
    scenario.fixedDurationMs !== undefined
      ? scenario.fixedDurationMs
      : Math.round(
          Math.max(
            baselineMs * scenario.durationMultiplier,
            config.present_threshold_ms * 1.45,
          ) * 10,
        ) / 10;

  const now = params.nowMs ?? Date.now();
  const trigger = {
    source: scenario.source,
    reason: scenario.reason,
    duration_ms: durationMs,
    baseline_avg_ms: Math.round(baselineMs * 100) / 100,
    target_pid: activeProc.pid,
    target_tid: activeProc.pid + scenario.tidOffset,
    cpu_core: scenario.cpuCore,
    trigger_timestamp_ms: now,
    judder_alternations: scenario.judderAlternations,
    judder_max_swing_q100: scenario.judderMaxSwingQ100,
    missed_vblanks: scenario.missedVblanks,
  };

  const sev = classifySeverity(trigger, vblankMs);
  if (!meetsMinSeverity(sev, config.min_report_severity)) {
    return null;
  }

  const isJudder = scenario.reason === TriggerReason.CADENCE_JUDDER;
  const timeline = buildFrameTimeline(
    baselineMs,
    isJudder ? baselineMs * 1.65 : durationMs,
    config.present_threshold_ms,
    isJudder,
  );

  const candidates = scenario.buildCandidates(activeProc, durationMs, scenario.cpuCore, config);
  const totalEvents = 1480 + ((params.scenarioIndex * 317) % 1900);

  return correlateWindow({
    id: nextId,
    timestamp_utc: new Date(now).toISOString().replace('T', ' ').replace(/\.\d+Z$/, ' UTC'),
    target_process: activeProc.name,
    trigger,
    candidates,
    frame_timeline: timeline,
    config,
    hardware_vblank_ms: vblankMs,
    total_events: totalEvents,
    event_context_class: scenario.eventContext,
  });
}

export interface ImportedTraceResult {
  reports: DiagnosticReport[];
  extractedFramesMs: number[];
  durationMs: number;
}

const VALID_SOURCES = new Set<string>(Object.values(TriggerSource));
const VALID_REASONS = new Set<string>(Object.values(TriggerReason));
const VALID_TIERS = new Set<string>(['minimal', 'standard', 'full']);
const VALID_CONTEXTS = new Set<string>(Object.values(EventContextClass));

function normalizeImportedReport(
  raw: Record<string, unknown>,
  assignedId: number,
): DiagnosticReport {
  const trig = (raw.trigger ?? {}) as Record<string, unknown>;
  const durationMs = Number(trig.duration_ms ?? 25.0);
  const baselineMs = Number(trig.baseline_avg_ms ?? 16.67);
  const vblankMs = Number(raw.hardware_vblank_ms ?? 16.67);

  const rawSource = String(trig.source ?? '');
  const source = VALID_SOURCES.has(rawSource)
    ? (rawSource as TriggerSource)
    : TriggerSource.DXGI_PRESENT_STUTTER;

  const rawReason = String(trig.reason ?? '');
  const reason = VALID_REASONS.has(rawReason)
    ? (rawReason as TriggerReason)
    : TriggerReason.RELATIVE_SPIKE;

  const parsedTs =
    typeof trig.trigger_timestamp_ms === 'number' && Number.isFinite(trig.trigger_timestamp_ms)
      ? trig.trigger_timestamp_ms
      : typeof raw.timestamp_utc === 'string' && Number.isFinite(Date.parse(raw.timestamp_utc))
        ? Date.parse(raw.timestamp_utc)
        : Date.now();

  const triggerInfo = {
    source,
    reason,
    duration_ms: Number.isFinite(durationMs) && durationMs > 0 ? durationMs : 25.0,
    baseline_avg_ms: Number.isFinite(baselineMs) && baselineMs > 0 ? baselineMs : 16.67,
    target_pid: Number.isFinite(Number(trig.target_pid)) ? Number(trig.target_pid) : 0,
    target_tid: Number.isFinite(Number(trig.target_tid)) ? Number(trig.target_tid) : 0,
    cpu_core: Number.isFinite(Number(trig.cpu_core)) ? Number(trig.cpu_core) : 0,
    trigger_timestamp_ms: parsedTs,
  };

  const diagnosesRaw = Array.isArray(raw.diagnoses) ? raw.diagnoses : [];
  const diagnoses = diagnosesRaw.map((d, dIdx) => {
    const diag = (d ?? {}) as Record<string, unknown>;
    const factors = (diag.factors ?? {}) as Record<string, unknown>;
    const evArr = Array.isArray(diag.evidence) ? diag.evidence : [];
    return {
      rank: Number(diag.rank ?? dIdx + 1),
      hypothesis: String(diag.hypothesis ?? 'unattributed'),
      confidence: Number.isFinite(Number(diag.confidence)) ? Number(diag.confidence) : 0.5,
      summary: String(diag.summary ?? 'Imported diagnostic hypothesis'),
      factors: {
        duration_severity: Number(factors.duration_severity ?? 0.5),
        core_affinity_match: Number(factors.core_affinity_match ?? 0.5),
        temporal_proximity: Number(factors.temporal_proximity ?? 0.5),
      },
      evidence: evArr.map((ev) => {
        const e = (ev ?? {}) as Record<string, unknown>;
        return {
          event_type: String(e.event_type ?? 'ETW_EVENT'),
          driver_module: String(e.driver_module ?? ''),
          routine_address: String(e.routine_address ?? ''),
          duration_us: Number(e.duration_us ?? 0),
          cpu_core: Number(e.cpu_core ?? 0),
          offset_from_trigger_ms: Number(e.offset_from_trigger_ms ?? 0),
          extra_info: String(e.extra_info ?? ''),
          pid: Number(e.pid ?? 0),
        };
      }),
    };
  });

  const topHyp = diagnoses[0]?.hypothesis ?? 'unattributed';
  const rawAttr = String(raw.attribution ?? '');
  const attribution = Object.values(AttributionTag).includes(rawAttr as AttributionTag)
    ? (rawAttr as AttributionTag)
    : attributionTagForHypothesis(topHyp);

  const timelineRaw = Array.isArray(raw.frame_timeline) ? raw.frame_timeline : [];
  const frame_timeline: FrameTimelinePoint[] =
    timelineRaw.length > 0
      ? timelineRaw.map((pt, pIdx) => {
          const p = (pt ?? {}) as Record<string, unknown>;
          return {
            frame_index: Number(p.frame_index ?? pIdx),
            relative_index: Number(p.relative_index ?? pIdx - Math.floor(timelineRaw.length / 2)),
            duration_ms: Number(p.duration_ms ?? triggerInfo.baseline_avg_ms),
            offset_from_trigger_ms: Number(p.offset_from_trigger_ms ?? 0),
            is_trigger_frame: Boolean(p.is_trigger_frame),
            is_pacing_stall: Boolean(p.is_pacing_stall),
            is_relative_spike: Boolean(p.is_relative_spike),
          };
        })
      : buildFrameTimeline(
          triggerInfo.baseline_avg_ms,
          triggerInfo.duration_ms,
          Number(raw.present_threshold_ms ?? 16.67),
          triggerInfo.reason === TriggerReason.CADENCE_JUDDER,
        );

  const rawSeverity = raw.severity;
  const severity =
    typeof rawSeverity === 'number' && rawSeverity >= 0 && rawSeverity <= 2
      ? (rawSeverity as MetricSeverity)
      : classifySeverity(triggerInfo, vblankMs);

  const rawTier = String(raw.provider_tier ?? 'standard').toLowerCase();
  const provider_tier: ProviderTier = VALID_TIERS.has(rawTier)
    ? (rawTier as ProviderTier)
    : 'standard';

  const rawCtx = (raw.event_context ?? {}) as Record<string, unknown>;
  const rawCtxClass = String(rawCtx.classification ?? '');
  const classification = VALID_CONTEXTS.has(rawCtxClass)
    ? (rawCtxClass as EventContextClass)
    : EventContextClass.GAMEPLAY;

  return {
    id: assignedId,
    schema_version: String(raw.schema_version ?? REPORT_SCHEMA_VERSION),
    tool_version: String(raw.tool_version ?? TOOL_VERSION),
    timestamp_utc: String(raw.timestamp_utc ?? new Date(parsedTs).toISOString()),
    trigger: triggerInfo,
    target_process: String(raw.target_process ?? 'Unknown.exe'),
    window_pre_ms: Number(raw.window_pre_ms ?? 250),
    window_post_ms: Number(raw.window_post_ms ?? 30),
    present_threshold_ms: Number(raw.present_threshold_ms ?? 16.67),
    hardware_vblank_ms: Number.isFinite(vblankMs) && vblankMs > 0 ? vblankMs : 16.67,
    provider_tier,
    redacted: Boolean(raw.redacted),
    severity,
    diagnoses:
      diagnoses.length > 0
        ? diagnoses
        : [
            {
              rank: 1,
              hypothesis: 'unattributed',
              confidence: 0.3,
              summary: 'Imported report without detailed hypotheses',
              factors: { duration_severity: 0.3, core_affinity_match: 0.3, temporal_proximity: 0.3 },
              evidence: [],
            },
          ],
    attribution,
    attribution_pid: Number(raw.attribution_pid ?? triggerInfo.target_pid),
    attribution_process: String(raw.attribution_process ?? raw.target_process ?? ''),
    frame_timeline,
    total_events: Number(raw.total_events ?? 0),
    dropped_events: Number(raw.dropped_events ?? 0),
    event_context: {
      classification,
      confidence: Number.isFinite(Number(rawCtx.confidence)) ? Number(rawCtx.confidence) : 0.9,
      policy_applied: Boolean(rawCtx.policy_applied),
    },
  };
}

/**
 * Parses single DiagnosticReport JSON (v1.6), SessionBundle JSON (v1.1),
 * or multi-line JSONL session bundles (stutto_session_*.jsonl).
 */
export function parseImportedStuttometerTrace(
  rawText: string,
  startingId: number,
): ImportedTraceResult {
  const trimmed = rawText.trim();
  if (!trimmed) {
    throw new Error('Selected trace file is empty');
  }

  const rawReports: Record<string, unknown>[] = [];
  let durationMs = 0;

  const trySingleJson = (): boolean => {
    try {
      const parsed: unknown = JSON.parse(trimmed);
      if (!parsed || typeof parsed !== 'object') return false;
      const obj = parsed as Record<string, unknown>;

      if (Array.isArray(obj.reports)) {
        for (const item of obj.reports) {
          if (item && typeof item === 'object') {
            rawReports.push(item as Record<string, unknown>);
          }
        }
        const bench = obj.benchmark_summary as Record<string, unknown> | undefined;
        if (bench && typeof bench.duration_ms === 'number' && Number.isFinite(bench.duration_ms)) {
          durationMs = bench.duration_ms;
        }
        return true;
      }

      if (obj.trigger && typeof obj.trigger === 'object') {
        rawReports.push(obj);
        return true;
      }
      return false;
    } catch {
      return false;
    }
  };

  if (!trySingleJson()) {
    // Attempt multi-line JSONL / NDJSON session bundle parsing
    const lines = trimmed.split(/\r?\n/).filter((l) => l.trim().length > 0);
    let parsedAnyLine = false;
    for (const line of lines) {
      let item: unknown;
      try {
        item = JSON.parse(line);
      } catch {
        continue;
      }
      if (!item || typeof item !== 'object') continue;
      parsedAnyLine = true;
      const obj = item as Record<string, unknown>;

      // Handle wrapped JSONL lines like { type: "report", report: {...} } or bare report objects
      if (obj.report && typeof obj.report === 'object') {
        rawReports.push(obj.report as Record<string, unknown>);
      } else if (obj.trigger && typeof obj.trigger === 'object') {
        rawReports.push(obj);
      } else if (obj.type === 'summary' && typeof obj.duration_ms === 'number') {
        durationMs = obj.duration_ms;
      } else if (obj.benchmark_summary && typeof obj.benchmark_summary === 'object') {
        const b = obj.benchmark_summary as Record<string, unknown>;
        if (typeof b.duration_ms === 'number') durationMs = b.duration_ms;
      }
    }
    if (!parsedAnyLine || rawReports.length === 0) {
      throw new Error('File is not a recognized Stuttometer JSON or JSONL report/session bundle');
    }
  }

  const reports = rawReports.map((raw, idx) => normalizeImportedReport(raw, startingId + idx));
  const extractedFramesMs: number[] = [];
  for (const r of reports) {
    for (const pt of r.frame_timeline) {
      if (Number.isFinite(pt.duration_ms) && pt.duration_ms > 0) {
        extractedFramesMs.push(pt.duration_ms);
      }
    }
  }

  if (durationMs <= 0 && extractedFramesMs.length > 0) {
    durationMs = extractedFramesMs.reduce((sum, d) => sum + d, 0);
  }

  return { reports, extractedFramesMs, durationMs };
}

export function parseImportedStuttometerJson(
  rawText: string,
  startingId: number,
): DiagnosticReport[] {
  return parseImportedStuttometerTrace(rawText, startingId).reports;
}
