import React from 'react';
import { DiagnosticReport, OsdPosition, TriggerSource } from '../engine/types';
import {
  attributionDisplayLabel,
  hypothesisDisplay,
  severityColorHex,
} from '../engine/presets';

interface OsdToastProps {
  report: DiagnosticReport | null;
  position: OsdPosition;
}

const POSITION_CLASSES: Record<OsdPosition, string> = {
  [OsdPosition.TOP_RIGHT]: 'top-5 right-5',
  [OsdPosition.BOTTOM_RIGHT]: 'bottom-10 right-5',
  [OsdPosition.TOP_LEFT]: 'top-5 left-5',
  [OsdPosition.BOTTOM_LEFT]: 'bottom-10 left-5',
};

export const OsdToast: React.FC<OsdToastProps> = ({ report, position }) => {
  if (!report) return null;

  const topDiag = report.diagnoses[0];
  const sevColor = severityColorHex(report.severity);
  const confPct = Math.round((topDiag?.confidence ?? 0) * 100);
  const isAudio = report.trigger.source === TriggerSource.AUDIO_GLITCH;
  const badgeText = isAudio
    ? 'AUDIO GLITCH'
    : `${report.trigger.duration_ms.toFixed(1)} ms STUTTER`;

  return (
    <div
      role="status"
      aria-live="polite"
      data-testid="osd-toast"
      className={`pointer-events-none fixed z-40 w-[370px] max-w-[calc(100vw-2rem)] overflow-hidden rounded border border-[#2A354B] bg-[#11151F]/95 shadow-2xl ${POSITION_CLASSES[position]}`}
    >
      <div className="flex">
        <div className="w-1.5 shrink-0" style={{ backgroundColor: sevColor }} />
        <div className="min-w-0 flex-1 px-4 py-3">
          <div className="flex items-baseline justify-between gap-2">
            <span className="truncate text-sm font-bold text-white">
              {report.target_process}
            </span>
            <span
              className="shrink-0 font-mono text-sm font-bold"
              style={{ color: sevColor }}
            >
              {badgeText}
            </span>
          </div>
          <p className="mt-1 truncate text-xs text-[#94A3B8]">
            {topDiag?.summary || hypothesisDisplay(topDiag?.hypothesis || 'unattributed')}
          </p>
          <div className="mt-2.5 flex items-center justify-between text-[11px] font-semibold tracking-wide">
            <span className="text-[#CBD5E1]">{attributionDisplayLabel(report.attribution)}</span>
            <span className="font-mono text-[#94A3B8]">{confPct}% CONF</span>
          </div>
        </div>
      </div>
    </div>
  );
};
