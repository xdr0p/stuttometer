import {
  AttributionTag,
  BENCHMARK_SCHEMA_VERSION,
  BenchmarkSummary,
  BindingFloorSource,
  CulpritStat,
  DiagnosticReport,
  EventContextClass,
  FrameTriggerMode,
  GuiConfig,
  MetricSeverity,
  PAUSE_CEILING_MS,
  PeriodicTrend,
  SESSION_SCHEMA_VERSION,
  SessionBundle,
  TOOL_VERSION,
  TagStat,
  TriggerReason,
  TriggerSource,
} from './types';
import {
  calculateEffectiveStaticThreshold,
  hypothesisDisplay,
  pacingProfileDisplay,
} from './presets';
import { redactReport } from './correlator';

export interface BenchmarkInput {
  frameDurationsMs: number[];
  reports: DiagnosticReport[];
  durationMs: number;
  targetProcess: string;
  targetPid: number;
  config: GuiConfig;
  redact?: boolean;
}

/**
 * Detects recurring periodic stutter intervals (e.g. background polling every ~15s or ~60s).
 * Requires >= 4 timestamps and >= 3 matched cycles within relative tolerance.
 */
export function detectPeriodicTrend(timestampsMs: readonly number[]): PeriodicTrend {
  const empty: PeriodicTrend = {
    detected: false,
    interval_sec: 0,
    jitter_sec: 0,
    matched_count: 0,
    total_count: timestampsMs.length,
    confidence: 0,
  };

  if (timestampsMs.length < 4) return empty;

  const sorted = [...timestampsMs]
    .filter((t) => Number.isFinite(t) && t >= 0)
    .sort((a, b) => a - b);
  if (sorted.length < 4) return empty;

  const base = sorted[0];
  const timesSec = sorted.map((t) => (t - base) / 1000.0);
  const n = timesSec.length;

  const deltas: number[] = [];
  for (let i = 0; i < n; i++) {
    const end = Math.min(n, i + 8);
    for (let j = i + 1; j < end; j++) {
      const d = timesSec[j] - timesSec[i];
      if (d >= 2.0 && d <= 300.0) {
        deltas.push(d);
      }
    }
  }
  if (deltas.length < 2) return empty;
  deltas.sort((a, b) => a - b);

  // Collect candidate median periods from sliding tolerance clusters
  const candidates: number[] = [];
  for (let i = 0; i < deltas.length; i++) {
    const d0 = deltas[i];
    const tol = Math.max(0.25, Math.min(2.5, d0 * 0.08));
    let j = i;
    while (j < deltas.length && deltas[j] <= d0 + 2 * tol) j++;
    if (j - i >= 2) {
      const med = deltas[i + Math.floor((j - i) / 2)];
      if (!candidates.some((c) => Math.abs(c - med) <= tol)) {
        candidates.push(med);
      }
    }
  }

  let bestScore = -1;
  let best = empty;

  for (const period of candidates) {
    const tol = Math.max(0.25, Math.min(2.5, period * 0.08));
    for (let aIdx = 0; aIdx < Math.min(n, 4); aIdx++) {
      const anchor = timesSec[aIdx];
      const matchedByCycle = new Map<number, { t: number; res: number }>();

      for (const t of timesSec) {
        const k = Math.round((t - anchor) / period);
        const expected = anchor + k * period;
        const res = Math.abs(t - expected);
        if (res <= tol) {
          const prev = matchedByCycle.get(k);
          if (!prev || res < prev.res) {
            matchedByCycle.set(k, { t, res });
          }
        }
      }

      const m = matchedByCycle.size;
      if (m < 4) continue;

      const cycles = Array.from(matchedByCycle.keys()).sort((a, b) => a - b);
      const span = cycles[cycles.length - 1] - cycles[0] + 1;
      if (span <= 0) continue;

      let adjacentPairs = 0;
      for (let i = 1; i < cycles.length; i++) {
        if (cycles[i] - cycles[i - 1] === 1) adjacentPairs += 1;
      }

      const occ = m / span;
      const frac = m / n;
      if (occ < 0.6 || frac < 0.5 || adjacentPairs < 2) continue;

      let sumSqRes = 0;
      for (const entry of matchedByCycle.values()) {
        sumSqRes += entry.res * entry.res;
      }
      const jitterSec = Math.sqrt(sumSqRes / m);
      const normJitter = Math.min(1.0, jitterSec / tol);
      const score = m * occ * (1.0 - 0.15 * normJitter);

      if (score > bestScore) {
        bestScore = score;
        best = {
          detected: true,
          interval_sec: Math.round(period * 10) / 10,
          jitter_sec: Math.round(jitterSec * 100) / 100,
          matched_count: m,
          total_count: n,
          confidence: Math.round(Math.max(0.5, Math.min(0.95, 0.5 + 0.2 * frac + 0.2 * occ + 0.1 * (1 - normJitter))) * 100) / 100,
        };
      }
    }
  }

  return best;
}

/**
 * Port of SessionBenchmark::get_summary() from src/session_benchmark.cpp
 */
export function computeBenchmarkSummary(input: BenchmarkInput): BenchmarkSummary {
  const { config } = input;
  const redact = Boolean(input.redact);
  const validFrames: number[] = [];
  let droppedPauseFrames = 0;

  for (const dur of input.frameDurationsMs) {
    if (!Number.isFinite(dur) || dur <= 0) continue;
    if (dur >= PAUSE_CEILING_MS) {
      droppedPauseFrames += 1;
      continue;
    }
    validFrames.push(dur);
  }

  const totalFrames = validFrames.length;
  let avgFps = 0;
  let p99Ms = 0;
  let low1PctFps = 0;
  let p999Ms = 0;
  let low01PctFps = 0;
  let maxFrametimeMs = 0;
  let rollingBaselineMs = 0;

  if (totalFrames > 0) {
    const sumMs = validFrames.reduce((acc, v) => acc + v, 0);
    const avgMs = sumMs / totalFrames;
    avgFps = avgMs > 0 ? 1000.0 / avgMs : 0;

    const sorted = [...validFrames].sort((a, b) => a - b);
    maxFrametimeMs = sorted[sorted.length - 1];

    const trimEnd = Math.max(1, Math.floor(sorted.length * 0.98));
    let trimSum = 0;
    for (let i = 0; i < trimEnd; i++) trimSum += sorted[i];
    rollingBaselineMs = trimSum / trimEnd;

    if (totalFrames >= 100) {
      const idx99 = Math.min(sorted.length - 1, Math.floor(sorted.length * 0.99));
      p99Ms = sorted[idx99];
      low1PctFps = p99Ms > 0 ? 1000.0 / p99Ms : 0;
    }

    if (totalFrames >= 1000) {
      const idx999 = Math.min(sorted.length - 1, Math.floor(sorted.length * 0.999));
      p999Ms = sorted[idx999];
      low01PctFps = p999Ms > 0 ? 1000.0 / p999Ms : 0;
    }
  }

  let stuttersDetected = 0;
  let minorStutters = 0;
  let minorStallMs = 0;
  let suppressedTransitions = 0;
  let audioGlitchesDetected = 0;
  let netStallMs = 0;
  let worstStutterMs = 0;
  let worstStutterHypothesis = '';
  let judderEpisodes = 0;
  let judderTotalSpanMs = 0;
  let worstJudderSpanMs = 0;
  let attributedStallMs = 0;
  const spikeTimestampsMs: number[] = [];

  interface HypAccum {
    hypothesis: string;
    count: number;
    totalStallMs: number;
    totalConf: number;
    driverCounts: Map<string, number>;
  }
  const hypMap = new Map<string, HypAccum>();
  const tagMap = new Map<AttributionTag, { count: number; totalStallMs: number }>();

  for (const report of input.reports) {
    if (
      report.event_context.policy_applied &&
      (report.event_context.classification === EventContextClass.LOADING_SCREEN ||
        report.event_context.classification === EventContextClass.STATE_TRANSITION)
    ) {
      suppressedTransitions += 1;
      continue;
    }

    if (report.trigger.source === TriggerSource.AUDIO_GLITCH) {
      audioGlitchesDetected += 1;
      continue;
    }

    const topDiag = report.diagnoses[0];
    const hyp = topDiag?.hypothesis ?? 'unattributed';
    const conf = topDiag?.confidence ?? 0;
    const driverMod =
      topDiag?.evidence.find((e) => e.driver_module)?.driver_module ??
      (report.attribution === AttributionTag.DWM_COMPOSITION
        ? 'dwm.exe'
        : report.target_process);

    const stallMs =
      Number.isFinite(report.trigger.duration_ms) && report.trigger.duration_ms > 0
        ? report.trigger.duration_ms
        : 0;
    const isJudder =
      report.trigger.source === TriggerSource.FRAME_PACING_JUDDER ||
      report.trigger.reason === TriggerReason.CADENCE_JUDDER;

    if (report.severity < MetricSeverity.WARNING) {
      minorStutters += 1;
      if (!isJudder) minorStallMs += stallMs;
    } else {
      stuttersDetected += 1;
      if (isJudder) {
        judderEpisodes += 1;
        judderTotalSpanMs += stallMs;
        if (stallMs > worstJudderSpanMs) worstJudderSpanMs = stallMs;
      } else {
        netStallMs += stallMs;
        if (stallMs > worstStutterMs) {
          worstStutterMs = stallMs;
          worstStutterHypothesis = hyp;
        }
        if (report.trigger.trigger_timestamp_ms > 0) {
          spikeTimestampsMs.push(report.trigger.trigger_timestamp_ms);
        }
      }
    }

    let hRec = hypMap.get(hyp);
    if (!hRec) {
      hRec = {
        hypothesis: hyp,
        count: 0,
        totalStallMs: 0,
        totalConf: 0,
        driverCounts: new Map(),
      };
      hypMap.set(hyp, hRec);
    }
    hRec.count += 1;
    hRec.totalConf += conf;
    if (!isJudder) {
      hRec.totalStallMs += stallMs;
      attributedStallMs += stallMs;
      if (driverMod) {
        hRec.driverCounts.set(driverMod, (hRec.driverCounts.get(driverMod) ?? 0) + 1);
      }
    }

    const tRec = tagMap.get(report.attribution) ?? { count: 0, totalStallMs: 0 };
    tRec.count += 1;
    if (!isJudder) tRec.totalStallMs += stallMs;
    tagMap.set(report.attribution, tRec);
  }

  const culprits: CulpritStat[] = Array.from(hypMap.values())
    .map((h) => {
      let topDriver = '-';
      let bestCount = -1;
      for (const [mod, cnt] of h.driverCounts.entries()) {
        if (cnt > bestCount) {
          bestCount = cnt;
          topDriver = mod;
        }
      }
      return {
        hypothesis: h.hypothesis,
        top_driver_module: topDriver,
        count: h.count,
        total_stall_ms: h.totalStallMs,
        avg_confidence_pct: h.count > 0 ? (h.totalConf / h.count) * 100.0 : 0,
        stall_pct: attributedStallMs > 0 ? (h.totalStallMs / attributedStallMs) * 100.0 : 0,
      };
    })
    .sort((a, b) => b.total_stall_ms - a.total_stall_ms || b.count - a.count);

  const tag_stats: TagStat[] = Array.from(tagMap.entries())
    .map(([tag, rec]) => ({
      tag,
      count: rec.count,
      total_stall_ms: rec.totalStallMs,
      stall_pct: attributedStallMs > 0 ? (rec.totalStallMs / attributedStallMs) * 100.0 : 0,
    }))
    .sort((a, b) => b.total_stall_ms - a.total_stall_ms);

  const isMonitorAll = input.targetPid === 0 && !input.targetProcess;
  const staticFloorMs = calculateEffectiveStaticThreshold(config.present_threshold_ms);

  let bindingFloorSource: BindingFloorSource = 'NONE';
  let estimatedDynamicFloorMs = 0;
  let estimatedBindingFloorMs = staticFloorMs;
  const rollingFps = rollingBaselineMs > 0 ? 1000.0 / rollingBaselineMs : 0;

  if (!isMonitorAll && totalFrames >= 8 && rollingBaselineMs > 0) {
    estimatedDynamicFloorMs = Math.max(
      rollingBaselineMs * config.spike_multiplier,
      rollingBaselineMs + config.min_spike_delta_ms,
    );
    if (config.frame_trigger_mode === FrameTriggerMode.STATIC) {
      bindingFloorSource = 'STATIC';
      estimatedBindingFloorMs = staticFloorMs;
    } else if (config.frame_trigger_mode === FrameTriggerMode.DYNAMIC) {
      bindingFloorSource = 'DYNAMIC';
      estimatedBindingFloorMs = estimatedDynamicFloorMs;
    } else {
      if (estimatedDynamicFloorMs <= staticFloorMs) {
        bindingFloorSource = 'DYNAMIC';
        estimatedBindingFloorMs = estimatedDynamicFloorMs;
      } else {
        bindingFloorSource = 'STATIC';
        estimatedBindingFloorMs = staticFloorMs;
      }
    }
  }

  return {
    schema_version: BENCHMARK_SCHEMA_VERSION,
    target_process: input.targetProcess || 'All Processes (System-Wide)',
    target_pid: redact ? 0 : input.targetPid,
    is_monitor_all: isMonitorAll,
    duration_ms: input.durationMs,
    total_frames: totalFrames,
    stutters_detected: stuttersDetected,
    minor_stutters: minorStutters,
    minor_stall_ms: minorStallMs,
    suppressed_transitions: suppressedTransitions,
    total_triggers: stuttersDetected + minorStutters,
    audio_glitches_detected: audioGlitchesDetected,
    dropped_pause_frames: droppedPauseFrames,
    redacted: redact,
    frametimes: {
      avg_fps: avgFps,
      p99_frametime_ms: p99Ms,
      low_1pct_fps: low1PctFps,
      p999_frametime_ms: p999Ms,
      low_01pct_fps: low01PctFps,
      max_frametime_ms: maxFrametimeMs,
    },
    net_stall_ms: netStallMs,
    worst_stutter_ms: worstStutterMs,
    worst_stutter_hypothesis: worstStutterHypothesis,
    judder_episodes: judderEpisodes,
    judder_total_span_ms: judderTotalSpanMs,
    worst_judder_span_ms: worstJudderSpanMs,
    periodic_trend: detectPeriodicTrend(spikeTimestampsMs),
    pacing_profile: config.pacing_profile,
    binding_floor_source: bindingFloorSource,
    rolling_baseline_ms: rollingBaselineMs,
    rolling_fps: rollingFps,
    estimated_dynamic_floor_ms: estimatedDynamicFloorMs,
    static_floor_ms: staticFloorMs,
    estimated_binding_floor_ms: estimatedBindingFloorMs,
    spike_multiplier: config.spike_multiplier,
    present_threshold_ms: config.present_threshold_ms,
    culprits,
    tag_stats,
  };
}

export function formatDurationMMSS(durationMs: number): string {
  const totalSec = Math.max(0, Math.floor(durationMs / 1000));
  const mins = Math.floor(totalSec / 60);
  const secs = totalSec % 60;
  return `${String(mins).padStart(2, '0')}:${String(secs).padStart(2, '0')}`;
}

export function benchmarkToMarkdown(summary: BenchmarkSummary): string {
  const lines: string[] = [];
  lines.push('# Stuttometer Session Benchmark Summary');
  lines.push('');
  lines.push(
    `- **Target Process:** ${summary.target_process} (PID: ${summary.target_pid === 0 ? 'N/A' : summary.target_pid})`,
  );
  lines.push(`- **Duration:** ${formatDurationMMSS(summary.duration_ms)}`);
  lines.push(`- **Total Frames:** ${summary.total_frames.toLocaleString()}`);
  lines.push(`- **Stutters Detected (single-frame + judder):** ${summary.stutters_detected}`);
  if (summary.minor_stutters > 0) {
    lines.push(
      `- **Minor Stutters (Filtered):** ${summary.minor_stutters} (${summary.minor_stall_ms.toFixed(1)} ms)`,
    );
  }
  lines.push(`- **Total Triggers:** ${summary.total_triggers}`);
  if (summary.suppressed_transitions > 0) {
    lines.push(`- **Suppressed Transitions:** ${summary.suppressed_transitions}`);
  }
  lines.push(`- **Audio Glitches:** ${summary.audio_glitches_detected}`);
  lines.push(`- **Net Stall Time:** ${summary.net_stall_ms.toFixed(1)} ms`);
  if (summary.periodic_trend.detected) {
    lines.push(
      `- **Periodic Pattern:** ${summary.periodic_trend.matched_count} of ${summary.periodic_trend.total_count} spikes occurred every ~${summary.periodic_trend.interval_sec.toFixed(1)}s (jitter +/-${summary.periodic_trend.jitter_sec.toFixed(2)}s)`,
    );
  }
  lines.push('');
  lines.push('## Frame Pacing');
  lines.push('');
  lines.push('| Metric | Value |');
  lines.push('| :--- | :--- |');
  lines.push(
    `| Average FPS | ${summary.frametimes.avg_fps > 0 ? summary.frametimes.avg_fps.toFixed(1) : 'N/A'} |`,
  );
  lines.push(
    `| 1% Low FPS | ${summary.frametimes.low_1pct_fps > 0 ? summary.frametimes.low_1pct_fps.toFixed(1) : 'N/A'} |`,
  );
  lines.push(
    `| 0.1% Low FPS | ${summary.frametimes.low_01pct_fps > 0 ? summary.frametimes.low_01pct_fps.toFixed(1) : 'N/A'} |`,
  );
  lines.push(
    `| Max Frametime | ${summary.frametimes.max_frametime_ms > 0 ? `${summary.frametimes.max_frametime_ms.toFixed(1)} ms` : 'N/A'} |`,
  );
  lines.push('');
  lines.push('## Observed Presentation Cadence');
  lines.push('');
  lines.push('| Metric | Value |');
  lines.push('| :--- | :--- |');
  if (summary.is_monitor_all) {
    lines.push('| Active Profile | N/A (Monitor-All) |');
  } else if (summary.binding_floor_source === 'NONE') {
    lines.push(`| Active Profile | ${pacingProfileDisplay(summary.pacing_profile)} |`);
    lines.push('| Baseline Cadence | Pending warmup (>= 8 frames) |');
  } else {
    lines.push(`| Active Profile | ${pacingProfileDisplay(summary.pacing_profile)} |`);
    lines.push(
      `| Baseline Cadence | ${summary.rolling_baseline_ms.toFixed(1)} ms (${Math.round(summary.rolling_fps)} FPS) |`,
    );
    lines.push(`| Dynamic Trigger | >= ${summary.estimated_dynamic_floor_ms.toFixed(1)} ms |`);
    lines.push(`| Static Threshold | >= ${summary.static_floor_ms.toFixed(1)} ms |`);
    lines.push(
      `| Estimated Stall Floor | >= ${summary.estimated_binding_floor_ms.toFixed(1)} ms (${summary.binding_floor_source === 'DYNAMIC' ? 'Dynamic' : 'Static'}) |`,
    );
  }
  lines.push('');
  lines.push('## Culprit Attribution (Top Stutter Causes)');
  lines.push('');
  lines.push('| Hypothesis | Top Driver | Count | Total Stall | Stall % |');
  lines.push('| :--- | :--- | :--- | :--- | :--- |');
  if (summary.culprits.length === 0) {
    lines.push('| (None) | - | 0 | 0.0 ms | 0.0% |');
  } else {
    for (const c of summary.culprits) {
      lines.push(
        `| ${hypothesisDisplay(c.hypothesis)} | ${c.top_driver_module || '-'} | ${c.count} | ${c.total_stall_ms.toFixed(1)} ms | ${c.stall_pct.toFixed(1)}% |`,
      );
    }
  }
  return lines.join('\n');
}

export function benchmarkToJson(summary: BenchmarkSummary): string {
  return JSON.stringify(
    {
      schema_version: summary.schema_version,
      target_process: summary.target_process,
      target_pid: summary.target_pid,
      duration_ms: summary.duration_ms,
      total_frames: summary.total_frames,
      stutters_detected: summary.stutters_detected,
      minor_stutters: summary.minor_stutters,
      minor_stall_ms: summary.minor_stall_ms,
      suppressed_transitions: summary.suppressed_transitions,
      total_triggers: summary.total_triggers,
      audio_glitches_detected: summary.audio_glitches_detected,
      dropped_pause_frames: summary.dropped_pause_frames,
      redacted: summary.redacted,
      frametimes: summary.frametimes,
      net_stall_ms: summary.net_stall_ms,
      worst_stutter_ms: summary.worst_stutter_ms,
      worst_stutter_hypothesis: summary.worst_stutter_hypothesis,
      judder_episodes: summary.judder_episodes,
      judder_total_span_ms: summary.judder_total_span_ms,
      worst_judder_span_ms: summary.worst_judder_span_ms,
      periodic_trend: summary.periodic_trend,
      presentation_cadence: {
        pacing_profile: summary.pacing_profile,
        binding_floor_source: summary.binding_floor_source,
        rolling_baseline_ms: summary.binding_floor_source === 'NONE' ? null : summary.rolling_baseline_ms,
        rolling_fps: summary.binding_floor_source === 'NONE' ? null : summary.rolling_fps,
        estimated_dynamic_floor_ms: summary.binding_floor_source === 'NONE' ? null : summary.estimated_dynamic_floor_ms,
        static_floor_ms: summary.static_floor_ms,
        estimated_binding_floor_ms: summary.binding_floor_source === 'NONE' ? null : summary.estimated_binding_floor_ms,
      },
      culprits: summary.culprits,
      tag_stats: summary.tag_stats,
    },
    null,
    2,
  );
}

/**
 * Exports a report's retained frame pacing timeline in RFC 4180 CRLF CSV format.
 */
export function exportFrameTimelineCsv(report: DiagnosticReport): string {
  const header =
    'frame_index,relative_index,offset_from_trigger_ms,duration_ms,is_trigger_frame,is_pacing_stall,is_relative_spike';
  const rows = report.frame_timeline.map((pt) =>
    [
      pt.frame_index,
      pt.relative_index,
      pt.offset_from_trigger_ms.toFixed(2),
      pt.duration_ms.toFixed(3),
      pt.is_trigger_frame ? 'true' : 'false',
      pt.is_pacing_stall ? 'true' : 'false',
      pt.is_relative_spike ? 'true' : 'false',
    ].join(','),
  );
  return [header, ...rows].join('\r\n') + '\r\n';
}

/**
 * Exports a complete Stuttometer Session Bundle JSON (Schema v1.1).
 */
export function exportSessionBundleJson(params: {
  reports: DiagnosticReport[];
  summary: BenchmarkSummary;
  config: GuiConfig;
  redact: boolean;
}): string {
  const bundle: SessionBundle = {
    session_schema: SESSION_SCHEMA_VERSION,
    tool_version: TOOL_VERSION,
    exported_utc: new Date().toISOString(),
    redacted: params.redact,
    config_snapshot: params.config,
    benchmark_summary: params.summary,
    reports: params.redact
      ? params.reports.map((r) => redactReport(r))
      : params.reports,
  };
  return JSON.stringify(bundle, null, 2);
}
