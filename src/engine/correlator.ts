import {
  AttributionTag,
  Diagnosis,
  DiagnosticReport,
  EventContextClass,
  EvidenceItem,
  FrameTimelinePoint,
  GuiConfig,
  REPORT_SCHEMA_VERSION,
  TOOL_VERSION,
  TriggerInfo,
  TriggerReason,
  TriggerSource,
} from './types';
import {
  attributionDisplayLabel,
  attributionTagForHypothesis,
  classifySeverity,
  hypothesisDisplay,
  triggerReasonDisplay,
  triggerSourceDisplay,
} from './presets';

export interface CorrelateCandidate {
  hypothesis: string;
  summary: string;
  evidence: EvidenceItem[];
  threshold_ms: number;
  observed_ms: number;
  core_match: boolean;
  offset_ms: number;
}

export function scoreDiagnosis(candidate: CorrelateCandidate): Diagnosis {
  const ratio = candidate.threshold_ms > 0
    ? candidate.observed_ms / candidate.threshold_ms
    : 1.0;
  const duration_severity = Math.max(0.25, Math.min(1.0, 0.35 + Math.log2(Math.max(1.0, ratio)) * 0.28));
  const core_affinity_match = candidate.core_match ? 1.0 : 0.45;
  const absOffset = Math.abs(candidate.offset_ms);
  const temporal_proximity = Math.max(0.2, Math.min(1.0, 1.0 - absOffset / 260.0));

  const rawConfidence =
    duration_severity * 0.48 +
    core_affinity_match * 0.24 +
    temporal_proximity * 0.28;

  return {
    rank: 1,
    hypothesis: candidate.hypothesis,
    confidence: Math.round(Math.max(0.18, Math.min(0.98, rawConfidence)) * 100) / 100,
    summary: candidate.summary,
    factors: {
      duration_severity: Math.round(duration_severity * 100) / 100,
      core_affinity_match: Math.round(core_affinity_match * 100) / 100,
      temporal_proximity: Math.round(temporal_proximity * 100) / 100,
    },
    evidence: candidate.evidence,
  };
}

export function correlateWindow(params: {
  id: number;
  timestamp_utc: string;
  target_process: string;
  trigger: TriggerInfo;
  candidates: CorrelateCandidate[];
  frame_timeline: FrameTimelinePoint[];
  config: GuiConfig;
  hardware_vblank_ms: number;
  total_events: number;
  event_context_class?: EventContextClass;
}): DiagnosticReport {
  const scored = params.candidates
    .map(scoreDiagnosis)
    .sort((a, b) => b.confidence - a.confidence)
    .map((diag, idx) => ({ ...diag, rank: idx + 1 }));

  if (scored.length === 0) {
    scored.push({
      rank: 1,
      hypothesis: 'insufficient_evidence',
      confidence: 0.25,
      summary: 'No subsystem anomaly crossed correlation thresholds in the capture window.',
      factors: {
        duration_severity: 0.3,
        core_affinity_match: 0.2,
        temporal_proximity: 0.25,
      },
      evidence: [],
    });
  }

  const top = scored[0];
  const attribution =
    top.confidence >= 0.3
      ? attributionTagForHypothesis(top.hypothesis)
      : AttributionTag.UNKNOWN;

  const vblankRef =
    params.hardware_vblank_ms > 0
      ? params.hardware_vblank_ms
      : params.config.present_threshold_ms;
  const severity = classifySeverity(params.trigger, vblankRef);

  const contextClass = params.event_context_class ?? EventContextClass.GAMEPLAY;
  const isTransitionEligible =
    (params.trigger.source === TriggerSource.DXGI_PRESENT_STUTTER ||
      params.trigger.source === TriggerSource.KERNEL_FRAME_STALL) &&
    (params.trigger.reason === TriggerReason.RELATIVE_SPIKE ||
      params.trigger.reason === TriggerReason.STATIC_THRESHOLD);

  const policy_applied =
    params.config.enable_transition_salience &&
    isTransitionEligible &&
    (contextClass === EventContextClass.LOADING_SCREEN ||
      contextClass === EventContextClass.STATE_TRANSITION);

  let attributionProcess = params.target_process;
  if (attribution === AttributionTag.DWM_COMPOSITION) {
    attributionProcess = 'dwm.exe';
  } else if (attribution === AttributionTag.EXTERNAL_CONTENTION && top.evidence[0]?.driver_module) {
    attributionProcess = top.evidence[0].driver_module;
  }

  return {
    id: params.id,
    schema_version: REPORT_SCHEMA_VERSION,
    tool_version: TOOL_VERSION,
    timestamp_utc: params.timestamp_utc,
    trigger: params.trigger,
    target_process: params.target_process,
    window_pre_ms: params.config.window_pre_ms,
    window_post_ms: params.config.window_post_ms,
    present_threshold_ms: params.config.present_threshold_ms,
    hardware_vblank_ms: params.hardware_vblank_ms,
    provider_tier: params.config.provider_tier,
    redacted: false,
    severity,
    diagnoses: scored,
    attribution,
    attribution_pid: params.trigger.target_pid,
    attribution_process: attributionProcess,
    frame_timeline: params.frame_timeline,
    total_events: params.total_events,
    dropped_events: 0,
    event_context: {
      classification: contextClass,
      confidence: contextClass === EventContextClass.GAMEPLAY ? 0.91 : 0.84,
      policy_applied,
    },
  };
}

/**
 * Deterministic path & ID redaction matching Stuttometer's serialization-only policy:
 * remaps numeric PIDs/TIDs to 1, 2, 3..., scrubs Windows paths/usernames,
 * and preserves driver modules, game process names, and routine_address.
 */
export function scrubPaths(input: string): string {
  if (!input) return input;
  return input
    .replace(/"[A-Za-z]:\\[^"\n\r]+"/g, '"[PATH_REDACTED]"')
    .replace(/[A-Za-z]:\\[^\n\r\t"'`,;\]}><]+/g, '[PATH_REDACTED]')
    .replace(/\\\\[^\n\r\t"'`,;\]}><]+/g, '[PATH_REDACTED]')
    .replace(/\/(?:Users|home)\/[^\n\r\t"'`,;\]}><]+/g, '[PATH_REDACTED]');
}

export function redactReport(report: DiagnosticReport): DiagnosticReport {
  const pidMap = new Map<number, number>();
  let nextId = 1;
  const remap = (id: number): number => {
    if (!id) return 0;
    const existing = pidMap.get(id);
    if (existing !== undefined) return existing;
    const assigned = nextId++;
    pidMap.set(id, assigned);
    return assigned;
  };

  return {
    ...report,
    redacted: true,
    trigger: {
      ...report.trigger,
      target_pid: remap(report.trigger.target_pid),
      target_tid: remap(report.trigger.target_tid),
    },
    attribution_pid: remap(report.attribution_pid),
    diagnoses: report.diagnoses.map((d) => ({
      ...d,
      summary: scrubPaths(d.summary),
      evidence: d.evidence.map((ev) => ({
        ...ev,
        pid: remap(ev.pid),
        secondary_pid: ev.secondary_pid ? remap(ev.secondary_pid) : undefined,
        secondary_tid: ev.secondary_tid ? remap(ev.secondary_tid) : undefined,
        extra_info: scrubPaths(ev.extra_info),
      })),
    })),
  };
}

export function formatInspectorReport(report: DiagnosticReport, redact: boolean): string {
  const r = redact ? redactReport(report) : report;
  const lines: string[] = [];

  const ratio =
    r.trigger.baseline_avg_ms > 0
      ? (r.trigger.duration_ms / r.trigger.baseline_avg_ms).toFixed(2)
      : '1.00';

  lines.push(`=== STUTTOMETER DIAGNOSTIC REPORT #${r.id} (Schema v${r.schema_version}) ===`);
  lines.push(
    `Timestamp (UTC) : ${r.timestamp_utc}` +
    (r.redacted ? '  [REDACTED]' : ''),
  );
  lines.push(
    `Target Process  : ${r.target_process} (PID: ${r.trigger.target_pid}, TID: ${r.trigger.target_tid}, Core: ${r.trigger.cpu_core})`,
  );
  lines.push(
    `Trigger         : ${triggerReasonDisplay(r.trigger.reason)} via ${triggerSourceDisplay(r.trigger.source)}`,
  );
  lines.push(
    `Stall Duration  : ${r.trigger.duration_ms.toFixed(2)} ms (${ratio}x over ${r.trigger.baseline_avg_ms.toFixed(2)} ms baseline)`,
  );
  lines.push(
    `Attribution     : ${attributionDisplayLabel(r.attribution)} (${r.attribution_process || r.target_process})`,
  );
  if (r.event_context.classification !== EventContextClass.GAMEPLAY) {
    lines.push(
      `Event Context   : ${r.event_context.classification} (${Math.round(r.event_context.confidence * 100)}% conf` +
      (r.event_context.policy_applied ? ', suppressed by transition salience)' : ')'),
    );
  }
  lines.push(
    `Capture Window  : -${r.window_pre_ms.toFixed(0)} ms / +${r.window_post_ms.toFixed(0)} ms | Tier: ${r.provider_tier} | Events Analyzed: ${r.total_events.toLocaleString()}`,
  );
  lines.push('');
  lines.push('--- Ranked Root-Cause Hypotheses ---');

  for (const diag of r.diagnoses) {
    lines.push(
      `#${diag.rank}  ${hypothesisDisplay(diag.hypothesis)}  [${Math.round(diag.confidence * 100)}% confidence]`,
    );
    lines.push(`    Summary : ${diag.summary}`);
    lines.push(
      `    Factors : duration=${diag.factors.duration_severity.toFixed(2)}  core_affinity=${diag.factors.core_affinity_match.toFixed(2)}  temporal_proximity=${diag.factors.temporal_proximity.toFixed(2)}`,
    );
    if (diag.evidence.length > 0) {
      lines.push('    Evidence Timeline:');
      for (const ev of diag.evidence) {
        const offsetStr = `${ev.offset_from_trigger_ms >= 0 ? '+' : ''}${ev.offset_from_trigger_ms.toFixed(1)} ms`;
        const durStr =
          ev.duration_us >= 1000
            ? `${(ev.duration_us / 1000).toFixed(2)} ms`
            : `${ev.duration_us} us`;
        const modStr = ev.driver_module ? ` | ${ev.driver_module}` : '';
        const addrStr = ev.routine_address ? ` @ ${ev.routine_address}` : '';
        lines.push(
          `      [${offsetStr.padStart(8)}] ${ev.event_type} (${durStr}, Core ${ev.cpu_core}, PID ${ev.pid}${modStr}${addrStr})`,
        );
        if (ev.extra_info) {
          lines.push(`                 ${ev.extra_info}`);
        }
      }
    }
    lines.push('');
  }

  return lines.join('\n').trimEnd();
}

export function reportToJsonString(report: DiagnosticReport, redact: boolean): string {
  const payload = redact ? redactReport(report) : report;
  return JSON.stringify(payload, null, 2);
}
