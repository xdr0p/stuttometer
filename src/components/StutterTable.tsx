import React, { useEffect, useMemo, useRef, useState } from 'react';
import { DiagnosticReport, EventContextClass } from '../engine/types';
import {
  attributionColorHex,
  hypothesisDisplay,
  severityColorHex,
  triggerReasonDisplay,
} from '../engine/presets';

type SortKey = 'id' | 'duration' | 'confidence' | 'process';
type SortDir = 'asc' | 'desc';

interface StutterTableProps {
  reports: DiagnosticReport[];
  selectedId: number | null;
  onSelect: (id: number) => void;
  isCapturing: boolean;
}

export const StutterTable: React.FC<StutterTableProps> = ({
  reports,
  selectedId,
  onSelect,
  isCapturing,
}) => {
  const [sortKey, setSortKey] = useState<SortKey>('id');
  const [sortDir, setSortDir] = useState<SortDir>('asc');
  const containerRef = useRef<HTMLDivElement | null>(null);
  const prevCountRef = useRef<number>(reports.length);

  const sortedReports = useMemo(() => {
    if (sortKey === 'id' && sortDir === 'asc') return reports;
    const copy = [...reports];
    copy.sort((a, b) => {
      let cmp = 0;
      switch (sortKey) {
        case 'id':
          cmp = a.id - b.id;
          break;
        case 'duration':
          cmp = a.trigger.duration_ms - b.trigger.duration_ms;
          break;
        case 'confidence':
          cmp = (a.diagnoses[0]?.confidence ?? 0) - (b.diagnoses[0]?.confidence ?? 0);
          break;
        case 'process':
          cmp = a.target_process.localeCompare(b.target_process);
          break;
      }
      return sortDir === 'asc' ? cmp : -cmp;
    });
    return copy;
  }, [reports, sortKey, sortDir]);

  // Auto-scroll to newest row during live capture when viewing chronological order
  useEffect(() => {
    if (
      isCapturing &&
      sortKey === 'id' &&
      sortDir === 'asc' &&
      reports.length > prevCountRef.current &&
      containerRef.current
    ) {
      containerRef.current.scrollTop = containerRef.current.scrollHeight;
    }
    prevCountRef.current = reports.length;
  }, [reports.length, isCapturing, sortKey, sortDir]);

  const toggleSort = (key: SortKey) => {
    if (sortKey === key) {
      setSortDir((d) => (d === 'asc' ? 'desc' : 'asc'));
    } else {
      setSortKey(key);
      setSortDir(key === 'id' || key === 'process' ? 'asc' : 'desc');
    }
  };

  const handleRowKeyDown = (e: React.KeyboardEvent<HTMLTableRowElement>, idx: number, id: number) => {
    if (e.key === 'Enter' || e.key === ' ') {
      e.preventDefault();
      onSelect(id);
    } else if (e.key === 'ArrowDown' && idx + 1 < sortedReports.length) {
      e.preventDefault();
      const next = sortedReports[idx + 1];
      onSelect(next.id);
      const nextEl = e.currentTarget.nextElementSibling as HTMLElement | null;
      nextEl?.focus();
    } else if (e.key === 'ArrowUp' && idx > 0) {
      e.preventDefault();
      const prev = sortedReports[idx - 1];
      onSelect(prev.id);
      const prevEl = e.currentTarget.previousElementSibling as HTMLElement | null;
      prevEl?.focus();
    }
  };

  const sortGlyph = (key: SortKey) => {
    if (sortKey !== key) return '';
    return sortDir === 'asc' ? ' ▲' : ' ▼';
  };

  const ariaSort = (key: SortKey): 'ascending' | 'descending' | 'none' => {
    if (sortKey !== key) return 'none';
    return sortDir === 'asc' ? 'ascending' : 'descending';
  };

  return (
    <div
      className="flex min-h-[240px] flex-1 flex-col overflow-hidden border-y border-[#262D3C] bg-[#111317]"
      data-testid="stutter-table-container"
    >
      <div ref={containerRef} className="relative flex flex-1 flex-col overflow-auto">
        <table className="w-full min-w-[760px] border-collapse text-left text-xs">
          <thead className="sticky top-0 z-10 bg-[#181C24] text-[#CBD5E1] shadow-[inset_0_-1px_0_#283042]">
            <tr>
              <th
                className="w-14 border-r border-[#283042] px-3 py-2 font-semibold"
                aria-sort={ariaSort('id')}
              >
                <button
                  type="button"
                  onClick={() => toggleSort('id')}
                  className="w-full text-left font-semibold text-[#CBD5E1] transition hover:text-white"
                >
                  #{sortGlyph('id')}
                </button>
              </th>
              <th className="w-40 border-r border-[#283042] px-3 py-2 font-semibold">Time (UTC)</th>
              <th
                className="w-44 border-r border-[#283042] px-3 py-2 font-semibold"
                aria-sort={ariaSort('process')}
              >
                <button
                  type="button"
                  onClick={() => toggleSort('process')}
                  className="w-full text-left font-semibold text-[#CBD5E1] transition hover:text-white"
                >
                  Target Process{sortGlyph('process')}
                </button>
              </th>
              <th className="w-40 border-r border-[#283042] px-3 py-2 font-semibold">
                Trigger Reason
              </th>
              <th
                className="w-28 border-r border-[#283042] px-3 py-2 font-semibold"
                aria-sort={ariaSort('duration')}
              >
                <button
                  type="button"
                  onClick={() => toggleSort('duration')}
                  className="w-full text-left font-semibold text-[#CBD5E1] transition hover:text-white"
                >
                  Duration{sortGlyph('duration')}
                </button>
              </th>
              <th className="border-r border-[#283042] px-3 py-2 font-semibold">
                Primary Culprit / Hypothesis
              </th>
              <th
                className="w-28 px-3 py-2 text-right font-semibold"
                aria-sort={ariaSort('confidence')}
              >
                <button
                  type="button"
                  onClick={() => toggleSort('confidence')}
                  className="w-full text-right font-semibold text-[#CBD5E1] transition hover:text-white"
                >
                  Confidence{sortGlyph('confidence')}
                </button>
              </th>
            </tr>
          </thead>
          {sortedReports.length > 0 && (
            <tbody>
              {sortedReports.map((report, idx) => {
                const isSelected = report.id === selectedId;
                const topDiag = report.diagnoses[0];
                const confPct = Math.round((topDiag?.confidence ?? 0) * 100);
                const sevColor = severityColorHex(report.severity);
                const attrColor = attributionColorHex(report.attribution);
                const timeShort = report.timestamp_utc.replace(/^\d{4}-\d{2}-\d{2}\s*/, '');
                const suppressed =
                  report.event_context.policy_applied &&
                  (report.event_context.classification === EventContextClass.LOADING_SCREEN ||
                    report.event_context.classification === EventContextClass.STATE_TRANSITION);

                return (
                  <tr
                    key={report.id}
                    onClick={() => onSelect(report.id)}
                    onKeyDown={(e) => handleRowKeyDown(e, idx, report.id)}
                    tabIndex={0}
                    role="row"
                    aria-selected={isSelected}
                    className={`cursor-pointer border-b border-[#1C212C] transition-colors outline-none focus-visible:ring-1 focus-visible:ring-[#10B981] ${
                      isSelected
                        ? 'bg-[#1E3A5F] text-white'
                        : idx % 2 === 1
                          ? 'bg-[#161921] text-[#E2E8F0] hover:bg-[#1B2230]'
                          : 'bg-[#111317] text-[#E2E8F0] hover:bg-[#1B2230]'
                    }`}
                  >
                    <td className="px-3 py-2 font-mono text-[#94A3B8]">{report.id}</td>
                    <td className="px-3 py-2 font-mono text-[#CBD5E1]">{timeShort}</td>
                    <td className="max-w-[180px] truncate px-3 py-2 font-medium text-white">
                      {report.target_process}
                    </td>
                    <td className="px-3 py-2 text-[#CBD5E1]">
                      {triggerReasonDisplay(report.trigger.reason)}
                    </td>
                    <td
                      className="px-3 py-2 font-mono font-semibold"
                      style={{ color: sevColor }}
                    >
                      {report.trigger.duration_ms.toFixed(1)} ms
                    </td>
                    <td className="px-3 py-2">
                      <div className="flex items-center gap-2">
                        <span
                          className="inline-block h-2 w-2 shrink-0 rounded-full"
                          style={{ backgroundColor: attrColor }}
                          aria-hidden="true"
                        />
                        <span className="truncate text-[#F1F5F9]">
                          {hypothesisDisplay(topDiag?.hypothesis ?? 'unattributed')}
                        </span>
                        {suppressed && (
                          <span className="shrink-0 rounded border border-[#303A4E] bg-[#181C26] px-1.5 py-0.5 text-[10px] font-medium text-[#94A3B8]">
                            Transition
                          </span>
                        )}
                      </div>
                    </td>
                    <td className="px-3 py-2 text-right font-mono font-semibold text-[#CBD5E1]">
                      {confPct}%
                    </td>
                  </tr>
                );
              })}
            </tbody>
          )}
        </table>
        {sortedReports.length === 0 && (
          <div className="sticky left-0 flex flex-1 items-center justify-center px-4 py-12 text-center">
            <div className="max-w-md">
              <p className="text-sm font-semibold text-[#F1F5F9]">
                {isCapturing
                  ? 'Monitoring Frame Pacing & ETW Telemetry...'
                  : 'No Stutter Events Detected'}
              </p>
              <p className="mt-1.5 text-xs text-[#94A3B8]">
                {isCapturing
                  ? 'Waiting for a frame spike, cadence judder, compositor glitch, or audio underrun.'
                  : "Click 'Start', press Ctrl+F11, or drag and drop a Stuttometer JSON/JSONL trace file."}
              </p>
            </div>
          </div>
        )}
      </div>
    </div>
  );
};
