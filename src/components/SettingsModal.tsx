import React, { useEffect, useState } from 'react';
import { X } from 'lucide-react';
import {
  AutoSaveMode,
  DEFAULT_60HZ_VBLANK_MS,
  DetectionPreset,
  FrameTriggerMode,
  GuiConfig,
  OsdPosition,
  PacingProfile,
  ProviderTier,
  ReportSeverity,
} from '../engine/types';
import {
  applyDetectionPreset,
  createDefaultGuiConfig,
  fpsToPresentThresholdMs,
  sanitizeGuiConfig,
} from '../engine/presets';
import { useModalA11y } from '../utils/useModalA11y';

interface SettingsModalProps {
  open: boolean;
  config: GuiConfig;
  displayHz: number;
  onSave: (nextConfig: GuiConfig) => void;
  onClose: () => void;
}

export const SettingsModal: React.FC<SettingsModalProps> = ({
  open,
  config,
  displayHz,
  onSave,
  onClose,
}) => {
  const [draft, setDraft] = useState<GuiConfig>(config);

  useEffect(() => {
    if (open) {
      setDraft(config);
    }
  }, [open, config]);

  useModalA11y(open, onClose);

  if (!open) return null;

  const advDisabled = !draft.advanced_unlocked;

  const handlePresetChange = (preset: DetectionPreset) => {
    setDraft((prev) => applyDetectionPreset(preset, prev));
  };

  const updateField = <K extends keyof GuiConfig>(key: K, value: GuiConfig[K]) => {
    setDraft((prev) => ({ ...prev, [key]: value }));
  };

  const updateThresholdField = <K extends keyof GuiConfig>(key: K, value: GuiConfig[K]) => {
    setDraft((prev) => ({
      ...prev,
      [key]: value,
      detection_preset: DetectionPreset.CUSTOM,
    }));
  };

  const handleResetDefaults = () => {
    const def = createDefaultGuiConfig();
    setDraft({
      ...def,
      target_pid: draft.target_pid,
      target_process_name: draft.target_process_name,
    });
  };

  const handleSave = () => {
    const sanitized = sanitizeGuiConfig(draft);
    if (sanitized.target_fps_floor && sanitized.target_fps_floor > 0) {
      sanitized.present_threshold_ms = fpsToPresentThresholdMs(sanitized.target_fps_floor);
      sanitized.present_threshold_manual = true;
    } else {
      sanitized.present_threshold_ms = DEFAULT_60HZ_VBLANK_MS;
      sanitized.present_threshold_manual = false;
    }
    onSave(sanitized);
    onClose();
  };

  const inputBase =
    'rounded border border-[#303A4E] bg-[#13161D] px-2 py-1 text-xs text-[#F1F5F9] outline-none focus:border-[#10B981] disabled:cursor-not-allowed disabled:opacity-45';

  return (
    <div
      className="fixed inset-0 z-50 flex items-center justify-center bg-black/70 p-4 backdrop-blur-[1px]"
      role="dialog"
      aria-modal="true"
      aria-labelledby="settings-dialog-title"
      onClick={(e) => {
        if (e.target === e.currentTarget) onClose();
      }}
    >
      <div className="flex max-h-[92vh] w-full max-w-[1020px] flex-col overflow-hidden rounded-lg border border-[#283042] bg-[#111317] shadow-2xl">
        {/* Title bar */}
        <div className="flex items-center justify-between border-b border-[#262D3C] bg-[#161A22] px-4 py-2.5">
          <h2 id="settings-dialog-title" className="text-sm font-semibold text-[#E2E8F0]">
            Stuttometer Settings
          </h2>
          <button
            type="button"
            onClick={onClose}
            aria-label="Close Settings"
            className="rounded p-1 text-[#94A3B8] transition hover:bg-[#242B3A] hover:text-white"
          >
            <X className="h-4 w-4" />
          </button>
        </div>

        {/* 2x2 Grid Body */}
        <div className="grid flex-1 grid-cols-1 gap-3.5 overflow-y-auto p-4 lg:grid-cols-2">
          {/* Card 1: General Preferences */}
          <section className="rounded-lg border border-[#283042] bg-[#181D27] p-4">
            <h3 className="text-xs font-semibold text-white">General Preferences</h3>
            <div className="mt-3 space-y-2.5 text-xs text-[#CBD5E1]">
              <div className="flex flex-wrap items-center gap-3">
                <label className="w-28 text-[#CBD5E1]">Capture Hotkey:</label>
                <input
                  type="text"
                  value={draft.hotkey_label}
                  readOnly
                  aria-label="Capture Hotkey"
                  className={`${inputBase} w-28 text-center font-mono`}
                />
                <label htmlFor="settings-scale" className="text-[#CBD5E1]">
                  Scale:
                </label>
                <select
                  id="settings-scale"
                  value={draft.ui_scale}
                  onChange={(e) => updateField('ui_scale', Number(e.target.value))}
                  className={`${inputBase} min-w-[120px] flex-1`}
                >
                  <option value={1}>Small (100%)</option>
                  <option value={1.15}>Medium (115%)</option>
                  <option value={1.3}>Large (130%)</option>
                </select>
              </div>

              <label className="flex cursor-pointer items-center gap-2.5">
                <input
                  type="checkbox"
                  checked={draft.enable_sound_cues}
                  onChange={(e) => updateField('enable_sound_cues', e.target.checked)}
                  className="h-3.5 w-3.5 accent-[#10B981]"
                />
                <span>Enable Sound Cues</span>
              </label>

              <label className="flex cursor-pointer items-center gap-2.5">
                <input
                  type="checkbox"
                  checked={draft.redact}
                  onChange={(e) => updateField('redact', e.target.checked)}
                  className="h-3.5 w-3.5 accent-[#10B981]"
                />
                <span>Redact Personal Info (usernames &amp; paths)</span>
              </label>

              <label className="flex cursor-pointer items-center gap-2.5">
                <input
                  type="checkbox"
                  checked={draft.enable_audio}
                  onChange={(e) => updateField('enable_audio', e.target.checked)}
                  className="h-3.5 w-3.5 accent-[#10B981]"
                />
                <span>Enable Audio Glitch Trigger</span>
              </label>

              <div
                className="grid grid-cols-[1fr_auto_188px] items-center gap-2"
                title="Automatic local disk writes are available in the native Windows app. In the browser, use Export Bundle, Export JSON, or Export CSV."
              >
                <label className="flex cursor-pointer items-center gap-2.5 whitespace-nowrap text-[#94A3B8]">
                  <input
                    type="checkbox"
                    checked={draft.auto_save_reports}
                    onChange={(e) => updateField('auto_save_reports', e.target.checked)}
                    className="h-3.5 w-3.5 accent-[#10B981]"
                  />
                  <span>Auto-save (Desktop only)</span>
                </label>
                <label htmlFor="settings-autosave-fmt" className="text-[#94A3B8]">
                  Format:
                </label>
                <select
                  id="settings-autosave-fmt"
                  value={draft.auto_save_mode}
                  disabled={!draft.auto_save_reports}
                  onChange={(e) => updateField('auto_save_mode', e.target.value as AutoSaveMode)}
                  className={`${inputBase} w-full`}
                >
                  <option value={AutoSaveMode.PER_TRIGGER}>Per-Trigger (JSON+CSV)</option>
                  <option value={AutoSaveMode.SESSION_BUNDLE}>Session Bundle (JSONL)</option>
                </select>
              </div>

              <div className="grid grid-cols-[1fr_auto_188px] items-center gap-2">
                <label className="flex cursor-pointer items-center gap-2.5 whitespace-nowrap">
                  <input
                    type="checkbox"
                    checked={draft.enable_osd}
                    onChange={(e) => updateField('enable_osd', e.target.checked)}
                    className="h-3.5 w-3.5 accent-[#10B981]"
                  />
                  <span>Enable In-Game OSD Toast</span>
                </label>
                <label htmlFor="settings-osd-pos" className="text-[#94A3B8]">
                  Position:
                </label>
                <select
                  id="settings-osd-pos"
                  value={draft.osd_position}
                  disabled={!draft.enable_osd}
                  onChange={(e) => updateField('osd_position', e.target.value as OsdPosition)}
                  className={`${inputBase} w-full`}
                >
                  <option value={OsdPosition.TOP_RIGHT}>Top-Right</option>
                  <option value={OsdPosition.BOTTOM_RIGHT}>Bottom-Right</option>
                  <option value={OsdPosition.TOP_LEFT}>Top-Left</option>
                  <option value={OsdPosition.BOTTOM_LEFT}>Bottom-Left</option>
                </select>
              </div>

              <div className="grid grid-cols-[1fr_auto_188px] items-center gap-2">
                <span className="pl-6 text-[11px] text-[#94A3B8]">OSD Trigger Filter</span>
                <label htmlFor="settings-osd-severity" className="text-[#94A3B8]">
                  Severity:
                </label>
                <select
                  id="settings-osd-severity"
                  value={draft.min_osd_severity}
                  disabled={!draft.enable_osd}
                  onChange={(e) => updateField('min_osd_severity', e.target.value as ReportSeverity)}
                  className={`${inputBase} w-full`}
                >
                  <option value={ReportSeverity.ALL}>All Severities</option>
                  <option value={ReportSeverity.WARNING}>Noticeable &amp; Severe</option>
                  <option value={ReportSeverity.DANGER}>Severe Only</option>
                </select>
              </div>
            </div>
          </section>

          {/* Card 2: Advanced Engine & Buffer Tuning */}
          <section className="rounded-lg border border-[#283042] bg-[#181D27] p-4">
            <h3 className="text-xs font-semibold text-white">Advanced Engine &amp; Buffer Tuning</h3>
            <div className="mt-3 space-y-3 text-xs text-[#CBD5E1]">
              <div className="grid grid-cols-[130px_1fr] items-center gap-2">
                <label htmlFor="settings-tier">Provider Tier:</label>
                <select
                  id="settings-tier"
                  value={draft.provider_tier}
                  disabled={advDisabled}
                  onChange={(e) => updateField('provider_tier', e.target.value as ProviderTier)}
                  className={inputBase}
                >
                  <option value="minimal">Minimal (Present Only)</option>
                  <option value="standard">Standard (Recommended)</option>
                  <option value="full">Full (Extended Kernel + Memory)</option>
                </select>
              </div>

              <div className="grid grid-cols-[130px_1fr] items-center gap-2">
                <label htmlFor="settings-buffer">Buffer Capacity:</label>
                <select
                  id="settings-buffer"
                  value={draft.buffer_slots}
                  disabled={advDisabled}
                  onChange={(e) => updateField('buffer_slots', Number(e.target.value))}
                  className={inputBase}
                >
                  <option value={65536}>65,536 slots (~4 MB RAM)</option>
                  <option value={262144}>262,144 slots (~16 MB RAM) [Default]</option>
                  <option value={524288}>524,288 slots (~32 MB RAM)</option>
                  <option value={1048576}>1,048,576 slots (~64 MB RAM)</option>
                </select>
              </div>

              <div className="pt-1 text-[11px] font-medium text-[#64748B]">Event Capture Windows</div>

              <div className="grid grid-cols-[130px_84px_1fr] items-center gap-2.5">
                <label htmlFor="settings-pre-win">Pre-Event Window:</label>
                <input
                  id="settings-pre-win"
                  type="number"
                  step="10"
                  min={50}
                  max={1000}
                  disabled={advDisabled}
                  value={draft.window_pre_ms}
                  onChange={(e) => updateField('window_pre_ms', Number(e.target.value))}
                  className={`${inputBase} text-center font-mono`}
                />
                <span className="text-[11px] text-[#94A3B8]">50.0 - 1000.0 ms</span>
              </div>

              <div className="grid grid-cols-[130px_84px_1fr] items-center gap-2.5">
                <label htmlFor="settings-post-win">Post-Event Window:</label>
                <input
                  id="settings-post-win"
                  type="number"
                  step="5"
                  min={0}
                  max={200}
                  disabled={advDisabled}
                  value={draft.window_post_ms}
                  onChange={(e) => updateField('window_post_ms', Number(e.target.value))}
                  className={`${inputBase} text-center font-mono`}
                />
                <span className="text-[11px] text-[#94A3B8]">0.0 - 200.0 ms</span>
              </div>

              <div className="grid grid-cols-[130px_84px_1fr] items-center gap-2.5">
                <label htmlFor="settings-cooldown">Trigger Cooldown:</label>
                <input
                  id="settings-cooldown"
                  type="number"
                  step="100"
                  min={100}
                  max={10000}
                  disabled={advDisabled}
                  value={draft.cooldown_ms}
                  onChange={(e) => updateField('cooldown_ms', Number(e.target.value))}
                  className={`${inputBase} text-center font-mono`}
                />
                <span className="text-[11px] text-[#94A3B8]">100 - 10000 ms</span>
              </div>
            </div>
          </section>

          {/* Card 3: Frame Pacing & Judder Triggers */}
          <section className="rounded-lg border border-[#283042] bg-[#181D27] p-4">
            <h3 className="text-xs font-semibold text-white">Frame Pacing &amp; Judder Triggers</h3>
            <div className="mt-3 space-y-2.5 text-xs text-[#CBD5E1]">
              <div className="grid grid-cols-[126px_1fr] items-center gap-2">
                <label htmlFor="settings-preset">Detection Preset:</label>
                <select
                  id="settings-preset"
                  value={draft.detection_preset}
                  onChange={(e) => handlePresetChange(e.target.value as DetectionPreset)}
                  className={inputBase}
                >
                  <option value={DetectionPreset.BALANCED}>Balanced (General Gaming)</option>
                  <option value={DetectionPreset.COMPETITIVE}>Competitive (High Sensitivity)</option>
                  <option value={DetectionPreset.CONSERVATIVE}>Conservative (Major Stalls Only)</option>
                  <option value={DetectionPreset.FORENSIC}>Forensic (All Events)</option>
                  <option value={DetectionPreset.CUSTOM}>Custom</option>
                </select>
              </div>

              <div className="grid grid-cols-[126px_1fr] items-center gap-2">
                <label htmlFor="settings-trigger-mode">Trigger Mode:</label>
                <select
                  id="settings-trigger-mode"
                  value={draft.frame_trigger_mode}
                  disabled={advDisabled}
                  onChange={(e) =>
                    updateField('frame_trigger_mode', e.target.value as FrameTriggerMode)
                  }
                  className={inputBase}
                >
                  <option value={FrameTriggerMode.HYBRID}>Hybrid (Relative + Judder) [Default]</option>
                  <option value={FrameTriggerMode.DYNAMIC}>Dynamic (Relative Spikes Only)</option>
                  <option value={FrameTriggerMode.STATIC}>Static (Fixed Threshold Only)</option>
                </select>
              </div>

              <div className="grid grid-cols-[126px_1fr] items-center gap-2">
                <label htmlFor="settings-profile">Sensitivity Profile:</label>
                <select
                  id="settings-profile"
                  value={draft.pacing_profile}
                  disabled={advDisabled}
                  onChange={(e) =>
                    updateThresholdField('pacing_profile', e.target.value as PacingProfile)
                  }
                  className={inputBase}
                >
                  <option value={PacingProfile.AUTO_ADAPTIVE}>Auto-Adaptive (Dynamic Baseline)</option>
                  <option value={PacingProfile.HIGH_REFRESH}>High-Refresh (Tighter Floors)</option>
                  <option value={PacingProfile.CONSERVATIVE}>Conservative</option>
                </select>
              </div>

              <div className="grid grid-cols-[126px_72px_1fr] items-center gap-2">
                <label htmlFor="settings-fps-floor">Target FPS Floor:</label>
                <input
                  id="settings-fps-floor"
                  type="text"
                  placeholder="Auto"
                  disabled={advDisabled}
                  value={draft.target_fps_floor ?? ''}
                  onChange={(e) => {
                    const v = e.target.value.trim();
                    if (v === '') {
                      updateField('target_fps_floor', null);
                    } else {
                      const parsed = Number(v);
                      updateField('target_fps_floor', Number.isFinite(parsed) ? parsed : null);
                    }
                  }}
                  className={`${inputBase} text-center font-mono`}
                />
                <span className="text-[11px] text-[#94A3B8]">
                  Auto (Primary display: {displayHz} Hz)
                </span>
              </div>

              <div className="flex flex-wrap items-center gap-1.5">
                <label htmlFor="settings-spike-mult" className="w-[116px] shrink-0">
                  Spike Multiplier:
                </label>
                <input
                  id="settings-spike-mult"
                  type="number"
                  step="0.1"
                  min={1.2}
                  max={10}
                  disabled={advDisabled}
                  value={draft.spike_multiplier}
                  onChange={(e) => updateThresholdField('spike_multiplier', Number(e.target.value))}
                  className={`${inputBase} w-14 text-center font-mono`}
                />
                <span className="text-[11px] whitespace-nowrap text-[#94A3B8]">1.2-10x</span>

                <label htmlFor="settings-min-delta" className="ml-2 whitespace-nowrap">
                  Min Delta:
                </label>
                <input
                  id="settings-min-delta"
                  type="number"
                  step="0.5"
                  min={1}
                  max={50}
                  disabled={advDisabled}
                  value={draft.min_spike_delta_ms}
                  onChange={(e) =>
                    updateThresholdField('min_spike_delta_ms', Number(e.target.value))
                  }
                  className={`${inputBase} w-14 text-center font-mono`}
                />
                <span className="text-[11px] whitespace-nowrap text-[#94A3B8]">1-50ms</span>
              </div>

              <div className="flex flex-wrap items-center gap-3 pt-1">
                <label className="flex cursor-pointer items-center gap-2">
                  <input
                    type="checkbox"
                    checked={draft.enable_judder_detection}
                    disabled={advDisabled}
                    onChange={(e) => updateField('enable_judder_detection', e.target.checked)}
                    className="h-3.5 w-3.5 accent-[#10B981]"
                  />
                  <span>Enable Judder Detection</span>
                </label>
                <label htmlFor="settings-judder-alts" className="ml-auto">
                  Min Alternations:
                </label>
                <input
                  id="settings-judder-alts"
                  type="number"
                  min={1}
                  max={50}
                  disabled={advDisabled || !draft.enable_judder_detection}
                  value={draft.judder_min_alternations}
                  onChange={(e) =>
                    updateThresholdField('judder_min_alternations', Number(e.target.value))
                  }
                  className={`${inputBase} w-16 text-center font-mono`}
                />
                <span className="text-[11px] text-[#94A3B8]">1-50</span>
              </div>

              <label className="flex cursor-pointer items-center gap-2.5 pt-0.5">
                <input
                  type="checkbox"
                  checked={draft.enable_transition_salience}
                  onChange={(e) => updateField('enable_transition_salience', e.target.checked)}
                  className="h-3.5 w-3.5 accent-[#10B981]"
                />
                <span>Suppress Loading / Transition Stutters (OSD &amp; Benchmark)</span>
              </label>
            </div>
          </section>

          {/* Card 4: Kernel & System Anomaly Thresholds */}
          <section className="rounded-lg border border-[#283042] bg-[#181D27] p-4">
            <h3 className="text-xs font-semibold text-white">Kernel &amp; System Anomaly Thresholds</h3>
            <div className="mt-3 grid grid-cols-1 gap-4 text-xs text-[#CBD5E1] sm:grid-cols-2">
              <div className="space-y-2.5">
                <div className="text-[11px] font-medium text-[#64748B]">CPU &amp; GPU Pipeline</div>
                <div className="grid grid-cols-[1fr_68px_22px] items-center gap-1.5">
                  <label htmlFor="thresh-dpc" className="whitespace-nowrap">Driver DPC Spike:</label>
                  <input
                    id="thresh-dpc"
                    type="number"
                    disabled={advDisabled}
                    value={draft.dpc_threshold_us}
                    onChange={(e) => updateField('dpc_threshold_us', Number(e.target.value))}
                    className={`${inputBase} px-1.5 text-center font-mono`}
                  />
                  <span className="text-[11px] text-[#94A3B8]">us</span>
                </div>
                <div className="grid grid-cols-[1fr_68px_22px] items-center gap-1.5">
                  <label htmlFor="thresh-isr" className="whitespace-nowrap">Driver ISR Spike:</label>
                  <input
                    id="thresh-isr"
                    type="number"
                    disabled={advDisabled}
                    value={draft.isr_threshold_us}
                    onChange={(e) => updateField('isr_threshold_us', Number(e.target.value))}
                    className={`${inputBase} px-1.5 text-center font-mono`}
                  />
                  <span className="text-[11px] text-[#94A3B8]">us</span>
                </div>
                <div className="grid grid-cols-[1fr_68px_22px] items-center gap-1.5">
                  <label htmlFor="thresh-cswitch" className="whitespace-nowrap">CSwitch Preempt:</label>
                  <input
                    id="thresh-cswitch"
                    type="number"
                    disabled={advDisabled}
                    value={draft.cswitch_preempt_ms}
                    onChange={(e) => updateField('cswitch_preempt_ms', Number(e.target.value))}
                    className={`${inputBase} px-1.5 text-center font-mono`}
                  />
                  <span className="text-[11px] text-[#94A3B8]">ms</span>
                </div>
                <div className="grid grid-cols-[1fr_68px_22px] items-center gap-1.5">
                  <label htmlFor="thresh-smi" className="whitespace-nowrap">Hardware SMI Gap:</label>
                  <input
                    id="thresh-smi"
                    type="number"
                    step="0.1"
                    disabled={advDisabled}
                    value={draft.smi_severity_threshold_ms}
                    onChange={(e) =>
                      updateField('smi_severity_threshold_ms', Number(e.target.value))
                    }
                    className={`${inputBase} px-1.5 text-center font-mono`}
                  />
                  <span className="text-[11px] text-[#94A3B8]">ms</span>
                </div>
                <div className="grid grid-cols-[1fr_68px_22px] items-center gap-1.5">
                  <label htmlFor="thresh-pso" className="whitespace-nowrap">D3D12 PSO Compile:</label>
                  <input
                    id="thresh-pso"
                    type="number"
                    disabled={advDisabled}
                    value={draft.d3d12_pso_threshold_ms}
                    onChange={(e) => updateField('d3d12_pso_threshold_ms', Number(e.target.value))}
                    className={`${inputBase} px-1.5 text-center font-mono`}
                  />
                  <span className="text-[11px] text-[#94A3B8]">ms</span>
                </div>
              </div>

              <div className="space-y-2.5">
                <div className="text-[11px] font-medium text-[#64748B]">Memory &amp; Storage</div>
                <div className="grid grid-cols-[1fr_68px_22px] items-center gap-1.5">
                  <label htmlFor="thresh-disk" className="whitespace-nowrap">Disk Latency Stall:</label>
                  <input
                    id="thresh-disk"
                    type="number"
                    disabled={advDisabled}
                    value={draft.disk_threshold_ms}
                    onChange={(e) => updateField('disk_threshold_ms', Number(e.target.value))}
                    className={`${inputBase} px-1.5 text-center font-mono`}
                  />
                  <span className="text-[11px] text-[#94A3B8]">ms</span>
                </div>
                <div className="grid grid-cols-[1fr_68px_22px] items-center gap-1.5">
                  <label htmlFor="thresh-valloc" className="whitespace-nowrap">VirtualAlloc Stall:</label>
                  <input
                    id="thresh-valloc"
                    type="number"
                    disabled={advDisabled}
                    value={draft.mem_alloc_threshold_mb}
                    onChange={(e) => updateField('mem_alloc_threshold_mb', Number(e.target.value))}
                    className={`${inputBase} px-1.5 text-center font-mono`}
                  />
                  <span className="text-[11px] text-[#94A3B8]">MB</span>
                </div>
                <div className="grid grid-cols-[1fr_68px_22px] items-center gap-1.5">
                  <label htmlFor="thresh-trim" className="whitespace-nowrap">WorkingSet Trim:</label>
                  <input
                    id="thresh-trim"
                    type="number"
                    disabled={advDisabled}
                    value={draft.mem_trim_threshold_mb}
                    onChange={(e) => updateField('mem_trim_threshold_mb', Number(e.target.value))}
                    className={`${inputBase} px-1.5 text-center font-mono`}
                  />
                  <span className="text-[11px] text-[#94A3B8]">MB</span>
                </div>
                <div className="grid grid-cols-[1fr_68px_22px] items-center gap-1.5">
                  <label htmlFor="thresh-mdl" className="whitespace-nowrap">Physical MDL Stall:</label>
                  <input
                    id="thresh-mdl"
                    type="number"
                    disabled={advDisabled}
                    value={draft.mem_physical_latency_us}
                    onChange={(e) =>
                      updateField('mem_physical_latency_us', Number(e.target.value))
                    }
                    className={`${inputBase} px-1.5 text-center font-mono`}
                  />
                  <span className="text-[11px] text-[#94A3B8]">us</span>
                </div>
                <div className="grid grid-cols-[1fr_68px_22px] items-center gap-1.5">
                  <label htmlFor="thresh-vram" className="whitespace-nowrap">VRAM Demoted Limit:</label>
                  <input
                    id="thresh-vram"
                    type="number"
                    disabled={advDisabled}
                    value={draft.vram_demoted_threshold_mb}
                    onChange={(e) =>
                      updateField('vram_demoted_threshold_mb', Number(e.target.value))
                    }
                    className={`${inputBase} px-1.5 text-center font-mono`}
                  />
                  <span className="text-[11px] text-[#94A3B8]">MB</span>
                </div>
              </div>
            </div>
          </section>
        </div>

        {/* Footer */}
        <div className="flex flex-wrap items-center justify-between gap-3 border-t border-[#262D3C] bg-[#161A22] px-4 py-3">
          <div className="flex flex-wrap items-center gap-4">
            <button
              type="button"
              onClick={handleResetDefaults}
              className="rounded-md border border-[#303A4E] bg-[#1C212C] px-4 py-2 text-xs font-semibold text-[#F1F5F9] transition hover:bg-[#262D3D]"
            >
              Reset Defaults
            </button>
            <label className="flex cursor-pointer items-center gap-2 text-xs text-[#CBD5E1]">
              <input
                type="checkbox"
                checked={draft.advanced_unlocked}
                onChange={(e) => updateField('advanced_unlocked', e.target.checked)}
                className="h-3.5 w-3.5 accent-[#10B981]"
              />
              <span>Unlock Advanced Settings</span>
            </label>
          </div>
          <div className="flex items-center gap-2.5">
            <button
              type="button"
              onClick={onClose}
              className="rounded-md border border-[#303A4E] bg-[#1C212C] px-5 py-2 text-xs font-semibold text-[#F1F5F9] transition hover:bg-[#262D3D]"
            >
              Cancel
            </button>
            <button
              type="button"
              onClick={handleSave}
              className="rounded-md bg-[#10B981] px-5 py-2 text-xs font-semibold text-[#062217] transition hover:bg-[#14C98E]"
            >
              Save &amp; Apply
            </button>
          </div>
        </div>
      </div>
    </div>
  );
};
