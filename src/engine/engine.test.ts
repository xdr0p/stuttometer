import test from 'node:test';
import assert from 'node:assert/strict';
import {
  applyDetectionPreset,
  attributionTagForHypothesis,
  classifySeverity,
  createDefaultGuiConfig,
  fpsToPresentThresholdMs,
  meetsMinSeverity,
  sanitizeGuiConfig,
} from './presets';
import { correlateWindow, formatInspectorReport, redactReport, scrubPaths } from './correlator';
import {
  benchmarkToJson,
  benchmarkToMarkdown,
  computeBenchmarkSummary,
  detectPeriodicTrend,
  exportFrameTimelineCsv,
  exportSessionBundleJson,
} from './benchmark';
import { FrameRingBuffer } from './ringBuffer';
import {
  generateSimulatedReport,
  parseImportedStuttometerJson,
  parseImportedStuttometerTrace,
  SIMULATED_PROCESSES,
} from './simulator';
import {
  AttributionTag,
  DetectionPreset,
  EventContextClass,
  MetricSeverity,
  OsdPosition,
  PacingProfile,
  ReportSeverity,
  SESSION_SCHEMA_VERSION,
  TriggerReason,
  TriggerSource,
} from './types';

test('applyDetectionPreset matches Stuttometer C++ preset invariants', () => {
  const base = createDefaultGuiConfig();

  const competitive = applyDetectionPreset(DetectionPreset.COMPETITIVE, base);
  assert.equal(competitive.judder_min_alternations, 3);
  assert.equal(competitive.judder_swing_ratio, 0.35);
  assert.equal(competitive.dwm_min_missed_vblanks, 1);
  assert.equal(competitive.min_report_severity, ReportSeverity.WARNING);

  const conservative = applyDetectionPreset(DetectionPreset.CONSERVATIVE, base);
  assert.equal(conservative.pacing_profile, PacingProfile.CONSERVATIVE);
  assert.equal(conservative.min_report_severity, ReportSeverity.DANGER);
  assert.equal(conservative.judder_min_alternations, 8);
  assert.equal(conservative.judder_swing_ratio, 0.6);

  const forensic = applyDetectionPreset(DetectionPreset.FORENSIC, base);
  assert.equal(forensic.min_report_severity, ReportSeverity.ALL);
  assert.equal(forensic.judder_min_alternations, 3);

  const custom = applyDetectionPreset(DetectionPreset.CUSTOM, conservative);
  assert.equal(custom.detection_preset, DetectionPreset.CUSTOM);
  assert.equal(custom.judder_min_alternations, 8);
});

test('sanitizeGuiConfig clamps out-of-range values and falls back on corrupt enums', () => {
  const clean = sanitizeGuiConfig({
    detection_preset: 'invalid_preset',
    min_osd_severity: 'broken',
    osd_position: 'CenterScreen',
    provider_tier: 'extreme',
    window_pre_ms: 99999,
    window_post_ms: -50,
    cooldown_ms: 0,
    spike_multiplier: 0.2,
    min_spike_delta_ms: 999,
    judder_min_alternations: -4,
    dpc_threshold_us: Number.NaN,
    target_fps_floor: 1200,
    ui_scale: 1.18,
    enable_osd: 'yes',
  });

  assert.equal(clean.detection_preset, DetectionPreset.BALANCED);
  assert.equal(clean.min_osd_severity, ReportSeverity.WARNING);
  assert.equal(clean.osd_position, OsdPosition.TOP_RIGHT);
  assert.equal(clean.provider_tier, 'standard');
  assert.equal(clean.window_pre_ms, 1000);
  assert.equal(clean.window_post_ms, 0);
  assert.equal(clean.cooldown_ms, 100);
  assert.equal(clean.spike_multiplier, 1.2);
  assert.equal(clean.min_spike_delta_ms, 50);
  assert.equal(clean.judder_min_alternations, 1);
  assert.equal(clean.dpc_threshold_us, 1000);
  assert.equal(clean.target_fps_floor, 500);
  assert.equal(clean.ui_scale, 1.15);
  assert.equal(clean.enable_osd, false);

  const fromNull = sanitizeGuiConfig(null);
  assert.equal(fromNull.min_osd_severity, ReportSeverity.WARNING);
});

test('FrameRingBuffer preserves chronological order across wraparound and filters invalid frames', () => {
  const ring = new FrameRingBuffer(5);
  assert.equal(ring.maxCapacity, 16);
  assert.equal(ring.size, 0);

  ring.pushBatch([1, -2, Number.NaN, 0, 2, 3]);
  assert.equal(ring.size, 3);
  assert.deepEqual(ring.toArray(), [1, 2, 3]);

  // Push 17 more valid values (20 total) to force wraparound past capacity 16
  const more = Array.from({ length: 17 }, (_, i) => i + 4);
  ring.pushBatch(more);
  assert.equal(ring.size, 16);
  assert.deepEqual(
    ring.toArray(),
    Array.from({ length: 16 }, (_, i) => i + 5),
  );

  ring.clear();
  assert.equal(ring.size, 0);
  assert.deepEqual(ring.toArray(), []);
});

test('classifySeverity and meetsMinSeverity classify normal, warning, and danger stalls', () => {
  const baseTrigger = {
    source: TriggerSource.DXGI_PRESENT_STUTTER,
    reason: TriggerReason.RELATIVE_SPIKE,
    duration_ms: 18.0,
    baseline_avg_ms: 16.67,
    target_pid: 14280,
    target_tid: 14500,
    cpu_core: 2,
    trigger_timestamp_ms: Date.now(),
  };

  assert.equal(classifySeverity(baseTrigger, 16.67), MetricSeverity.NORMAL);
  assert.equal(
    classifySeverity({ ...baseTrigger, duration_ms: 28.0 }, 16.67),
    MetricSeverity.WARNING,
  );
  assert.equal(
    classifySeverity({ ...baseTrigger, duration_ms: 52.0 }, 16.67),
    MetricSeverity.DANGER,
  );

  assert.equal(meetsMinSeverity(MetricSeverity.WARNING, ReportSeverity.DANGER), false);
  assert.equal(meetsMinSeverity(MetricSeverity.DANGER, ReportSeverity.DANGER), true);
  assert.equal(meetsMinSeverity(MetricSeverity.NORMAL, ReportSeverity.ALL), true);
});

test('scrubPaths redacts quoted Windows paths with spaces, UNC paths, and POSIX home paths', () => {
  const sample =
    'Read "C:\\Program Files (x86)\\Steam\\steamapps\\common\\Game\\data.pak", ' +
    'cache at \\\\FILESERVER\\Shared\\Alice\\shader.bin, ' +
    'and Linux path /home/alice/projects/trace.json plus /Users/bob/Desktop/log.txt';

  const scrubbed = scrubPaths(sample);
  assert.ok(!scrubbed.includes('Program Files'));
  assert.ok(!scrubbed.includes('FILESERVER'));
  assert.ok(!scrubbed.includes('alice'));
  assert.ok(!scrubbed.includes('bob'));
  assert.ok(scrubbed.includes('[PATH_REDACTED]'));
});

test('correlateWindow ranks hypotheses, tags attribution, and applies deterministic redaction', () => {
  const cfg = createDefaultGuiConfig();
  const report = correlateWindow({
    id: 1,
    timestamp_utc: '2026-12-23 12:00:00 UTC',
    target_process: 'Cyberpunk2077.exe',
    trigger: {
      source: TriggerSource.DXGI_PRESENT_STUTTER,
      reason: TriggerReason.RELATIVE_SPIKE,
      duration_ms: 48.5,
      baseline_avg_ms: 7.0,
      target_pid: 14280,
      target_tid: 14900,
      cpu_core: 2,
      trigger_timestamp_ms: 1000,
    },
    candidates: [
      {
        hypothesis: 'dpc_isr_spike',
        summary: 'Driver DPC spike in C:\\Users\\Alice\\Desktop\\trace.etl',
        threshold_ms: 1.0,
        observed_ms: 9.2,
        core_match: true,
        offset_ms: -2.0,
        evidence: [
          {
            event_type: 'DPC_EXECUTION',
            driver_module: 'nvlddmkm.sys',
            routine_address: '0xfffff8046c318a40',
            duration_us: 9200,
            cpu_core: 2,
            offset_from_trigger_ms: -2.0,
            extra_info: 'File C:\\Users\\Alice\\shader.bin',
            pid: 4,
          },
        ],
      },
    ],
    frame_timeline: [],
    config: cfg,
    hardware_vblank_ms: 5.0,
    total_events: 1200,
  });

  assert.equal(report.attribution, AttributionTag.EXTERNAL_CONTENTION);
  assert.equal(attributionTagForHypothesis('dwm_compositor_stall'), AttributionTag.DWM_COMPOSITION);
  assert.equal(report.diagnoses[0].rank, 1);
  assert.ok(report.diagnoses[0].confidence > 0.7);

  const redacted = redactReport(report);
  assert.equal(redacted.redacted, true);
  assert.equal(redacted.trigger.target_pid, 1);
  assert.equal(redacted.trigger.target_tid, 2);
  assert.equal(redacted.target_process, 'Cyberpunk2077.exe');
  assert.equal(redacted.diagnoses[0].evidence[0].driver_module, 'nvlddmkm.sys');
  assert.equal(redacted.diagnoses[0].evidence[0].routine_address, '0xfffff8046c318a40');
  assert.ok(redacted.diagnoses[0].summary.includes('[PATH_REDACTED]'));
  assert.ok(!redacted.diagnoses[0].summary.includes('Alice'));

  const text = formatInspectorReport(report, true);
  assert.ok(text.includes('[REDACTED]'));
  assert.ok(text.includes('nvlddmkm.sys'));
});

test('detectPeriodicTrend identifies recurring intervals and rejects random or sparse spikes', () => {
  // 5 spikes occurring every ~15s with small jitter
  const periodic = detectPeriodicTrend([10_000, 25_120, 39_940, 55_080, 70_010]);
  assert.equal(periodic.detected, true);
  assert.ok(Math.abs(periodic.interval_sec - 15.0) <= 0.3);
  assert.equal(periodic.matched_count, 5);
  assert.ok(periodic.confidence >= 0.7);

  // Too few spikes (< 4)
  const sparse = detectPeriodicTrend([10_000, 25_000, 40_000]);
  assert.equal(sparse.detected, false);

  // Non-periodic irregular intervals
  const irregular = detectPeriodicTrend([1000, 4200, 19800, 22100, 61500, 99400]);
  assert.equal(irregular.detected, false);
});

test('computeBenchmarkSummary enforces 1% and 0.1% frame count gates, pause filter, and transition suppression', () => {
  const cfg = { ...createDefaultGuiConfig(), enable_transition_salience: true };
  const target = SIMULATED_PROCESSES[1]; // Cyberpunk2077.exe

  // 150 frames at ~7ms + 1 pause frame (>=2000ms) -> 1% low active, 0.1% low N/A (0)
  const frames = Array.from({ length: 150 }, () => 7.0);
  frames.push(2500.0);

  const r1 = generateSimulatedReport({
    nextId: 1,
    scenarioIndex: 0,
    target,
    config: cfg,
  });
  assert.ok(r1);

  const suppressedReport = correlateWindow({
    id: 2,
    timestamp_utc: '2026-12-23 12:00:05 UTC',
    target_process: target.name,
    trigger: {
      source: TriggerSource.DXGI_PRESENT_STUTTER,
      reason: TriggerReason.STATIC_THRESHOLD,
      duration_ms: 88.0,
      baseline_avg_ms: 7.0,
      target_pid: target.pid,
      target_tid: target.pid + 10,
      cpu_core: 4,
      trigger_timestamp_ms: 5000,
    },
    candidates: [],
    frame_timeline: [],
    config: cfg,
    hardware_vblank_ms: 5.0,
    total_events: 800,
    event_context_class: EventContextClass.LOADING_SCREEN,
  });

  const summary = computeBenchmarkSummary({
    frameDurationsMs: frames,
    reports: [r1, suppressedReport],
    durationMs: 12000,
    targetProcess: target.name,
    targetPid: target.pid,
    config: cfg,
  });

  assert.equal(summary.total_frames, 150);
  assert.equal(summary.dropped_pause_frames, 1);
  assert.equal(summary.suppressed_transitions, 1);
  assert.equal(summary.stutters_detected, 1);
  assert.ok(summary.frametimes.low_1pct_fps > 0);
  assert.equal(summary.frametimes.low_01pct_fps, 0);

  const md = benchmarkToMarkdown(summary);
  assert.ok(md.includes('# Stuttometer Session Benchmark Summary'));
  assert.ok(md.includes('Cyberpunk2077.exe'));

  const json = JSON.parse(benchmarkToJson(summary));
  assert.equal(json.schema_version, '1.5');
  assert.equal(json.suppressed_transitions, 1);
  assert.equal(json.periodic_trend.detected, false);
});

test('exportFrameTimelineCsv and exportSessionBundleJson serialize valid RFC 4180 CSV and Schema v1.1 bundles', () => {
  const cfg = createDefaultGuiConfig();
  const report = generateSimulatedReport({
    nextId: 1,
    scenarioIndex: 2,
    target: SIMULATED_PROCESSES[1],
    config: cfg,
  });
  assert.ok(report);

  const csv = exportFrameTimelineCsv(report);
  assert.ok(csv.includes('\r\n'));
  const csvLines = csv.trim().split('\r\n');
  assert.equal(
    csvLines[0],
    'frame_index,relative_index,offset_from_trigger_ms,duration_ms,is_trigger_frame,is_pacing_stall,is_relative_spike',
  );
  assert.equal(csvLines.length, report.frame_timeline.length + 1);

  const summary = computeBenchmarkSummary({
    frameDurationsMs: report.frame_timeline.map((p) => p.duration_ms),
    reports: [report],
    durationMs: 5000,
    targetProcess: report.target_process,
    targetPid: report.trigger.target_pid,
    config: cfg,
    redact: true,
  });
  const bundleStr = exportSessionBundleJson({
    reports: [report],
    summary,
    config: cfg,
    redact: true,
  });
  const bundle = JSON.parse(bundleStr);
  assert.equal(bundle.session_schema, SESSION_SCHEMA_VERSION);
  assert.equal(bundle.redacted, true);
  assert.equal(bundle.reports.length, 1);
  assert.equal(bundle.reports[0].redacted, true);
  assert.equal(bundle.reports[0].trigger.target_pid, 1);
});

test('parseImportedStuttometerTrace handles JSON bundles, multi-line JSONL streams, enum validation, and frame extraction', () => {
  const cfg = createDefaultGuiConfig();
  const report1 = generateSimulatedReport({
    nextId: 1,
    scenarioIndex: 1,
    target: SIMULATED_PROCESSES[2],
    config: cfg,
  });
  assert.ok(report1);

  const bundleJson = JSON.stringify({
    session_schema: '1.1',
    reports: [report1],
  });
  const imported = parseImportedStuttometerJson(bundleJson, 10);
  assert.equal(imported.length, 1);
  assert.equal(imported[0].id, 10);
  assert.equal(imported[0].target_process, 'EldenRing.exe');
  assert.equal(fpsToPresentThresholdMs(60).toFixed(2), '16.67');

  // Multi-line JSONL with header, wrapped report preserving LOADING_SCREEN context, invalid enum fallback, and summary line
  const loadingReport = {
    ...report1,
    provider_tier: 'UNKNOWN_TIER',
    trigger: {
      ...report1.trigger,
      source: 'CORRUPT_SOURCE',
      reason: 'CORRUPT_REASON',
    },
    event_context: {
      classification: EventContextClass.LOADING_SCREEN,
      confidence: 0.92,
      policy_applied: true,
    },
  };
  const jsonl = [
    JSON.stringify({ type: 'header', session_schema: '1.1' }),
    JSON.stringify({ type: 'report', report: loadingReport }),
    JSON.stringify({ type: 'summary', duration_ms: 42000 }),
  ].join('\n');

  const trace = parseImportedStuttometerTrace(jsonl, 25);
  assert.equal(trace.reports.length, 1);
  assert.equal(trace.reports[0].id, 25);
  assert.equal(trace.reports[0].provider_tier, 'standard');
  assert.equal(trace.reports[0].trigger.source, TriggerSource.DXGI_PRESENT_STUTTER);
  assert.equal(trace.reports[0].trigger.reason, TriggerReason.RELATIVE_SPIKE);
  assert.equal(trace.reports[0].event_context.classification, EventContextClass.LOADING_SCREEN);
  assert.equal(trace.reports[0].event_context.policy_applied, true);
  assert.equal(trace.extractedFramesMs.length, report1.frame_timeline.length);
  assert.equal(trace.durationMs, 42000);
});
