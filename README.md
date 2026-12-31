# Stuttometer

Real-time micro-stutter, frame pacing, and audio-glitch diagnosis for Windows games and media apps via Event Tracing for Windows (ETW).

[![Download Latest Release](https://img.shields.io/github/v/release/xdr0p/stuttometer?label=Release&style=for-the-badge&color=2ea44f)](https://github.com/xdr0p/stuttometer/releases/latest)
[![CI](https://img.shields.io/github/actions/workflow/status/xdr0p/stuttometer/ci.yml?branch=main&style=for-the-badge&label=Build)](https://github.com/xdr0p/stuttometer/actions/workflows/ci.yml)
[![Downloads](https://img.shields.io/github/downloads/xdr0p/stuttometer/total?style=for-the-badge&label=Downloads&color=blue)](https://github.com/xdr0p/stuttometer/releases)
[![Support on Ko-fi](https://img.shields.io/badge/Ko--fi-Support-FF5E5B?style=for-the-badge&logo=ko-fi&logoColor=white)](https://ko-fi.com/xdrop)

![Stuttometer Main Dashboard](assets/main_dashboard.png)

The standard way to diagnose a game stutter is to record a full system trace using WPR (`xperf`) and dig through multi-gigabyte `.etl` files after the fact, which only works if you happened to be recording when the stutter occurred. Stuttometer does the opposite: it traces continuously into a rolling in-memory flight recorder (~23–24 MB core CLI / ~48–50 MB full active GUI), and when it detects a frame spike, cadence judder, compositor glitch, or audio dropout, it freezes that capture window, correlates the surrounding events across kernel, GPU, disk, memory, and audio subsystems, and writes a structured JSON diagnosis.

Leave it running in the background; when a stutter happens, the evidence is already captured.

> **Note:** Stuttometer is a diagnostic and troubleshooting tool with built-in session benchmarking. Not a full in-game overlay; an optional non-activating diagnostic OSD toast is available.

> [!IMPORTANT]
> **Why does Stuttometer ask for Administrator privileges?**
> Windows requires Administrator access to open a kernel-level ETW session (to observe driver DPC/ISR spikes, disk I/O, thread context switches, and GPU flips).
> **What Stuttometer does NOT do:** no DLL injection, no reading game memory, no anti-cheat hooks, and **zero background network telemetry**. Everything stays on your PC unless you manually export and share a file.

---

## Quick Start

### Option A: Pre-built Release (No compiling required)
1. Download the latest `.zip` from [**Releases**](https://github.com/xdr0p/stuttometer/releases/latest).
2. Extract the folder and run **`stuttometer_gui.exe`** (Windows SmartScreen may warn on unsigned binaries; click *More info → Run anyway* if prompted, or build from source below).

### Option B: Build from Source

```powershell
# 1. Build Release binaries
cmake -S . -B build
cmake --build build --config Release

# 2. Run non-destructive environment & ETW provider diagnostics
.\build\Release\stuttometer.exe --self-check

# 3. Launch the desktop GUI (requests elevation via UAC manifest)
.\build\Release\stuttometer_gui.exe

# Or start headless CLI capture (requires elevated terminal)
.\build\Release\stuttometer.exe --output stutto_report.json
```

---

## How It Works

- **Portable & On-Demand Architecture:** Stuttometer requires zero installation and installs zero permanent background services or custom kernel drivers. Extract, run only while diagnosing a stutter, and close it when finished.
- **Hardware QPC Telemetry Accuracy:** Zero DLL injection, zero API wrapping, and zero polling. Every event is source-stamped at the Windows kernel/provider boundary using hardware Query Performance Counter (QPC) timestamps, making timing measurements immune to consumer-thread OS scheduler jitter.
- **Zero-Allocation Flight Recorder:** Events stream into a pre-allocated lock-free ring buffer (262,144 slots × 64 bytes, one seqlock per slot). No heap allocations on the ETW hot path (`FlightRecorder::push`, `FilteredEventRing`, `SessionBenchmark::ingest_frame`). Report correlation and export occur off the hot path and may allocate.
- **Pre-Warmed Persistent ETW Sessions (v0.17.0):** The GUI optionally pre-warms idle User and dynamic Kernel System Logger ETW sessions at launch (0 providers enabled while idle, ~2-4 MiB pool, 0% CPU; configurable via **Pre-warm ETW Sessions** in Settings). This allows unlimited Start/Stop/`Ctrl+F11` capture cycles without re-creating kernel loggers mid-game (essential for EA AntiCheat / Javelin titles when Stuttometer is launched before the game). Sessions are cleanly torn down on exit, `WM_CLOSE`, and `WM_ENDSESSION`.
- **Active ETW Flushing:** A dedicated worker thread flushes the user-mode ETW session (`ControlTraceW` with `EVENT_TRACE_CONTROL_FLUSH`) every 100 ms (internally configurable via `EtwSessionConfig::flush_interval_ms`; not exposed through CLI or GUI) so presentation events reach the flight recorder with minimal delivery latency, while the kernel session batches passively (1 s `FlushTimer`) and is flushed on demand when a trigger fires. Periodic clock resynchronization bounds the age of the last UTC↔QPC snapshot to ≤ 3 seconds + flush interval (default: ~3.1 seconds), ensuring tear-free alignment between wall-clock timestamps and hardware query performance counters.
- **Dynamic Display Refresh & VBlank Cadence:** Automatically queries the active monitor's physical refresh rate (Hz) and vblank interval (ms) via Win32 display APIs for the target game window, dynamically scaling Present stutter thresholds, DWM compositor glitch evaluations, and hardware SMI stall limits to the hardware cadence (e.g. 4.17 ms at 240 Hz, 6.94 ms at 144 Hz, 16.67 ms at 60 Hz).
- **Hybrid Trigger Engine:** Tracks a zero-allocation rolling-mean frametime baseline with outlier quarantine and dynamic cadence adaptation to catch relative spikes (`--spike-multiplier`) and detects cadence variance ("judder"), the micro-stutters that never cross a fixed millisecond threshold. Static and dynamic trigger modes are also supported.
- **Three-Tier Presentation Timing:**
  - `Microsoft-Windows-DxgKrnl` (`MMIOFlip` / `FlipEvent`): hardware flip completion events (DirectX 12, Vulkan, DirectX 11).
  - `Microsoft-Windows-DXGI`: CPU-side Present submission latency to isolate API bottlenecks from GPU delivery stalls.
  - `Microsoft-Windows-Dwm-Core`: desktop compositor `SCHEDULE_GLITCH` (Task 17, Event ID 24) events with strict keyword/Event ID filtering and manifest validation. Rapid successive glitches within 50 ms use peak-retaining deduplication (`DWM_GLITCH_DEDUPLICATED` records go to NDJSON only).
- **Audio Underrun Detection:** Subscribes to `Microsoft-Windows-Audio/GlitchDetection` (Channel 20, Task 123, keyword `0x0400000000000000`, Level 5) with TDH manifest validation and Event ID filtering (`26-49`), producing zero background event overhead during clean playback. Triggers on hardware/KS render glitches (`36, 37, 38, 44, 48, 49`) and target-process render overreads (`31, 32`); logs remaining GlitchDetection events (including capture/mic and closing marker `41`) to `--dump-events` NDJSON only. Active on `standard` and `full` provider tiers (disabled on `minimal`, or via `--no-audio` / GUI Settings).

---

## Root-Cause Correlation

When a trigger fires, Stuttometer saves a window around the stutter (e.g. 250 ms pre-trigger + 30 ms post-trigger) and correlates the events across multiple subsystems:

| Subsystem Signal | What It Detects / Correlates |
| :--- | :--- |
| **ISR / DPC Spikes** | Long-running interrupt routines and offending drivers (`amdkmdag.sys`, `nvlddmkm.sys`, `ndis.sys`, `storport.sys`, etc.) |
| **D3D12 Pipeline State Creation** | Synchronous runtime shader compilation stalls (`D3D12CreatePipelineState`) |
| **GPU VRAM Paging & Demotion** | VidMm budget overcommit, memory thrashing, and resource demotions |
| **Synchronous Memory Stalls** | Slow `VirtualAlloc` commits, MDL physical allocations, and aggressive working set trims |
| **Synchronous Disk I/O** | File reads/writes blocking execution beyond latency thresholds |
| **Context Switch Preemption** | Thread descheduling and CPU starvation during active frame delivery |
| **Hardware / SMI Stalls** | Firmware execution pauses (System Management Interrupts) where CPU execution was suspended |

Every trigger report produces a structured JSON output with ranked probable causes, confidence scores (0.0 to 1.0), and a supporting evidence timeline.

---

## Memory Footprint & Resource Impact

Stuttometer is engineered for continuous background monitoring during active gameplay. All telemetry structures are pre-allocated at startup so that **zero runtime heap allocations** occur on the ETW hot path, ensuring the diagnostic tool never induces garbage collection pauses, working set paging, or frametime spikes itself during tracing.

### Real-World Working Set (Task Manager)

| Operating Mode | Working Set (RAM) | CPU Overhead | Use Case / Architecture |
| :--- | ---:| ---:| :--- |
| **Desktop GUI (`stuttometer_gui.exe`)** | **~48–50 MB** | 0.0% – 0.3% | Full interactive dashboard, stutter inspector, session benchmark, & OSD toast |
| **CLI Diagnostic (`stuttometer.exe`)** | **~23–24 MB** | < 0.1% | Headless diagnostic flight recorder and in-flight tracking tables (zero GUI overhead) |

*(Note: Prior to starting an active capture session, the standalone GUI idle footprint is ~20 MB).*

### Internal Telemetry Allocation Breakdown

<details>
<summary>View internal memory allocation breakdown</summary>

| Telemetry Subsystem | Resident Allocation | Implementation Architecture |
| :--- | ---:| :--- |
| **Diagnostic Flight Recorder** | 16 MiB | 262,144 slots × 64 bytes (`Slot` cache-line aligned seqlocks; 16,777,216 bytes) |
| **Session Benchmark Pacing Buffer** | 16 MiB | 262,144 slots × 64 bytes (`FrameSlot` cache-line aligned seqlocks; 16,777,216 bytes) |
| **In-Flight Tracking Tables** | ~4 MB | 3 pre-allocated lock-free open-addressing hash tables + 9 single-threaded 8-way LRU set-associative caches |
| **ETW Consumer Buffers & Win32 GUI** | ~8–10 MB | Kernel-mapped consumer pages (capped at 8 MB per session: 128 KB × 64 buffers, not all committed up front), GDI objects, and control state |
| **Total Baseline Active Working Set** | **~48–50 MB** | Pre-allocated hot-path baseline; active GUI sessions dynamically retain up to 500 `DiagnosticReport` entries and up to 8 raw event windows (capped at 16 MiB total) as triggers accumulate |

Buffer capacity can be adjusted with `--buffer-slots` (65,536 to 1,048,576). Task 68 (`Id=105/106`) is `Profiler`, not `Present`, and was removed (`EventCategory::DXGKRNL_PRESENT` remains reserved for enum stability) to keep ring-buffer retention focused on `DXGI` and correlation events.

</details>

---

## Building

### Prerequisites
- Windows 10 or Windows 11 (x64)
- Visual Studio 2022 (MSVC C++20) with C++ Desktop workload
- CMake 3.25+

```powershell
# Configure CMake
cmake -S . -B build

# Build Release binaries
cmake --build build --config Release

# (Optional) Run unit test suite
ctest --test-dir build -C Release --output-on-failure
```

The build produces two executables:
- `build\Release\stuttometer_gui.exe` (Standalone Win32 GUI dashboard)
- `build\Release\stuttometer.exe` (Command-line diagnostic utility)

---

## Desktop GUI (`stuttometer_gui.exe`)

Stuttometer includes a standalone native Win32 GUI built on Common Controls v6 with zero external runtime dependencies.

- **Stutter Inspector:** Live report feed with ranked root-cause diagnoses, confidence percentages, and evidence timelines.
- **Visual Stutter Card:** Export high-resolution diagnostic cards (PNG) or copy directly to clipboard (`CF_DIB` format) for seamless `Ctrl+V` pasting into Discord, Slack, Reddit, GitHub issues, and community forums.

  ![Stuttometer Visual Stutter Card](assets/dummy_card_game_engine.png)

- **In-Game OSD Toast:** Non-intrusive on-screen notification (`WS_EX_TOPMOST | WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW | WS_EX_TRANSPARENT`) displaying stall duration, attribution tag, culprit driver/module, and diagnosis summary when a stutter occurs, without stealing game focus or input. *(Note: In-game notifications may be suppressed by some games running in exclusive fullscreen mode; borderless-windowed mode is recommended for guaranteed visibility).*

  ![Stuttometer In-Game OSD Toast](assets/osd_toast_ingame.png)
- **Process Picker:** Discovers running graphical games and applications via `EnumWindows`.
- **Global Hotkey (`Ctrl+F11`):** Toggles background trace capture on and off on demand during active gameplay without Alt-Tabbing out of the game.
- **Runtime Localization (EN / RU / ZH-CN):** Switch interface language live from Settings across English, Russian, and Simplified Chinese with automatic CJK font fallback (`Microsoft YaHei UI`) across the main dashboard, stutter list, inspector, Settings, Session Summary, OSD toast, and exported PNG cards.
- **Stutter Event List & Diagnostic Inspector:** Chronological list of detected stutters with severity, duration, trigger reason, and top hypothesis; the inspector shows full evidence timeline and engine diagnostics.
- **Export & Privacy:** One-click JSON session bundle export (`Export JSON`) and clipboard copying. When `--redact` (or **Redact** in Settings) is enabled, file paths and Windows usernames are scrubbed and numeric PIDs/TIDs are deterministically remapped (`1, 2, 3...`) for offline replayability, while driver module names (`nvlddmkm.sys`, etc.), game executable names, and kernel addresses are preserved. Unquoted path redaction operates conservatively: it scans without an arbitrary length bound until a delimiter (`\n`, `\r`, `\t`, `"`, `'`, `` ` ``, `,`, `;`, `]`, `}`, `>`, `<`) or end of string; trailing unquoted prose without an intervening delimiter is conservatively over-redacted into `[PATH_REDACTED]`; and exotic pathnames containing unquoted commas or brackets should be enclosed in quotes.

```powershell
.\build\Release\stuttometer_gui.exe
```

### Session Benchmark Mode

Click **Session Summary** in the top header to inspect real-time, session-wide frame pacing metrics and cumulative root-cause attribution:

![Stuttometer Session Benchmark Summary](assets/session_summary.png)

- **Continuous Lock-Free Ingestion:** Ingests every delivered frame (DXGI Present and Kernel Flip with canonical warm-up fallback) into a dedicated 262,144-slot seqlock ring buffer with zero runtime allocations.
- **Pacing Metrics:** Computes mathematically rigorous Average FPS, 1% Low FPS, 0.1% Low FPS, and cumulative Net Stall Time. *(Note: 1% Low requires ≥ 100 valid frames and 0.1% Low requires ≥ 1,000 valid frames; otherwise displayed as N/A).*
- **Cumulative Root-Cause Attribution:** Ranks cumulative stall time across diagnostic subsystems (DPC/ISR, Shader Compilation, VRAM Paging, Context Switches, etc.) and isolates offending driver modules (`dxgkrnl.sys`, `nvlddmkm.sys`, etc.). *(Note: Session-wide attribution stats require at least one correlated trigger report).*
- **Pause & Loading Screen Filtering:** Frames $\ge 2\text{s}$ (alt-tabs, level loads) are automatically ignored so benchmarks reflect genuine active gameplay.
- **Export & Share:** One-click Markdown summary copying and structured JSON export.

### Settings & Configuration

Fine-tune interface language and scale, capture hotkey, pre-warmed ETW sessions, buffer capacity, pre/post capture windows, detection presets, trigger modes (hybrid/dynamic/static) with separate judder detection and loading/transition suppression toggles, audio glitch detection, and per-subsystem anomaly thresholds directly from the UI:

![Stuttometer Settings Dialog](assets/settings_dialog.png)

---

## CLI Usage

Live capture requires an elevated terminal (`Run as Administrator`):

```powershell
# Basic capture with default hybrid triggering:
.\build\Release\stuttometer.exe --output stutto_report.json

# Target a specific game executable:
.\build\Release\stuttometer.exe --target-process Game.exe --output-dir reports

# Target a specific Process ID:
.\build\Release\stuttometer.exe --target-pid 12345 --output-dir reports
```

### CLI Options

```text
Capture Window:
  --window-ms FLOAT               Pre-trigger window duration in ms (default: 250) [50 - 1000]
  --post-trigger-ms FLOAT         Post-trigger capture duration in ms (default: 30) [0 - 200]
  --cooldown-ms FLOAT             Minimum cooldown between reports in ms (default: 1000) [100 - 10000]
  --buffer-slots INT              Ring buffer capacity in slots (default: 262144) [65536 - 1048576]

Detection:
  -p, --preset TEXT               Detection preset: balanced, competitive, conservative, forensic, custom (default: balanced)
  --min-report-severity TEXT      Minimum severity to trigger a correlated report: all, warning, danger (preset-dependent, balanced: warning)
  --osd-min-severity TEXT         Minimum severity for in-game OSD toast: all, warning, danger (default: danger)
  --judder-min-alternations INT   Minimum alternations to trigger judder episode (preset-dependent, balanced: 5) [1 - 50]
  --trigger-mode TEXT             Frame trigger mode: hybrid, dynamic, static (default: hybrid)
  --pacing-profile TEXT           Pacing sensitivity profile: auto, high-refresh, conservative (default: auto)
  --high-refresh                  Alias for --pacing-profile high-refresh
  --present-threshold-ms FLOAT    DXGI Present stutter threshold in ms (default: auto-detected vblank, e.g. 16.67 at 60Hz) [2 - 200]
  --spike-multiplier FLOAT        Relative stutter spike multiplier (default: 2.0) [1.2 - 10]
  --min-spike-delta-ms FLOAT      Minimum absolute spike delta in ms (default: 4.0) [1 - 50]
  --judder-detection, --no-judder Enable/disable cadence judder detection (default: enabled)
  --judder-swing-ratio FLOAT      Judder cadence swing threshold ratio (preset-dependent, balanced: 0.50) [0.1 - 1]
  --transition-salience, --no-transition-salience
                                  Suppress loading-screen & state-transition stutters from OSD and benchmark totals (default: disabled)
  --audio-trigger, --no-audio     Enable/disable audio glitch trigger (default: enabled)

Thresholds:
  --dpc-threshold-us INT          DPC anomaly threshold in microseconds (default: 1000) [100 - 50000]
  --isr-threshold-us INT          ISR anomaly threshold in microseconds (default: 500) [50 - 50000]
  --disk-threshold-ms INT         Disk latency anomaly threshold in ms (default: 20) [1 - 1000]
  --cswitch-threshold-ms INT      Context switch preemption threshold in ms (default: 5) [1 - 500]
  --smi-threshold-ms FLOAT        Hardware SMI stall threshold in ms (default: 33.3) [10 - 100]
  --d3d12-pso-threshold-ms INT    D3D12 PSO compilation threshold in ms (default: 5) [1 - 500]
  --vram-threshold-mb INT         GPU VRAM demotion anomaly threshold in MB (default: 8) [1 - 1024]
  --mem-alloc-threshold-mb INT    VirtualAlloc commit stall threshold in MB (default: 16) [1 - 1024]
  --mem-trim-threshold-mb INT     Working set out-swap trim threshold in MB (default: 4) [1 - 1024]
  --mem-physical-latency-us INT   Physical memory allocation latency in microseconds (default: 1000) [50 - 50000]

Targeting:
  --target-pid INT                Target Process ID to monitor (default: 0 = monitor all; mutually exclusive with -t)
  -t, --target-process TEXT       Target process name substring (e.g. Game.exe; attaches to first matching instance; mutually exclusive with --target-pid)

Output:
  -o, --output PATH               Output file path for JSON reports (overwritten on each trigger if max-reports != 1; use --output-dir to save all reports)
  --output-dir PATH               Directory to save trigger reports (per_trigger: paired JSON+CSV capped to 100; session_bundle: JSONL capped to 20)
  --session-file PATH             Append incremental JSONL session bundle to an explicit file path (header + per-trigger reports + summary)
  --auto-save-mode TEXT           Auto-save mode when --output-dir is set: per_trigger, session_bundle (default: per_trigger)
  --max-reports INT               Maximum number of reports before exiting (default: 0 = continuous)
  --dump-events PATH              Stream real-time ETW events to NDJSON file (or - for stdout; can be combined with --output-dir)
  --dump-max-mb INT               Maximum size per NDJSON file before rotation in MB (default: 100) [10 - 1024]
  --dump-max-files INT            Maximum number of rotated NDJSON files to retain (default: 3) [1 - 10]
  --export-csv PATH               Export frame pacing timeline to CSV (overwritten on each trigger; use --output-dir for per-trigger files)

General:
  -c, --config PATH               Load settings from a JSON config file (CLI options override file values)
  --tier TEXT                     Provider tier: minimal, standard, full (default: standard)
  -r, --redact                    Scrub file paths & usernames and remap numeric PIDs/TIDs in JSON (preserves game/driver names; console/cards also mask process/driver names)
  --redact-addresses              Zero kernel routine addresses (routine_address and DPC/ISR raw_window payloads) in JSON output
  -v, --verbose                   Print detailed event stream metrics to console (mutually exclusive with -q)
  -q, --quiet                     Suppress stdout startup banners and progress notices (errors still print to stderr; mutually exclusive with -v)
  -V, --version                   Print version information and exit
  --dump-effective-config         Print the resolved configuration after applying CLI args and --config, then exit
  --self-check                    Run non-destructive environment diagnostics & ETW provider checks, then exit
```

### Configuration File (`--config`)

Settings can be loaded from a JSON configuration file using `-c, --config <path>`:

```powershell
.\build\Release\stuttometer.exe -c settings.json --output-dir reports
```

- **Precedence:** CLI command-line arguments strictly override values defined in the configuration file, which in turn override default settings (`CLI > file > defaults`).
- **GUI Schema Compatibility:** Directly loads `settings.json` files generated by the Stuttometer GUI.
- **Demotion on Divergence:** If a named preset (e.g., `balanced`) is specified in the file but thresholds diverge from preset definitions, the preset is demoted to `custom`.

### Real-Time Event Streaming (NDJSON)

Stuttometer supports real-time event streaming via `--dump-events <path|- >`:
- **Stdout Streaming (`--dump-events -`):** Emits newline-delimited JSON (NDJSON) to standard output. When active, all non-event diagnostic logging is redirected to `stderr`, and stdout is set to binary mode. Can be combined with `--output-dir <dir>` to capture per-trigger reports to disk while streaming raw events.
- **Categorized Event Stream:** The stream captures all actionable stall categories (DXGI presents, DxgKrnl MMIOFlip/flip events, audio glitches, DPC/ISR spikes, Disk I/O, context switches, DWM glitches, page faults, CPU throttling, antimalware scans, D3D12 PSO compilation, VRAM paging, and kernel memory allocations). High-frequency non-stall API trace events (such as per-draw D3D12 calls) are filtered to ensure high signal-to-noise ratio and zero consumer ring buffer saturation.
- **Filtered Trigger Diagnostics (`cat: "TRIGGER_FILTERED"`):** Sub-threshold triggers (below `--min-report-severity` or dropped by vblank floors) are recorded into a dedicated lock-free MPSC ring and streamed as category 20 (`TRIGGER_FILTERED`), enabling empirical tuning and calibration without state-machine report noise.
- **NDJSON Schema (v3):**
  ```json
  {"v":3,"type":"meta","time_domain":"qpc","qpc_freq":10000000,"sync_utc":133000000000000000,"sync_qpc":500000000}
  {"v":3,"ts_qpc":123456789,"cat":"DXGI","id":43,"op":2,"pid":4568,"tid":8912,"cpu":2,"dur_us":16670,"aux":0,"flags":0,"p":4294967297}
  {"v":3,"ts_qpc":123456890,"cat":"TRIGGER_FILTERED","id":4,"op":0,"pid":4568,"tid":8912,"cpu":2,"dur_us":350000,"aux":0,"flags":6,"p":0}
  ```
  - `type: "meta"` lines emit `qpc_freq`, `sync_utc`, and `sync_qpc` at stream start, on every file rotation, and on periodic (~3 s) clock resyncs so offline replay can normalize mixed time domains.
  - `p` carries the raw 64-bit `EtwEventRecord::payload` (`payload_u64`) for lossless replay of `dxgi_present`, `cswitch`, `audio`, and kernel fields.
  - `dur_us` is `0` for instant/start events; for `TRIGGER_FILTERED`, it contains the trigger stall duration (or full cadence judder episode duration) in microseconds.
  - Disk Init events carry `"aux": 0` rather than leaking kernel virtual addresses (KVA), while completed I/O byte counts remain in `aux` on Stop events.
  - For `TRIGGER_FILTERED` (cat 20):
    - `id`: raw `TriggerReason` enum integer (0: NONE, 1: STATIC_THRESHOLD, 2: RELATIVE_SPIKE, 3: STATISTICAL_OUTLIER, 4: CADENCE_JUDDER, 5: AUDIO_BUFFER_UNDERRUN, 6: DWM_COMPOSITOR_GLITCH).
    - `flags`: raw `TriggerSource` enum integer (0: NONE, 1: DXGI_PRESENT_STUTTER, 2: AUDIO_GLITCH, 3: MANUAL, 4: KERNEL_FRAME_STALL, 5: DWM_GLITCH, 6: FRAME_PACING_JUDDER).
    - `aux`: encoded integer containing `severity | (filter_kind << 4)`:
      - Bits 0..3: `MetricSeverity` (0 = NORMAL, 1 = WARNING, 2 = DANGER).
      - Bits 4..7: `FilterKind` (0 = SEVERITY_GATE, 1 = VBLANK_FLOOR).
- **Zero Idle CPU & Latency Trade-Off:** The background NDJSON writer drops idle CPU to 0% via escalating backoff (64 pauses, 64 yields, then 2 ms wait on a condition variable); under active event flow, events stream immediately with zero additional latency.
- **PowerShell / `jq` Piping Example:**
  ```powershell
  # Stream events and filter DXGI presents in real time
  .\build\Release\stuttometer.exe --dump-events - --max-reports 1 | jq 'select(.cat == "DXGI")'
  ```

### Frame Pacing CSV Export & Auto-Save Retention

- `--export-csv <path>` writes the retained frame pacing timeline in RFC 4180 CRLF format.
- When `--output-dir <dir>` is specified (default `--auto-save-mode per_trigger`), Stuttometer automatically writes both `stutto_report_<count>_<qpc>.json` (Diagnostic Report JSON Schema v1.6) and `stutto_pacing_<count>_<qpc>.csv` for every trigger, applying an automated 100-file rolling retention cap per prefix. DiagnosticReport (v1.6) and BenchmarkSummary (v1.5) version independently as a matter of policy.
- When `--auto-save-mode session_bundle` (with `--output-dir <dir>`) or `--session-file <path>` is specified, Stuttometer streams an incremental, crash-safe JSONL session bundle (`stutto_session_YYYYMMDD_HHMMSS_<pid>.jsonl` with a 20-file rolling retention cap in directory mode), flushing each report line immediately and appending a summary line on clean exit. In the GUI, **Export JSON** exports the in-memory session history, `BenchmarkSummary`, `os_build`, `config_snapshot`, and retained raw event windows for the last 8 triggers into a single JSON feedback bundle (`session_schema` v1.1). *(User annotations are supported by the schema/CLI format and are not currently exposed in the GUI Export JSON action.)*
- When `--output <path>` or `--export-csv <path>` is specified without `--output-dir` (and `--max-reports` is not 1), Stuttometer emits an overwrite notice to `stderr`, warning that the file will be overwritten with the latest report or timeline on each subsequent trigger.
- **Contributing Traces & Feedback:** See [Help Calibrate Stuttometer](#help-calibrate-stuttometer-send-a-trace) below.

---

## Help Calibrate Stuttometer (Send a Trace)

Because games, GPUs, and monitor setups vary widely, real-world feedback bundles are the fastest way to improve detection accuracy:

1. **Capture:** Run `stuttometer_gui.exe` while playing your game.
2. **Export:** Click **Export JSON** in the app to save your `stutto_session_*.json` bundle (turn on **Redact** in Settings first if you want your Windows username/paths scrubbed before sharing).
3. **Send it on GitHub:**
   - Open the [**New Issue page**](https://github.com/xdr0p/stuttometer/issues/new/choose) (or go to the **Issues** tab at the top of the repo → **New issue**).
   - Pick **False Positive (Menu / Loading)**, **Missed Stutter**, or **ETW Error / Crash**.
   - **Drag and drop** your `stutto_session_*.json` file into the comment box and mention which stutter(s) were wrong (e.g., *"Stutter #2 and #3 were opening the map"*). *(If attaching a `--dump-events` `.ndjson` log, zip it or rename `.ndjson` to `.txt` so GitHub accepts the upload.)*

### Exit Codes

| Code | Meaning |
|---|---|
| `0` | Success (normal exit, `--help`, `--version`, `--dump-effective-config`, passing `--self-check`) |
| `1` | Runtime failure (ETW session start failed, privilege error, I/O error) |
| `2` | CLI usage error (parse failure, bad argument, range violation, `--output -`) |
| `3` | `--self-check` critical failure |

---

## Design Notes

- **Zero Allocation on the ETW Hot Path:** A diagnostic utility that dynamically allocates memory mid-trace risks triggering its own page faults, DPCs, and thread preemptions, distorting the very latency it is trying to observe. All ring slots and in-flight hash tables are pre-allocated at startup.
- **DXGI Authoritative Pacing:** When a target process presents via user-mode DXGI (the standard path for DirectX titles), kernel-level `KERNEL_FRAME_STALL` triggers are suppressed for 1000 ms after each DXGI present. This prevents kernel-level `DxgKrnl` `MMIOFlip` events from generating false-positive stalls across disparate driver completion threads. Kernel stall detection remains active for Vulkan/OpenGL titles and automatically resumes for DXGI targets after 1 s of DXGI silence.
- **Fixed-Size Dashboard Layout (1020×660 @ 96 DPI, DPI-Scaled):** The GUI dashboard is hand-tuned to present dense telemetry data without horizontal/vertical scrollbars or awkward control clipping. `ptMaxTrackSize` equals `ptMinTrackSize` to guarantee a clean layout.
- **UAC Manifest on the GUI:** Real-time kernel ETW sessions require `SeSystemProfilePrivilege`. Elevating once via application manifest on launch avoids mid-session failures and secondary restart prompts.

---

## Limitations & Best Practices

- **Engine State Transitions (Menus & Focus Changes):** When games open UI overlays (e.g. pressing ESC), transition between scenes, or regain window focus, game engines often perform synchronous state teardown, frame-buffer capture, or asset garbage collection. These transient frame delays are real display stalls, but are inherent engine transition behaviors rather than gameplay performance defects. Enabling **Transition Salience** (`--transition-salience` or Settings → *Suppress Loading / Transition Stutters*) suppresses `LOADING_SCREEN` and `STATE_TRANSITION` reports from OSD toasts and benchmark totals while retaining them in the history list. Note: transition context classification currently covers `DXGI_PRESENT_STUTTER` and `KERNEL_FRAME_STALL` (`RELATIVE_SPIKE` / `STATIC_THRESHOLD`) triggers only; `FRAME_PACING_JUDDER`, `DWM_GLITCH`, and `AUDIO_GLITCH` triggers are not suppressed by transition salience (extending eligibility is post-1.0 scope).
- **Direct Shader PSO Attribution (D3D12 Only):** Direct pipeline state creation attribution (`D3D12CreatePipelineState`) is available for DirectX 12 titles only. DirectX 11 and Vulkan titles (such as Counter-Strike 2) do not emit D3D12 PSO events and instead surface indirect engine signals (CPU/thread stalls, context switches, or disk/memory activity). Seeing "Game Engine" or asset streaming as the top hypothesis is often the expected, accurate answer when a stall originates inside game logic rather than a driver or OS bottleneck.
- **Frame Generation Compatibility (v0.17.0):**
  - *Burst / hardware-metered modes (DLSS 3/4 FG & Blackwell MFG, AMD FSR 4 Driver-Assisted Frame Pacing, Intel XeSS 2/3):* Handled automatically via pre-Step-1 N-tuple burst normalization and correlator FG timeline handling so generated bursts do not produce false `RELATIVE_SPIKE` triggers or misclassify real stutters as `STATE_TRANSITION`.
  - *CPU-paced proxy swapchains (AMD FSR 3 / 3.1):* Evenly spaced presents work natively with zero extra configuration.
  - *Driver-level post-DXGI frame generation (AMD AFMF, post-DXGI NVIDIA Smooth Motion):* Measures steady base game frames with zero false triggers while reporting base FPS.
  - *External frame generation (`LosslessScaling.exe`):* Runs as a separate process, so targeting `game.exe` measures steady native base frames.
- **Admin UAC, Anti-Cheat & SmartScreen Matrix:**
  - *Why Admin?* Windows requires Administrator privileges to open built-in Kernel ETW logging sessions (`SeSystemProfilePrivilege`). Stuttometer does **not** install a custom kernel driver.
  - *EA AntiCheat / Javelin:* Launch Stuttometer **before** starting the game. With `v0.17.0` Pre-Warmed Persistent ETW Sessions enabled, you can run unlimited Start/Stop/`Ctrl+F11` cycles in-game without hitting Access Denied (Error 5).
  - *Vanguard / Easy Anti-Cheat / BattlEye:* Passive ETW observation only (zero DLL injection, zero memory reading, zero API hooks).
  - *Windows SmartScreen:* Current pre-built releases are unsigned while SignPath Foundation review is in progress, so SmartScreen may display an "Unknown publisher" prompt (*More info -> Run anyway*).
- **Platform & Privileges:** Windows 10/11 x64 only. Live tracing strictly requires administrator privileges.
- **In-Game OSD Presentation:** In-game notifications may be suppressed by some games running in exclusive fullscreen mode; borderless-windowed mode ensures visibility.
- **Heuristic Confidence:** Root-cause rankings are probabilistic correlation heuristics designed as high-signal starting points for investigation.
- **Scope:** Stuttometer identifies root causes and isolates culpable subsystems; it does not alter driver behavior, inject into game processes, or modify system scheduler priorities.

---

## Code Signing Policy

Free code signing provided by [SignPath.io](https://signpath.io/), certificate by [SignPath Foundation](https://signpath.org/).

> **Status:** SignPath Foundation review is currently in progress; existing pre-built releases are still unsigned.

- **Committers and reviewers:** [xdr0p](https://github.com/xdr0p)
- **Approvers:** [xdr0p](https://github.com/xdr0p)

### Privacy Policy

Stuttometer does not transfer any information to other networked systems unless specifically requested by the user. All tracing and diagnostics stay local on your PC unless you manually export and share a report file.

---

## License

This project is licensed under the **GNU General Public License v3.0** (GPLv3). See the [LICENSE](LICENSE) file for the full text.

