import React, { useCallback, useEffect, useMemo, useRef, useState } from 'react';
import {
  BenchmarkSummary,
  DiagnosticReport,
  GuiConfig,
  ReportSeverity,
  TriggerSource,
} from './engine/types';
import {
  createDefaultGuiConfig,
  detectionPresetDisplay,
  meetsMinSeverity,
  sanitizeGuiConfig,
} from './engine/presets';
import {
  computeBenchmarkSummary,
  exportSessionBundleJson,
  formatDurationMMSS,
} from './engine/benchmark';
import { FrameRingBuffer } from './engine/ringBuffer';
import {
  generateSimulatedBatchFrames,
  generateSimulatedReport,
  parseImportedStuttometerTrace,
  SIMULATED_PROCESSES,
} from './engine/simulator';
import { playDiagnosticCue } from './engine/soundCues';
import { StutterTable } from './components/StutterTable';
import { ReportInspector } from './components/ReportInspector';
import { SessionSummaryModal } from './components/SessionSummaryModal';
import { SettingsModal } from './components/SettingsModal';
import { StutterCardModal } from './components/StutterCardModal';
import { OsdToast } from './components/OsdToast';

const CONFIG_STORAGE_KEY = 'stuttometer_web_config_v1';

function loadSavedConfig(): GuiConfig {
  const defaults = createDefaultGuiConfig();
  if (typeof window === 'undefined') return defaults;
  try {
    const raw = window.localStorage.getItem(CONFIG_STORAGE_KEY);
    if (!raw) return defaults;
    return sanitizeGuiConfig(JSON.parse(raw));
  } catch {
    return defaults;
  }
}

export const App: React.FC = () => {
  const [config, setConfig] = useState<GuiConfig>(loadSavedConfig);
  const [selectedPid, setSelectedPid] = useState<number>(() => {
    const initial = loadSavedConfig();
    return SIMULATED_PROCESSES.some((p) => p.pid === initial.target_pid)
      ? initial.target_pid
      : 0;
  });
  const [isCapturing, setIsCapturing] = useState<boolean>(false);
  const [elapsedMs, setElapsedMs] = useState<number>(0);
  const [reports, setReports] = useState<DiagnosticReport[]>([]);
  const [frameCount, setFrameCount] = useState<number>(0);
  const [selectedReportId, setSelectedReportId] = useState<number | null>(null);
  const [importNotice, setImportNotice] = useState<string | null>(null);
  const [isDragActive, setIsDragActive] = useState<boolean>(false);

  const [summaryOpen, setSummaryOpen] = useState<boolean>(false);
  const [settingsOpen, setSettingsOpen] = useState<boolean>(false);
  const [cardModalOpen, setCardModalOpen] = useState<boolean>(false);
  const [osdReport, setOsdReport] = useState<DiagnosticReport | null>(null);

  const fileInputRef = useRef<HTMLInputElement | null>(null);
  const frameRingRef = useRef<FrameRingBuffer>(new FrameRingBuffer(16384));
  const nextReportIdRef = useRef<number>(1);
  const scenarioIdxRef = useRef<number>(0);
  const frameSeedRef = useRef<number>(0);
  const osdTimerRef = useRef<number | null>(null);
  const configRef = useRef<GuiConfig>(config);

  useEffect(() => {
    configRef.current = config;
    try {
      window.localStorage.setItem(CONFIG_STORAGE_KEY, JSON.stringify(config));
    } catch {
      // Ignore storage quota issues
    }
  }, [config]);

  useEffect(() => {
    return () => {
      if (osdTimerRef.current !== null) {
        window.clearTimeout(osdTimerRef.current);
      }
    };
  }, []);

  const activeTarget = useMemo(() => {
    return (
      SIMULATED_PROCESSES.find((p) => p.pid === selectedPid) ?? SIMULATED_PROCESSES[0]
    );
  }, [selectedPid]);

  const triggerOsd = useCallback((report: DiagnosticReport) => {
    const cfg = configRef.current;
    if (!cfg.enable_osd) return;
    if (report.event_context.policy_applied) return;
    if (!meetsMinSeverity(report.severity, cfg.min_osd_severity)) return;

    setOsdReport(report);
    if (osdTimerRef.current !== null) {
      window.clearTimeout(osdTimerRef.current);
    }
    osdTimerRef.current = window.setTimeout(() => {
      setOsdReport(null);
      osdTimerRef.current = null;
    }, cfg.osd_duration_ms);
  }, []);

  const handleStart = useCallback(() => {
    setImportNotice(null);
    setIsCapturing(true);
    if (configRef.current.enable_sound_cues) {
      playDiagnosticCue('start');
    }
  }, []);

  const handleStop = useCallback(() => {
    setIsCapturing(false);
    if (configRef.current.enable_sound_cues) {
      playDiagnosticCue('stop');
    }
  }, []);

  const handleClear = useCallback(() => {
    if (osdTimerRef.current !== null) {
      window.clearTimeout(osdTimerRef.current);
      osdTimerRef.current = null;
    }
    frameRingRef.current.clear();
    setReports([]);
    setFrameCount(0);
    setElapsedMs(0);
    setSelectedReportId(null);
    setOsdReport(null);
    setImportNotice(null);
    nextReportIdRef.current = 1;
    scenarioIdxRef.current = 0;
    frameSeedRef.current = 0;
  }, []);

  const handleTargetChange = (pid: number) => {
    const proc = SIMULATED_PROCESSES.find((p) => p.pid === pid) ?? SIMULATED_PROCESSES[0];
    if (pid !== selectedPid) {
      // Reset frame buffer and elapsed timer so frametimes from distinct target processes never mix
      frameRingRef.current.clear();
      setFrameCount(0);
      setElapsedMs(0);
      frameSeedRef.current = 0;
    }
    setSelectedPid(pid);
    setConfig((prev) => ({
      ...prev,
      target_pid: proc.pid,
      target_process_name: proc.name,
    }));
  };

  // Optional ?autostart=1 support
  useEffect(() => {
    const params = new URLSearchParams(window.location.search);
    if (params.get('autostart') === '1') {
      handleStart();
    }
  }, [handleStart]);

  // Global Ctrl+F11 hotkey matching desktop Stuttometer
  useEffect(() => {
    const onKeyDown = (e: KeyboardEvent) => {
      if (e.ctrlKey && e.key === 'F11') {
        e.preventDefault();
        if (isCapturing) handleStop();
        else handleStart();
      }
    };
    window.addEventListener('keydown', onKeyDown);
    return () => window.removeEventListener('keydown', onKeyDown);
  }, [isCapturing, handleStart, handleStop]);

  // Simulated ETW telemetry stream while capturing (drift-free monotonic timing + O(1) ring buffer)
  useEffect(() => {
    if (!isCapturing) return;

    const tickMs = 250;
    let msSinceLastStutter = 1350; // Fire first stutter cleanly within ~1.2s of starting
    let lastTickPerf = performance.now();

    const interval = window.setInterval(() => {
      const nowPerf = performance.now();
      const deltaMs = Math.max(50, Math.min(2000, nowPerf - lastTickPerf));
      lastTickPerf = nowPerf;

      const cfg = configRef.current;
      setElapsedMs((prev) => prev + deltaMs);

      // Ingest simulated frame batch into fixed-capacity ring buffer
      const framesPerTick = Math.max(8, Math.round((activeTarget.nominal_fps * deltaMs) / 1000));
      const batch = generateSimulatedBatchFrames(
        activeTarget.nominal_fps,
        framesPerTick,
        frameSeedRef.current,
      );
      frameSeedRef.current += framesPerTick;
      frameRingRef.current.pushBatch(batch);

      msSinceLastStutter += deltaMs;
      const cadenceThreshold = Math.max(2200, cfg.cooldown_ms + 1400);
      if (msSinceLastStutter >= cadenceThreshold) {
        msSinceLastStutter = 0;
        const generated = generateSimulatedReport({
          nextId: nextReportIdRef.current,
          scenarioIndex: scenarioIdxRef.current++,
          target: activeTarget,
          config: cfg,
        });

        if (generated) {
          nextReportIdRef.current += 1;
          frameRingRef.current.push(generated.trigger.duration_ms);
          setReports((prev) => {
            const next = [...prev, generated];
            return next.length > 500 ? next.slice(next.length - 500) : next;
          });
          setSelectedReportId((prev) => (prev === null ? generated.id : prev));
          if (cfg.enable_sound_cues) {
            playDiagnosticCue('stutter', generated.severity);
          }
          triggerOsd(generated);
        }
      }

      setFrameCount(frameRingRef.current.size);
    }, tickMs);

    return () => window.clearInterval(interval);
  }, [isCapturing, activeTarget, triggerOsd]);

  const importTraceFile = useCallback(async (file: File) => {
    try {
      const text = await file.text();
      const result = parseImportedStuttometerTrace(text, nextReportIdRef.current);
      if (result.reports.length === 0) {
        setImportNotice('No diagnostic reports found in the selected file.');
        return;
      }
      nextReportIdRef.current += result.reports.length;
      if (result.extractedFramesMs.length > 0) {
        frameRingRef.current.pushBatch(result.extractedFramesMs);
        setFrameCount(frameRingRef.current.size);
      }
      if (result.durationMs > 0) {
        setElapsedMs((prev) => prev + result.durationMs);
      }
      setReports((prev) => {
        const next = [...prev, ...result.reports];
        return next.length > 500 ? next.slice(next.length - 500) : next;
      });
      setSelectedReportId(result.reports[0].id);
      setImportNotice(
        `Loaded ${result.reports.length} report${result.reports.length === 1 ? '' : 's'} from ${file.name}`,
      );
    } catch (err) {
      setImportNotice(
        err instanceof Error
          ? `Import error: ${err.message}`
          : 'Failed to parse JSON or JSONL trace file.',
      );
    }
  }, []);

  const handleImportFile = async (e: React.ChangeEvent<HTMLInputElement>) => {
    const file = e.target.files?.[0];
    e.target.value = '';
    if (!file) return;
    await importTraceFile(file);
  };

  const handleDragOver = (e: React.DragEvent<HTMLDivElement>) => {
    e.preventDefault();
    if (!isDragActive) setIsDragActive(true);
  };

  const handleDragLeave = (e: React.DragEvent<HTMLDivElement>) => {
    if (e.currentTarget.contains(e.relatedTarget as Node | null)) return;
    setIsDragActive(false);
  };

  const handleDrop = async (e: React.DragEvent<HTMLDivElement>) => {
    e.preventDefault();
    setIsDragActive(false);
    const file = e.dataTransfer.files?.[0];
    if (file) {
      await importTraceFile(file);
    }
  };

  const filteredReports = useMemo(() => {
    return reports.filter((r) => meetsMinSeverity(r.severity, config.list_severity_filter));
  }, [reports, config.list_severity_filter]);

  // Keep selectedReportId synchronized when the Show severity filter changes
  useEffect(() => {
    if (selectedReportId !== null && !filteredReports.some((r) => r.id === selectedReportId)) {
      setSelectedReportId(filteredReports[0]?.id ?? null);
    }
  }, [filteredReports, selectedReportId]);

  const selectedReport = useMemo(() => {
    if (selectedReportId === null) return null;
    return filteredReports.find((r) => r.id === selectedReportId) ?? null;
  }, [filteredReports, selectedReportId]);

  const audioCount = useMemo(
    () => reports.filter((r) => r.trigger.source === TriggerSource.AUDIO_GLITCH).length,
    [reports],
  );

  const buildCurrentSummary = useCallback((): BenchmarkSummary => {
    return computeBenchmarkSummary({
      frameDurationsMs: frameRingRef.current.toArray(),
      reports,
      durationMs: elapsedMs,
      targetProcess: activeTarget.name,
      targetPid: activeTarget.pid,
      config,
      redact: config.redact,
    });
  }, [reports, elapsedMs, activeTarget, config]);

  // Lazy benchmark aggregation: only sort and compute percentiles while Session Summary is open
  const benchmarkSummary = useMemo(() => {
    if (!summaryOpen) {
      return computeBenchmarkSummary({
        frameDurationsMs: [],
        reports: [],
        durationMs: 0,
        targetProcess: activeTarget.name,
        targetPid: activeTarget.pid,
        config,
        redact: config.redact,
      });
    }
    return buildCurrentSummary();
    // frameCount is intentionally included so live capture refreshes the open summary modal
    // eslint-disable-next-line react-hooks/exhaustive-deps
  }, [summaryOpen, frameCount, buildCurrentSummary, activeTarget, config]);

  const handleExportBundle = useCallback(() => {
    const summary = buildCurrentSummary();
    const json = exportSessionBundleJson({
      reports,
      summary,
      config,
      redact: config.redact,
    });
    const blob = new Blob([json], { type: 'application/json' });
    const url = URL.createObjectURL(blob);
    const a = document.createElement('a');
    a.href = url;
    a.download = `stutto_session_${Date.now()}.json`;
    a.click();
    URL.revokeObjectURL(url);
  }, [buildCurrentSummary, reports, config]);

  const scaleFactor = config.ui_scale || 1;

  return (
    <div
      className="relative flex min-h-screen flex-col bg-[#111317] text-[#F1F5F9]"
      style={scaleFactor !== 1 ? { fontSize: `${Math.round(scaleFactor * 100)}%` } : undefined}
      onDragOver={handleDragOver}
      onDragLeave={handleDragLeave}
      onDrop={handleDrop}
    >
      {/* Drag-and-Drop Trace Import Overlay */}
      {isDragActive && (
        <div className="pointer-events-none fixed inset-0 z-50 flex items-center justify-center bg-[#0B0E14]/85 backdrop-blur-[2px]">
          <div className="rounded-lg border-2 border-dashed border-[#10B981] bg-[#161A22] px-8 py-6 text-center shadow-2xl">
            <div className="text-sm font-semibold text-white">
              Drop Stuttometer Trace File
            </div>
            <div className="mt-1 text-xs text-[#94A3B8]">
              Supports JSON Diagnostic Reports (v1.6), Session Bundles (v1.1), and JSONL streams
            </div>
          </div>
        </div>
      )}

      {/* Hidden JSON/JSONL Trace File Picker */}
      <input
        ref={fileInputRef}
        type="file"
        accept=".json,.jsonl,application/json"
        className="hidden"
        onChange={handleImportFile}
      />

      {/* Top Window Title Strip */}
      <header className="flex items-center justify-between border-b border-[#262D3C] bg-[#111317] px-3.5 py-2">
        <div className="flex items-center gap-2.5">
          <svg
            xmlns="http://www.w3.org/2000/svg"
            viewBox="0 0 512 512"
            className="h-5 w-5 shrink-0"
            aria-hidden="true"
          >
            <g transform="translate(14, 0)">
              <path
                d="M 86 206 C 86 148 128 116 195 116 C 260 116 298 147 302 198 L 241 204 C 238 174 221 158 195 158 C 169 158 152 173 152 196 C 152 220 167 232 209 245 C 268 263 304 287 304 343 C 304 403 262 438 190 438 C 120 438 80 398 76 340 L 137 334 C 140 368 160 394 190 394 C 220 394 239 377 239 349 C 239 323 222 310 181 296 C 120 276 86 253 86 206 Z"
                fill="#FFFFFF"
              />
              <path
                d="M 318 118 L 366 118 C 365 174 357 218 350 248 L 412 376 L 474 248 C 467 218 459 174 458 118 L 506 118 L 506 438 L 456 438 L 456 242 L 412 338 L 368 242 L 368 438 L 318 438 Z"
                fill="#10B981"
              />
            </g>
          </svg>
          <h1 className="truncate text-xs font-medium text-[#E2E8F0] sm:text-[13px]">
            Stuttometer - Real-Time ETW Stutter &amp; Glitch Diagnostic Utility
          </h1>
        </div>
        <span className="hidden text-[11px] font-medium text-[#64748B] sm:inline">
          Web Diagnostics Mode (Simulated ETW + JSON/JSONL Import)
        </span>
      </header>

      {/* Primary Target & Utility Bar */}
      <div className="flex flex-wrap items-center justify-between gap-2.5 border-b border-[#262D3C] bg-[#161A22] px-4 py-2.5">
        <div className="flex flex-wrap items-center gap-2.5">
          <label htmlFor="target-process-select" className="text-xs font-semibold text-[#CBD5E1]">
            Target:
          </label>
          <select
            id="target-process-select"
            value={selectedPid}
            onChange={(e) => handleTargetChange(Number(e.target.value))}
            className="min-w-[220px] rounded border border-[#303A4E] bg-[#13161D] px-3 py-1.5 text-xs text-[#F1F5F9] outline-none focus:border-[#10B981]"
          >
            {SIMULATED_PROCESSES.map((proc) => (
              <option key={proc.pid} value={proc.pid}>
                {proc.label}
              </option>
            ))}
          </select>
          <button
            type="button"
            onClick={() => fileInputRef.current?.click()}
            title="Import an exported Stuttometer JSON report, session bundle, or JSONL stream"
            className="rounded border border-[#303A4E] bg-[#1C212C] px-3.5 py-1.5 text-xs font-semibold text-[#F1F5F9] transition hover:bg-[#262D3D]"
          >
            Browse
          </button>
          {importNotice && (
            <span className="text-xs text-[#10B981]" role="status">
              {importNotice}
            </span>
          )}
        </div>

        <div className="flex items-center gap-2.5">
          <button
            type="button"
            onClick={() => setSummaryOpen(true)}
            className="rounded border border-[#303A4E] bg-[#1C212C] px-4 py-1.5 text-xs font-semibold text-[#F1F5F9] transition hover:bg-[#262D3D]"
          >
            Session Summary
          </button>
          <button
            type="button"
            onClick={() => setSettingsOpen(true)}
            className="rounded border border-[#303A4E] bg-[#1C212C] px-4 py-1.5 text-xs font-semibold text-[#F1F5F9] transition hover:bg-[#262D3D]"
          >
            Settings
          </button>
        </div>
      </div>

      {/* Capture Action & Filter Toolbar */}
      <div className="flex flex-wrap items-center justify-between gap-2.5 bg-[#161A22]/60 px-4 py-2.5">
        <div className="flex items-center gap-2">
          <button
            type="button"
            onClick={handleStart}
            disabled={isCapturing}
            className="min-w-[78px] rounded bg-[#10B981] px-4 py-1.5 text-xs font-bold text-[#062217] transition hover:bg-[#14C98E] disabled:cursor-not-allowed disabled:bg-[#163A2E] disabled:text-[#64748B]"
          >
            Start
          </button>
          <button
            type="button"
            onClick={handleStop}
            disabled={!isCapturing}
            className="min-w-[78px] rounded border border-[#303A4E] bg-[#1C212C] px-4 py-1.5 text-xs font-semibold text-[#F1F5F9] transition hover:border-[#EF4444] hover:bg-[#3A1B20] disabled:cursor-not-allowed disabled:border-[#242B3A] disabled:bg-[#161A22] disabled:text-[#64748B]"
          >
            Stop
          </button>
          <button
            type="button"
            onClick={handleClear}
            disabled={reports.length === 0 && frameCount === 0}
            className="min-w-[78px] rounded border border-[#303A4E] bg-[#1C212C] px-4 py-1.5 text-xs font-semibold text-[#F1F5F9] transition hover:bg-[#262D3D] disabled:cursor-not-allowed disabled:border-[#242B3A] disabled:bg-[#161A22] disabled:text-[#64748B]"
          >
            Clear
          </button>
        </div>

        <div className="flex flex-wrap items-center gap-3">
          <div className="flex items-center gap-2">
            <label htmlFor="severity-filter-select" className="text-xs font-semibold text-[#CBD5E1]">
              Show:
            </label>
            <select
              id="severity-filter-select"
              value={config.list_severity_filter}
              onChange={(e) =>
                setConfig((prev) => ({
                  ...prev,
                  list_severity_filter: e.target.value as ReportSeverity,
                }))
              }
              className="rounded border border-[#303A4E] bg-[#13161D] px-3 py-1.5 text-xs text-[#F1F5F9] outline-none focus:border-[#10B981]"
            >
              <option value={ReportSeverity.ALL}>All Severities</option>
              <option value={ReportSeverity.WARNING}>Noticeable &amp; Severe</option>
              <option value={ReportSeverity.DANGER}>Severe Only</option>
            </select>
          </div>
          <span
            className="text-xs font-medium text-[#94A3B8]"
            data-testid="detection-preset-badge"
          >
            Detection: <span className="text-[#CBD5E1]">{detectionPresetDisplay(config.detection_preset)}</span>
          </span>
        </div>
      </div>

      {/* Main Split Workspace */}
      <main className="flex flex-1 flex-col overflow-hidden">
        <StutterTable
          reports={filteredReports}
          selectedId={selectedReport?.id ?? null}
          onSelect={(id) => setSelectedReportId(id)}
          isCapturing={isCapturing}
        />
        <ReportInspector
          report={selectedReport}
          redact={config.redact}
          onOpenCardPreview={() => setCardModalOpen(true)}
        />
      </main>

      {/* Bottom Status Bar */}
      <footer className="flex flex-wrap items-center justify-between gap-2 border-t border-[#262D3C] bg-[#111317] px-4 py-1.5 text-xs text-[#94A3B8]">
        <div className="flex items-center gap-2">
          <span
            className={`inline-block h-2 w-2 rounded-full ${
              isCapturing ? 'animate-pulse bg-[#10B981]' : 'bg-[#64748B]'
            }`}
            aria-hidden="true"
          />
          <span className="font-semibold tracking-wide text-[#CBD5E1]" data-testid="capture-status">
            {isCapturing ? 'CAPTURING' : 'IDLE'}
          </span>
        </div>
        <div className="font-mono text-[#94A3B8]" data-testid="status-counters">
          Time: {formatDurationMMSS(elapsedMs)} | Events: {reports.length} | Audio: {audioCount}
        </div>
      </footer>

      {/* Modals & Overlays */}
      <SessionSummaryModal
        open={summaryOpen}
        summary={benchmarkSummary}
        reportCount={reports.length}
        onExportBundle={handleExportBundle}
        onReset={handleClear}
        onClose={() => setSummaryOpen(false)}
      />

      <SettingsModal
        open={settingsOpen}
        config={config}
        displayHz={activeTarget.display_hz}
        onSave={(nextCfg) => setConfig(nextCfg)}
        onClose={() => setSettingsOpen(false)}
      />

      <StutterCardModal
        open={cardModalOpen}
        report={selectedReport}
        redact={config.redact}
        onClose={() => setCardModalOpen(false)}
      />

      <OsdToast report={osdReport} position={config.osd_position} />
    </div>
  );
};

export default App;
