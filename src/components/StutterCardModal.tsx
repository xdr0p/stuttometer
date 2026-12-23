import React, { useEffect, useRef, useState } from 'react';
import { Download, Copy, X } from 'lucide-react';
import { DiagnosticReport } from '../engine/types';
import { renderStutterCard } from '../engine/cardRenderer';
import { copyCanvasPngToClipboard } from '../utils/clipboard';
import { useModalA11y } from '../utils/useModalA11y';

interface StutterCardModalProps {
  open: boolean;
  report: DiagnosticReport | null;
  redact: boolean;
  onClose: () => void;
}

export const StutterCardModal: React.FC<StutterCardModalProps> = ({
  open,
  report,
  redact,
  onClose,
}) => {
  const canvasRef = useRef<HTMLCanvasElement | null>(null);
  const timerRef = useRef<number | null>(null);
  const [copyFeedback, setCopyFeedback] = useState<string | null>(null);

  useModalA11y(open && report !== null, onClose);

  useEffect(() => {
    if (open && report && canvasRef.current) {
      renderStutterCard(canvasRef.current, report, redact, 2);
    }
  }, [open, report, redact]);

  useEffect(() => {
    return () => {
      if (timerRef.current !== null) {
        window.clearTimeout(timerRef.current);
      }
    };
  }, []);

  if (!open || !report) return null;

  const handleDownload = () => {
    const canvas = canvasRef.current;
    if (!canvas) return;
    const url = canvas.toDataURL('image/png');
    const a = document.createElement('a');
    a.href = url;
    a.download = `stutto_card_${report.id}_${report.target_process.replace(/[^a-zA-Z0-9_-]/g, '_')}.png`;
    a.click();
  };

  const handleCopyImage = async () => {
    const canvas = canvasRef.current;
    if (!canvas) return;
    const ok = await copyCanvasPngToClipboard(canvas);
    setCopyFeedback(ok ? 'Copied!' : 'Use Download PNG');
    if (timerRef.current !== null) {
      window.clearTimeout(timerRef.current);
    }
    timerRef.current = window.setTimeout(() => {
      setCopyFeedback(null);
      timerRef.current = null;
    }, 1800);
  };

  return (
    <div
      className="fixed inset-0 z-50 flex items-center justify-center bg-black/75 p-4 backdrop-blur-[1px]"
      role="dialog"
      aria-modal="true"
      aria-labelledby="stutter-card-title"
      onClick={(e) => {
        if (e.target === e.currentTarget) onClose();
      }}
    >
      <div className="flex max-h-[92vh] w-full max-w-[980px] flex-col overflow-hidden rounded-lg border border-[#283042] bg-[#111317] shadow-2xl">
        <div className="flex items-center justify-between border-b border-[#262D3C] bg-[#161A22] px-4 py-2.5">
          <h2 id="stutter-card-title" className="text-sm font-semibold text-[#E2E8F0]">
            Visual Stutter Card Preview (#{report.id})
          </h2>
          <button
            type="button"
            onClick={onClose}
            aria-label="Close Card Preview"
            className="rounded p-1 text-[#94A3B8] transition hover:bg-[#242B3A] hover:text-white"
          >
            <X className="h-4 w-4" />
          </button>
        </div>

        <div className="flex items-center justify-center overflow-auto bg-[#0D0F13] p-4">
          <canvas
            ref={canvasRef}
            data-testid="stutter-card-canvas"
            className="h-auto w-full max-w-[920px] rounded border border-[#2A354B] shadow-lg"
          />
        </div>

        <div className="flex flex-wrap items-center justify-between gap-2 border-t border-[#262D3C] bg-[#161A22] px-4 py-3">
          <span className="text-xs text-[#94A3B8]">
            High-resolution 2080x1170 PNG card ready for Discord, GitHub issues, or forums.
          </span>
          <div className="flex items-center gap-2.5">
            <button
              type="button"
              onClick={handleCopyImage}
              className="inline-flex items-center gap-1.5 rounded-md border border-[#303A4E] bg-[#1C212C] px-4 py-2 text-xs font-semibold text-[#F1F5F9] transition hover:bg-[#262D3D]"
            >
              <Copy className="h-3.5 w-3.5" />
              {copyFeedback ?? 'Copy Card'}
            </button>
            <button
              type="button"
              onClick={handleDownload}
              className="inline-flex items-center gap-1.5 rounded-md bg-[#10B981] px-4 py-2 text-xs font-semibold text-[#062217] transition hover:bg-[#14C98E]"
            >
              <Download className="h-3.5 w-3.5" />
              Download PNG
            </button>
          </div>
        </div>
      </div>
    </div>
  );
};
