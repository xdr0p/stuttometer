import React, { useEffect, useRef, useState } from 'react';
import { BenchmarkSummary } from '../engine/types';
import {
  benchmarkToJson,
  benchmarkToMarkdown,
  formatDurationMMSS,
} from '../engine/benchmark';
import { hypothesisDisplay, pacingProfileDisplay } from '../engine/presets';
import { copyTextToClipboard } from '../utils/clipboard';
import { useModalA11y } from '../utils/useModalA11y';

interface SessionSummaryModalProps {
  open: boolean;
  summary: BenchmarkSummary;
  reportCount: number;
  onExportBundle: () => void;
  onReset: () => void;
  onClose: () => void;
}

export const SessionSummaryModal: React.FC<SessionSummaryModalProps> = ({
  open,
  summary,
  reportCount,
  onExportBundle,
  onReset,
  onClose,
}) => {
  const [copyFeedback, setCopyFeedback] = useState<string | null>(null);
  const timerRef = useRef<number | null>(null);

  useModalA11y(open, onClose);

  useEffect(() => {
    return () => {
      if (timerRef.current !== null) {
        window.clearTimeout(timerRef.current);
      }
    };
  }, []);

  if (!open) return null;

  const handleCopySummary = async () => {
    const md = benchmarkToMarkdown(summary);
    const ok = await copyTextToClipboard(md);
    setCopyFeedback(ok ? 'Copied!' : 'Copy Failed');
    if (timerRef.current !== null) {
      window.clearTimeout(timerRef.current);
    }
    timerRef.current = window.setTimeout(() => {
      setCopyFeedback(null);
      timerRef.current = null;
    }, 1800);
  };

  const handleExportJson = () => {
    const json = benchmarkToJson(summary);
    const blob = new Blob([json], { type: 'application/json' });
    const url = URL.createObjectURL(blob);
    const a = document.createElement('a');
    a.href = url;
    a.download = `stutto_benchmark_${Date.now()}.json`;
    a.click();
    URL.revokeObjectURL(url);
  };

  const avgFpsText = summary.frametimes.avg_fps > 0
    ? `${Math.round(summary.frametimes.avg_fps)} FPS`
    : 'N/A';
  const low1Text = summary.frametimes.low_1pct_fps > 0
    ? `${Math.round(summary.frametimes.low_1pct_fps)} FPS`
    : 'N/A';
  const low01Text = summary.frametimes.low_01pct_fps > 0
    ? `${Math.round(summary.frametimes.low_01pct_fps)} FPS`
    : 'N/A';

  const headerTitle = summary.target_pid > 0
    ? `${summary.target_process} (PID: ${summary.target_pid})`
    : summary.target_process;

  return (
    <div
      className="fixed inset-0 z-50 flex items-center justify-center bg-black/70 p-4 backdrop-blur-[1px]"
      role="dialog"
      aria-modal="true"
      aria-labelledby="session-summary-title"
      onClick={(e) => {
        if (e.target === e.currentTarget) onClose();
      }}
    >
      <div className="flex max-h-[92vh] w-full max-w-[820px] flex-col overflow-hidden rounded-lg border border-[#283042] bg-[#111317] shadow-2xl">
        <div className="flex-1 space-y-3.5 overflow-y-auto p-5">
          {/* Header Banner Card */}
          <div className="rounded-lg border border-[#283042] bg-[#1C212C] px-5 py-4">
            <h2
              id="session-summary-title"
              className="text-lg font-bold tracking-tight text-white"
            >
              {headerTitle}
            </h2>
            <p className="mt-1.5 text-xs text-[#94A3B8]">
              Duration: {formatDurationMMSS(summary.duration_ms)}
              <span className="mx-2 text-[#475569]">|</span>
              Total Frames: {summary.total_frames.toLocaleString()}
              <span className="mx-2 text-[#475569]">|</span>
              Stutters Detected: {summary.stutters_detected}
              {summary.suppressed_transitions > 0 && (
                <>
                  <span className="mx-2 text-[#475569]">|</span>
                  Suppressed Transitions: {summary.suppressed_transitions}
                </>
              )}
            </p>
            {summary.periodic_trend.detected && (
              <div
                data-testid="periodic-trend-banner"
                className="mt-2.5 rounded border border-[#F59E0B]/40 bg-[#F59E0B]/10 px-3 py-1.5 text-xs text-[#FCD34D]"
              >
                Periodic Pattern Detected: {summary.periodic_trend.matched_count} of{' '}
                {summary.periodic_trend.total_count} spikes occurred every ~
                {summary.periodic_trend.interval_sec.toFixed(1)}s (jitter +/-
                {summary.periodic_trend.jitter_sec.toFixed(2)}s). Check background polling
                services, RGB/hardware monitors, or scheduled tasks.
              </div>
            )}
          </div>

          {/* 5 KPI Cards */}
          <div className="grid grid-cols-2 gap-3 sm:grid-cols-5">
            <div className="rounded-lg border border-[#283042] bg-[#1C212C] px-3 py-4 text-center">
              <div className="text-[11px] font-medium text-[#94A3B8]">Avg FPS</div>
              <div className="mt-2 font-mono text-xl font-bold text-white">{avgFpsText}</div>
            </div>
            <div className="rounded-lg border border-[#283042] bg-[#1C212C] px-3 py-4 text-center">
              <div className="text-[11px] font-medium text-[#94A3B8]">1% Low FPS</div>
              <div className="mt-2 font-mono text-xl font-bold text-white">{low1Text}</div>
            </div>
            <div className="rounded-lg border border-[#283042] bg-[#1C212C] px-3 py-4 text-center">
              <div className="text-[11px] font-medium text-[#94A3B8]">0.1% Low FPS</div>
              <div className="mt-2 font-mono text-xl font-bold text-white">{low01Text}</div>
            </div>
            <div className="rounded-lg border border-[#283042] bg-[#1C212C] px-3 py-4 text-center">
              <div className="text-[11px] font-medium text-[#94A3B8]">Net Stall</div>
              <div className="mt-2 font-mono text-xl font-bold text-[#EF4444]">
                {summary.net_stall_ms.toFixed(1)} ms
              </div>
            </div>
            <div className="col-span-2 rounded-lg border border-[#283042] bg-[#1C212C] px-3 py-4 text-center sm:col-span-1">
              <div className="text-[11px] font-medium text-[#94A3B8]">Worst Stutter</div>
              <div className="mt-2 font-mono text-xl font-bold text-[#EF4444]">
                {summary.worst_stutter_ms.toFixed(1)} ms
              </div>
            </div>
          </div>

          {/* Presentation Cadence */}
          <div className="rounded-lg border border-[#283042] bg-[#1C212C] px-5 py-4">
            <h3 className="text-xs font-semibold text-white">Presentation Cadence</h3>
            {summary.is_monitor_all ? (
              <p className="mt-2 text-xs text-[#94A3B8]">
                Cadence telemetry unavailable in Monitor-All mode. Select a specific target process to compute rolling baseline floors.
              </p>
            ) : summary.binding_floor_source === 'NONE' ? (
              <div className="mt-2.5 grid grid-cols-1 gap-x-6 gap-y-2 text-xs text-[#CBD5E1] sm:grid-cols-3">
                <div>
                  Baseline Cadence:{' '}
                  <span className="text-[#94A3B8]">Pending warmup (&gt;= 8 frames)</span>
                </div>
                <div>
                  Active Profile:{' '}
                  <span className="text-white">{pacingProfileDisplay(summary.pacing_profile)}</span>
                </div>
                <div>
                  Static Threshold:{' '}
                  <span className="font-mono text-white">
                    &gt;= {summary.static_floor_ms.toFixed(1)} ms
                  </span>
                </div>
              </div>
            ) : (
              <div className="mt-2.5 grid grid-cols-1 gap-x-6 gap-y-2 text-xs text-[#CBD5E1] sm:grid-cols-3">
                <div>
                  Baseline Cadence:{' '}
                  <span className="font-mono text-white">
                    {summary.rolling_baseline_ms.toFixed(1)} ms ({Math.round(summary.rolling_fps)} FPS)
                  </span>
                </div>
                <div>
                  Active Profile:{' '}
                  <span className="text-white">{pacingProfileDisplay(summary.pacing_profile)}</span>
                </div>
                <div>
                  Binding Floor:{' '}
                  <span className="font-mono text-white">
                    &gt;= {summary.estimated_binding_floor_ms.toFixed(1)} ms (
                    {summary.binding_floor_source === 'DYNAMIC' ? 'Dynamic' : 'Static'})
                  </span>
                </div>
                <div>
                  Dynamic Trigger:{' '}
                  <span className="font-mono text-white">
                    &gt;= {summary.estimated_dynamic_floor_ms.toFixed(1)} ms ({summary.spike_multiplier.toFixed(1)}x)
                  </span>
                </div>
                <div className="sm:col-span-2">
                  Static Threshold:{' '}
                  <span className="font-mono text-white">
                    &gt;= {summary.static_floor_ms.toFixed(1)} ms ({summary.present_threshold_ms.toFixed(1)} ms + 5% margin)
                  </span>
                </div>
              </div>
            )}
          </div>

          {/* Top Stutter Causes Table */}
          <div className="rounded-lg border border-[#283042] bg-[#1C212C] px-5 py-4">
            <h3 className="text-xs font-semibold text-white">Top Stutter Causes</h3>
            <div className="mt-3 overflow-x-auto">
              <table className="w-full border-collapse text-left text-xs">
                <thead>
                  <tr className="border-b border-[#242B3A] text-[10px] font-semibold uppercase tracking-wider text-[#64748B]">
                    <th className="py-2 pr-3">Hypothesis</th>
                    <th className="py-2 pr-3">Top Driver</th>
                    <th className="py-2 pr-3 text-right">Count</th>
                    <th className="py-2 pr-3 text-right">Total Stall</th>
                    <th className="py-2 text-right">Stall %</th>
                  </tr>
                </thead>
                <tbody>
                  {summary.culprits.length === 0 ? (
                    <tr>
                      <td colSpan={5} className="py-6 text-center text-[#64748B]">
                        No correlated stutter causes recorded in this session yet.
                      </td>
                    </tr>
                  ) : (
                    summary.culprits.map((c, idx) => (
                      <tr
                        key={c.hypothesis}
                        className={idx % 2 === 1 ? 'bg-[#222836]' : 'bg-transparent'}
                      >
                        <td className="py-2.5 pl-2 pr-3 text-[#F1F5F9]">
                          {hypothesisDisplay(c.hypothesis)}
                        </td>
                        <td className="py-2.5 pr-3 font-mono text-[#CBD5E1]">
                          {c.top_driver_module || '-'}
                        </td>
                        <td className="py-2.5 pr-3 text-right font-mono text-[#CBD5E1]">
                          {c.count}
                        </td>
                        <td className="py-2.5 pr-3 text-right font-mono text-[#F1F5F9]">
                          {c.total_stall_ms.toFixed(1)} ms
                        </td>
                        <td className="py-2.5 pr-2 text-right font-mono text-[#CBD5E1]">
                          {c.stall_pct.toFixed(1)}%
                        </td>
                      </tr>
                    ))
                  )}
                </tbody>
              </table>
            </div>
          </div>
        </div>

        {/* Footer Actions */}
        <div className="flex flex-wrap items-center justify-between gap-2 border-t border-[#262D3C] bg-[#161A22] px-5 py-3.5">
          <div className="flex flex-wrap items-center gap-2.5">
            <button
              type="button"
              onClick={handleCopySummary}
              className="rounded-md border border-[#303A4E] bg-[#1C212C] px-4 py-2 text-xs font-semibold text-[#F1F5F9] transition hover:bg-[#262D3D]"
            >
              {copyFeedback ?? 'Copy Summary'}
            </button>
            <button
              type="button"
              onClick={handleExportJson}
              className="rounded-md border border-[#303A4E] bg-[#1C212C] px-4 py-2 text-xs font-semibold text-[#F1F5F9] transition hover:bg-[#262D3D]"
            >
              Export JSON
            </button>
            <button
              type="button"
              onClick={onExportBundle}
              disabled={reportCount === 0}
              className="rounded-md border border-[#303A4E] bg-[#1C212C] px-4 py-2 text-xs font-semibold text-[#F1F5F9] transition hover:bg-[#262D3D] disabled:cursor-not-allowed disabled:opacity-45"
            >
              Export Bundle
            </button>
            <button
              type="button"
              onClick={onReset}
              className="rounded-md bg-[#C81E1E] px-5 py-2 text-xs font-semibold text-white transition hover:bg-[#DC2626]"
            >
              Reset
            </button>
          </div>
          <button
            type="button"
            onClick={onClose}
            className="rounded-md border border-[#303A4E] bg-[#1C212C] px-5 py-2 text-xs font-semibold text-[#F1F5F9] transition hover:bg-[#262D3D]"
          >
            Close
          </button>
        </div>
      </div>
    </div>
  );
};
