import React, { useEffect, useMemo, useRef, useState } from 'react';
import { DiagnosticReport } from '../engine/types';
import { formatInspectorReport, reportToJsonString } from '../engine/correlator';
import { exportFrameTimelineCsv } from '../engine/benchmark';
import { renderStutterCard } from '../engine/cardRenderer';
import { severityColorHex } from '../engine/presets';
import { copyCanvasPngToClipboard, copyTextToClipboard } from '../utils/clipboard';

interface ReportInspectorProps {
  report: DiagnosticReport | null;
  redact: boolean;
  onOpenCardPreview: () => void;
}

const MiniSparkline: React.FC<{ report: DiagnosticReport }> = ({ report }) => {
  const pts = report.frame_timeline;
  if (pts.length < 2) return null;

  const w = 640;
  const h = 48;
  const padX = 4;
  const padY = 6;
  let maxMs = Math.max(report.present_threshold_ms * 1.15, report.trigger.duration_ms * 1.1, 10);
  let peakIdx = 0;
  let peakVal = -1;
  pts.forEach((p, idx) => {
    if (p.duration_ms > maxMs) maxMs = p.duration_ms * 1.1;
    if (p.duration_ms > peakVal) {
      peakVal = p.duration_ms;
      peakIdx = idx;
    }
  });

  const xAt = (idx: number) => padX + (idx / (pts.length - 1)) * (w - padX * 2);
  const yAt = (ms: number) => h - padY - (Math.min(maxMs, Math.max(0, ms)) / maxMs) * (h - padY * 2);

  const polyline = pts.map((p, i) => `${xAt(i).toFixed(1)},${yAt(p.duration_ms).toFixed(1)}`).join(' ');
  const threshY = yAt(Math.max(report.present_threshold_ms, report.trigger.baseline_avg_ms * 1.5));
  const pkX = xAt(peakIdx);
  const pkY = yAt(pts[peakIdx].duration_ms);
  const sevColor = severityColorHex(report.severity);

  return (
    <div
      className="mb-3 rounded border border-[#242B3A] bg-[#0F1218] px-3 py-2"
      data-testid="inspector-sparkline"
    >
      <div className="mb-1 flex items-center justify-between text-[10px] font-medium text-[#94A3B8]">
        <span>Frame Pacing Window ({pts.length} frames)</span>
        <span className="font-mono" style={{ color: sevColor }}>
          Peak: {pts[peakIdx].duration_ms.toFixed(1)} ms | Baseline: {report.trigger.baseline_avg_ms.toFixed(1)} ms
        </span>
      </div>
      <svg
        viewBox={`0 0 ${w} ${h}`}
        className="h-12 w-full"
        preserveAspectRatio="none"
        role="img"
        aria-label={`Frame pacing sparkline peaking at ${pts[peakIdx].duration_ms.toFixed(1)} milliseconds`}
      >
        <line
          x1={padX}
          y1={threshY}
          x2={w - padX}
          y2={threshY}
          stroke="#B45309"
          strokeDasharray="4 3"
          strokeWidth="1"
          vectorEffect="non-scaling-stroke"
        />
        <line
          x1={pkX}
          y1={pkY}
          x2={pkX}
          y2={h - padY}
          stroke={sevColor}
          strokeOpacity="0.45"
          strokeWidth="2"
          vectorEffect="non-scaling-stroke"
        />
        <polyline
          fill="none"
          stroke="#10B981"
          strokeWidth="1.75"
          vectorEffect="non-scaling-stroke"
          points={polyline}
        />
        <line
          x1={pkX}
          y1={Math.max(2, pkY - 3)}
          x2={pkX}
          y2={Math.min(h - 2, pkY + 3)}
          stroke={sevColor}
          strokeWidth="4"
          strokeLinecap="round"
          vectorEffect="non-scaling-stroke"
        />
      </svg>
    </div>
  );
};

export const ReportInspector: React.FC<ReportInspectorProps> = ({
  report,
  redact,
  onOpenCardPreview,
}) => {
  const [feedback, setFeedback] = useState<{ kind: 'json' | 'card'; ok: boolean } | null>(null);
  const timerRef = useRef<number | null>(null);

  useEffect(() => {
    return () => {
      if (timerRef.current !== null) window.clearTimeout(timerRef.current);
    };
  }, []);

  const inspectorText = useMemo(() => {
    if (!report) return '';
    return formatInspectorReport(report, redact);
  }, [report, redact]);

  const showTempFeedback = (kind: 'json' | 'card', ok: boolean) => {
    setFeedback({ kind, ok });
    if (timerRef.current !== null) window.clearTimeout(timerRef.current);
    timerRef.current = window.setTimeout(() => setFeedback(null), 1800);
  };

  const handleCopyJson = async () => {
    if (!report) return;
    const json = reportToJsonString(report, redact);
    const ok = await copyTextToClipboard(json);
    showTempFeedback('json', ok);
  };

  const handleExportJson = () => {
    if (!report) return;
    const json = reportToJsonString(report, redact);
    const blob = new Blob([json], { type: 'application/json' });
    const url = URL.createObjectURL(blob);
    const a = document.createElement('a');
    a.href = url;
    a.download = `stutto_report_${report.id}.json`;
    a.click();
    URL.revokeObjectURL(url);
  };

  const handleExportCsv = () => {
    if (!report) return;
    const csv = exportFrameTimelineCsv(report);
    const blob = new Blob([csv], { type: 'text/csv;charset=utf-8' });
    const url = URL.createObjectURL(blob);
    const a = document.createElement('a');
    a.href = url;
    a.download = `stutto_pacing_${report.id}.csv`;
    a.click();
    URL.revokeObjectURL(url);
  };

  const handleCopyCard = async () => {
    if (!report) return;
    const offscreen = document.createElement('canvas');
    renderStutterCard(offscreen, report, redact, 2);
    const ok = await copyCanvasPngToClipboard(offscreen);
    showTempFeedback('card', ok);
  };

  const btnClass =
    'rounded border border-[#303A4E] bg-[#1C212C] px-3 py-1.5 text-xs font-medium text-[#E2E8F0] transition hover:bg-[#262D3D] disabled:cursor-not-allowed disabled:border-[#242B3A] disabled:bg-[#161A22] disabled:text-[#64748B]';

  return (
    <section
      aria-label="Diagnostic Report Inspector"
      className="flex h-[285px] shrink-0 flex-col bg-[#111317] sm:h-[310px]"
    >
      {/* Inspector Header Toolbar */}
      <div className="flex flex-wrap items-center justify-between gap-2 border-b border-[#262D3C] bg-[#161A22] px-4 py-2">
        <h2 className="text-xs font-semibold text-[#F1F5F9]">Diagnostic Report Inspector</h2>
        <div className="flex flex-wrap items-center gap-2">
          <button
            type="button"
            disabled={!report}
            onClick={handleCopyJson}
            className={btnClass}
          >
            {feedback?.kind === 'json' ? (feedback.ok ? 'Copied!' : 'Copy Failed') : 'Copy JSON'}
          </button>
          <button
            type="button"
            disabled={!report}
            onClick={handleExportJson}
            className={btnClass}
          >
            Export JSON
          </button>
          <button
            type="button"
            disabled={!report || report.frame_timeline.length === 0}
            onClick={handleExportCsv}
            className={btnClass}
          >
            Export CSV
          </button>
          <button
            type="button"
            disabled={!report}
            onClick={handleCopyCard}
            className={btnClass}
          >
            {feedback?.kind === 'card' ? (feedback.ok ? 'Copied!' : 'Use Export Card') : 'Copy Card'}
          </button>
          <button
            type="button"
            disabled={!report}
            onClick={onOpenCardPreview}
            className={btnClass}
          >
            Export Card
          </button>
        </div>
      </div>

      {/* Monospace Inspector Output */}
      <div
        className="flex-1 overflow-auto bg-[#13161D] px-4 py-3 font-mono text-xs leading-relaxed text-[#E2E8F0]"
        data-testid="report-inspector-body"
      >
        {!report ? (
          <div className="space-y-3 text-[#CBD5E1]">
            <p>No stutter event selected.</p>
            <p className="text-[#94A3B8]">
              Select an entry from the list above to inspect root-cause analysis, confidence
              factors, and supporting evidence timeline.
            </p>
          </div>
        ) : (
          <>
            <MiniSparkline report={report} />
            <pre className="m-0 whitespace-pre-wrap break-words font-mono text-xs text-[#E2E8F0]">
              {inspectorText}
            </pre>
          </>
        )}
      </div>
    </section>
  );
};
