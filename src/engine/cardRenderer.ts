import { DiagnosticReport, TriggerReason, TriggerSource } from './types';
import {
  attributionColorHex,
  attributionShortLabel,
  hypothesisDisplay,
  severityColorHex,
  triggerReasonDisplay,
  triggerSourceDisplay,
} from './presets';
import { redactReport } from './correlator';

export const CARD_BASE_WIDTH = 1040;
export const CARD_BASE_HEIGHT = 585;

function roundRectPath(
  ctx: CanvasRenderingContext2D,
  x: number,
  y: number,
  w: number,
  h: number,
  r: number,
) {
  ctx.beginPath();
  ctx.moveTo(x + r, y);
  ctx.lineTo(x + w - r, y);
  ctx.quadraticCurveTo(x + w, y, x + w, y + r);
  ctx.lineTo(x + w, y + h - r);
  ctx.quadraticCurveTo(x + w, y + h, x + w - r, y + h);
  ctx.lineTo(x + r, y + h);
  ctx.quadraticCurveTo(x, y + h, x, y + h - r);
  ctx.lineTo(x, y + r);
  ctx.quadraticCurveTo(x, y, x + r, y);
  ctx.closePath();
}

function computeTimelineScale(report: DiagnosticReport): { maxMs: number; stepMs: number } {
  const isJudder =
    report.trigger.source === TriggerSource.FRAME_PACING_JUDDER ||
    report.trigger.reason === TriggerReason.CADENCE_JUDDER;

  let peakDur = isJudder ? 0 : Math.max(0, report.trigger.duration_ms);
  for (const pt of report.frame_timeline) {
    if (pt.duration_ms > peakDur) peakDur = pt.duration_ms;
  }

  let rawMax = Math.max(5.0, peakDur * 1.3);
  if (report.present_threshold_ms > 0 && peakDur >= report.present_threshold_ms * 0.75) {
    rawMax = Math.max(rawMax, report.present_threshold_ms * 1.15);
  }
  rawMax = Math.min(rawMax, 5000.0);

  const steps = [1, 2, 2.5, 5, 10, 20, 25, 50, 100, 200, 500, 1000];
  let chosenStep = 1000;
  for (const step of steps) {
    if (Math.ceil(rawMax / step) <= 5) {
      chosenStep = step;
      break;
    }
  }
  const maxMs = Math.max(chosenStep, Math.min(5000, Math.ceil(rawMax / chosenStep) * chosenStep));
  return { maxMs, stepMs: chosenStep };
}

/**
 * Renders Stuttometer's Visual Stutter Card onto an HTML5 Canvas matching assets/dummy_card_game_engine.png
 */
export function renderStutterCard(
  canvas: HTMLCanvasElement,
  rawReport: DiagnosticReport,
  redact: boolean,
  dpr: number = 2,
): void {
  const report = redact ? redactReport(rawReport) : rawReport;
  canvas.width = CARD_BASE_WIDTH * dpr;
  canvas.height = CARD_BASE_HEIGHT * dpr;

  const ctx = canvas.getContext('2d');
  if (!ctx) return;

  ctx.save();
  ctx.scale(dpr, dpr);

  const W = CARD_BASE_WIDTH;
  const H = CARD_BASE_HEIGHT;

  // Main background
  ctx.fillStyle = '#111317';
  ctx.fillRect(0, 0, W, H);

  // Top header strip
  ctx.fillStyle = '#161A22';
  ctx.fillRect(0, 0, W, 38);
  ctx.strokeStyle = '#262D3C';
  ctx.lineWidth = 1;
  ctx.beginPath();
  ctx.moveTo(0, 38.5);
  ctx.lineTo(W, 38.5);
  ctx.stroke();

  ctx.font = '700 12px "JetBrains Mono", monospace';
  ctx.fillStyle = '#F1F5F9';
  ctx.fillText('STUTTOMETER', 24, 24);
  ctx.font = '500 11px "JetBrains Mono", monospace';
  ctx.fillStyle = '#64748B';
  ctx.fillText(`v${report.tool_version}`, 114, 24);

  ctx.textAlign = 'right';
  ctx.fillStyle = '#94A3B8';
  ctx.fillText(report.timestamp_utc, W - 24, 24);
  ctx.textAlign = 'left';

  // Summary card
  const sideM = 24;
  const contentW = W - sideM * 2;
  roundRectPath(ctx, sideM, 52, contentW, 74, 8);
  ctx.fillStyle = '#181D27';
  ctx.fill();
  ctx.strokeStyle = '#283042';
  ctx.stroke();

  const topDiag = report.diagnoses[0];
  const procTitle = report.target_process || 'Unknown Process';
  ctx.font = '700 20px Inter, system-ui, sans-serif';
  ctx.fillStyle = '#FFFFFF';
  ctx.fillText(procTitle, sideM + 18, 82);

  // Attribution & Confidence on right of summary card
  const attrColor = attributionColorHex(report.attribution);
  const confPct = Math.round((topDiag?.confidence ?? 0) * 100);
  const rightMeta = `${attributionShortLabel(report.attribution)}  ·  ${confPct}% Confidence`;
  ctx.font = '600 12px Inter, system-ui, sans-serif';
  const metaWidth = ctx.measureText(rightMeta).width;
  ctx.fillStyle = attrColor;
  ctx.beginPath();
  ctx.arc(W - sideM - 18 - metaWidth - 10, 77, 3.5, 0, Math.PI * 2);
  ctx.fill();
  ctx.fillStyle = '#E2E8F0';
  ctx.textAlign = 'right';
  ctx.fillText(rightMeta, W - sideM - 18, 81);
  ctx.textAlign = 'left';

  ctx.font = '400 12.5px Inter, system-ui, sans-serif';
  ctx.fillStyle = '#94A3B8';
  const rawSummary = topDiag?.summary || hypothesisDisplay(topDiag?.hypothesis || 'unattributed');
  const maxSummaryW = contentW - 36;
  let summaryLine = rawSummary;
  if (ctx.measureText(summaryLine).width > maxSummaryW) {
    while (summaryLine.length > 1 && ctx.measureText(`${summaryLine}...`).width > maxSummaryW) {
      summaryLine = summaryLine.slice(0, -1);
    }
    summaryLine = `${summaryLine.trimEnd()}...`;
  }
  ctx.fillText(summaryLine, sideM + 18, 108);

  // 4-metric KPI strip
  roundRectPath(ctx, sideM, 138, contentW, 72, 8);
  ctx.fillStyle = '#181D27';
  ctx.fill();
  ctx.strokeStyle = '#283042';
  ctx.stroke();

  const baseMs = report.trigger.baseline_avg_ms > 0 ? report.trigger.baseline_avg_ms : 16.67;
  const durMs = Math.max(0.1, report.trigger.duration_ms);
  const baseFps = 1000.0 / baseMs;
  const dropFps = 1000.0 / durMs;
  const dropPct = Math.max(0, ((baseFps - dropFps) / Math.max(1, baseFps)) * 100);
  const ratio = durMs / baseMs;

  const tiles = [
    {
      label: 'Stall Duration',
      value: `${durMs.toFixed(1)} ms`,
      sub: `${ratio.toFixed(2)}x over ${baseMs.toFixed(1)} ms baseline`,
      valueColor: severityColorHex(report.severity),
    },
    {
      label: 'Effective Framerate',
      value: `${baseFps.toFixed(1)} -> ${dropFps.toFixed(1)} FPS`,
      sub: `-${dropPct.toFixed(1)}% drop during stall`,
      valueColor: '#FFFFFF',
    },
    {
      label: 'Trigger',
      value: triggerReasonDisplay(report.trigger.reason),
      sub: triggerSourceDisplay(report.trigger.source),
      valueColor: '#FFFFFF',
    },
    {
      label: 'Execution Thread',
      value: `CPU Core ${report.trigger.cpu_core}`,
      sub: `TID ${report.trigger.target_tid}`,
      valueColor: '#FFFFFF',
    },
  ];

  const colW = contentW / 4;
  tiles.forEach((tile, i) => {
    const tx = sideM + i * colW;
    if (i > 0) {
      ctx.strokeStyle = '#242B3A';
      ctx.beginPath();
      ctx.moveTo(tx, 152);
      ctx.lineTo(tx, 198);
      ctx.stroke();
    }
    ctx.font = '500 11px Inter, system-ui, sans-serif';
    ctx.fillStyle = '#94A3B8';
    ctx.fillText(tile.label, tx + 16, 158);

    ctx.font = '700 17px Inter, system-ui, sans-serif';
    ctx.fillStyle = tile.valueColor;
    ctx.fillText(tile.value, tx + 16, 181);

    ctx.font = '400 10.5px Inter, system-ui, sans-serif';
    ctx.fillStyle = '#64748B';
    ctx.fillText(tile.sub, tx + 16, 199);
  });

  // Frame Pacing Timeline panel
  const graphY = 222;
  const graphH = 324;
  roundRectPath(ctx, sideM, graphY, contentW, graphH, 8);
  ctx.fillStyle = '#181D27';
  ctx.fill();
  ctx.strokeStyle = '#283042';
  ctx.stroke();

  ctx.font = '600 11.5px Inter, system-ui, sans-serif';
  ctx.fillStyle = '#CBD5E1';
  ctx.fillText('Frame Pacing Timeline', sideM + 16, graphY + 23);

  const pts = report.frame_timeline;
  const scale = computeTimelineScale(report);
  const spanSec =
    pts.length > 1
      ? Math.abs(pts[pts.length - 1].offset_from_trigger_ms - pts[0].offset_from_trigger_ms) / 1000
      : 0;
  ctx.font = '400 10.5px "JetBrains Mono", monospace';
  ctx.fillStyle = '#64748B';
  ctx.textAlign = 'right';
  ctx.fillText(
    `${pts.length} frames  ·  ${spanSec.toFixed(1)} s window  ·  avg ${baseMs.toFixed(1)} ms  ·  0-${scale.maxMs.toFixed(1)} ms`,
    W - sideM - 16,
    graphY + 23,
  );
  ctx.textAlign = 'left';

  // Plot interior
  const plotX = sideM + 58;
  const plotY = graphY + 38;
  const plotW = contentW - 76;
  const plotH = graphH - 68;
  ctx.fillStyle = '#111317';
  ctx.fillRect(plotX, plotY, plotW, plotH);

  // Horizontal grid lines & Y axis labels
  ctx.font = '400 10px "JetBrains Mono", monospace';
  for (let ms = scale.stepMs; ms < scale.maxMs; ms += scale.stepMs) {
    const gy = plotY + plotH - (ms / scale.maxMs) * plotH;
    ctx.strokeStyle = '#1E2534';
    ctx.setLineDash([3, 3]);
    ctx.beginPath();
    ctx.moveTo(plotX, gy);
    ctx.lineTo(plotX + plotW, gy);
    ctx.stroke();
    ctx.setLineDash([]);

    ctx.fillStyle = '#64748B';
    ctx.textAlign = 'right';
    ctx.fillText(`${ms.toFixed(1)} ms`, plotX - 8, gy + 3);
    ctx.textAlign = 'left';
  }

  // Baseline reference line
  const baseY = plotY + plotH - (Math.min(baseMs, scale.maxMs) / scale.maxMs) * plotH;
  ctx.strokeStyle = '#334155';
  ctx.lineWidth = 1;
  ctx.beginPath();
  ctx.moveTo(plotX, baseY);
  ctx.lineTo(plotX + plotW, baseY);
  ctx.stroke();

  // Threshold dashed amber line
  const threshMs = Math.max(report.present_threshold_ms, baseMs * 1.5);
  if (threshMs <= scale.maxMs) {
    const threshY = plotY + plotH - (threshMs / scale.maxMs) * plotH;
    ctx.strokeStyle = '#B45309';
    ctx.setLineDash([4, 3]);
    ctx.beginPath();
    ctx.moveTo(plotX, threshY);
    ctx.lineTo(plotX + plotW, threshY);
    ctx.stroke();
    ctx.setLineDash([]);
  }

  // Plot curve
  if (pts.length > 0) {
    let peakIdx = 0;
    let peakVal = -1;
    let triggerIdx = Math.floor(pts.length / 2);

    pts.forEach((p, idx) => {
      if (p.is_trigger_frame) triggerIdx = idx;
      if (p.duration_ms > peakVal) {
        peakVal = p.duration_ms;
        peakIdx = idx;
      }
    });

    const xAt = (idx: number) =>
      pts.length <= 1
        ? plotX + plotW / 2
        : plotX + 8 + (idx / (pts.length - 1)) * (plotW - 16);
    const yAt = (ms: number) =>
      plotY + plotH - (Math.min(scale.maxMs, Math.max(0, ms)) / scale.maxMs) * plotH;

    // Trigger vertical guide
    const trigX = xAt(triggerIdx);
    ctx.strokeStyle = 'rgba(245, 158, 11, 0.45)';
    ctx.setLineDash([3, 3]);
    ctx.beginPath();
    ctx.moveTo(trigX, plotY);
    ctx.lineTo(trigX, plotY + plotH);
    ctx.stroke();
    ctx.setLineDash([]);

    // Frametime line in Fluent Emerald
    ctx.strokeStyle = '#10B981';
    ctx.lineWidth = 1.6;
    ctx.beginPath();
    pts.forEach((p, idx) => {
      const px = xAt(idx);
      const py = yAt(p.duration_ms);
      if (idx === 0) ctx.moveTo(px, py);
      else ctx.lineTo(px, py);
    });
    ctx.stroke();

    // Peak dot & badge
    const pkX = xAt(peakIdx);
    const pkY = yAt(pts[peakIdx].duration_ms);
    ctx.fillStyle = severityColorHex(report.severity);
    ctx.beginPath();
    ctx.arc(pkX, pkY, 4.5, 0, Math.PI * 2);
    ctx.fill();

    const badgeText = `${pts[peakIdx].duration_ms.toFixed(1)} ms`;
    ctx.font = '600 11px "JetBrains Mono", monospace';
    const bw = ctx.measureText(badgeText).width + 18;
    const bh = 22;
    const bx = pkX + 12 + bw > plotX + plotW ? pkX - 12 - bw : pkX + 12;
    const by = Math.max(plotY + 6, pkY - bh / 2);

    roundRectPath(ctx, bx, by, bw, bh, 4);
    ctx.fillStyle = '#1C212C';
    ctx.fill();
    ctx.strokeStyle = '#303A4E';
    ctx.lineWidth = 1;
    ctx.stroke();
    ctx.fillStyle = severityColorHex(report.severity);
    ctx.fillText(badgeText, bx + 9, by + 14.5);

    // X-axis labels
    const firstOff = pts[0].offset_from_trigger_ms / 1000;
    const lastOff = pts[pts.length - 1].offset_from_trigger_ms / 1000;
    ctx.font = '400 10px "JetBrains Mono", monospace';
    ctx.fillStyle = '#64748B';
    ctx.fillText(`${firstOff.toFixed(1)} s`, plotX, plotY + plotH + 17);
    ctx.textAlign = 'center';
    ctx.fillStyle = '#CBD5E1';
    ctx.fillText('Trigger (0.0 s)', trigX, plotY + plotH + 17);
    ctx.textAlign = 'right';
    ctx.fillStyle = '#64748B';
    ctx.fillText(`+${lastOff.toFixed(1)} s`, plotX + plotW, plotY + plotH + 17);
    ctx.textAlign = 'left';
  }

  // Footer
  ctx.font = '400 10.5px Inter, system-ui, sans-serif';
  ctx.fillStyle = '#64748B';
  ctx.fillText('Stuttometer - Real-Time Windows ETW Stutter & Glitch Diagnostic Utility', sideM, H - 14);
  ctx.textAlign = 'right';
  ctx.fillText('github.com/xdr0p/stuttometer', W - sideM, H - 14);
  ctx.textAlign = 'left';

  ctx.restore();
}
