# Pull Request: Stuttometer Web Fixes, Performance Optimizations, UX Upgrades & Test Suite

## Summary

This pull request applies a comprehensive set of bug fixes, performance optimizations, accessibility improvements, and feature additions to the Stuttometer Web diagnostic client, along with an expanded automated unit test suite covering the pure TypeScript engine modules.

All changes preserve Stuttometer's Fluent Zinc Dark design language, schema parity (`v1.6` reports, `v1.5` benchmarks, `v1.1` session bundles), and zero-em-dash copy conventions.

---

## Bug Fixes

1. **Strict Settings Validation & Clamping (`src/engine/presets.ts`, `src/components/SettingsModal.tsx`, `src/App.tsx`)**
   - Added `sanitizeGuiConfig()` to validate every field loaded from `localStorage` or submitted from the Settings modal against Stuttometer's CLI/GUI bounds (clamping out-of-range numbers, rejecting `NaN`/non-finite values, snapping `ui_scale`, and falling back to safe defaults for unknown enums).
   - Prevented corrupted or hand-edited `localStorage` values from breaking trigger thresholds or UI state.

2. **Full JSONL Session Bundle Support & Metadata Preservation (`src/engine/simulator.ts`, `src/App.tsx`)**
   - Replaced single-JSON-only parsing with `parseImportedStuttometerTrace()`, adding support for multi-line `.jsonl` session bundles (`stutto_session_*.jsonl`) alongside single `v1.6` reports and `v1.1` JSON bundles.
   - Validated imported enums (`source`, `reason`, `provider_tier`, `attribution`, `event_context.classification`) against allowed sets instead of unsafe type assertions.
   - Preserved imported `event_context` (`classification`, `confidence`, `policy_applied`) so imported `LOADING_SCREEN` and `STATE_TRANSITION` events are accurately tracked instead of forced to `GAMEPLAY`.
   - Extracted `frame_timeline` durations and session duration during import so **Session Summary** populates immediately for imported traces.

3. **OSD Toast Default Severity & Configuration (`src/engine/presets.ts`, `src/components/SettingsModal.tsx`)**
   - Changed default `min_osd_severity` from `DANGER` to `WARNING` so enabling the OSD toast displays both noticeable and severe stutters out of the box.
   - Added an **OSD Trigger Filter (Severity)** selector in Settings (`All Severities`, `Noticeable & Severe`, `Severe Only`).

4. **Selection Sync on Severity Filter Change & Process Switch Isolation (`src/App.tsx`)**
   - Added synchronization so changing the `Show:` severity filter automatically updates `selectedReportId` when the currently selected event is filtered out.
   - Initialized `selectedPid` from the persisted `config.target_pid` on startup.
   - Cleared the rolling frame buffer and elapsed session clock when switching the `Target:` process dropdown so frametimes from distinct processes never contaminate the same benchmark summary.

5. **Honest Clipboard Feedback & Fallback (`src/utils/clipboard.ts`, `ReportInspector.tsx`, `SessionSummaryModal.tsx`, `StutterCardModal.tsx`)**
   - Replaced silent clipboard `catch {}` blocks that falsely reported `Copied!` with shared helpers (`copyTextToClipboard` with off-screen `textarea` fallback and `copyCanvasPngToClipboard`) returning accurate success/failure state (`Copied!` vs `Copy Failed` / `Use Download PNG`).
   - Cleaned up all feedback and OSD `setTimeout` handles on unmount and session clear.

6. **Path Redaction Hardening (`src/engine/correlator.ts`)**
   - Extended `scrubPaths()` to redact quoted Windows paths containing spaces (e.g. `"C:\Program Files (x86)\..."`) and POSIX `/home/<user>/...` paths in addition to unquoted Windows, UNC, and `/Users/...` paths.

7. **Canvas Card Text Overflow Prevention (`src/engine/cardRenderer.ts`)**
   - Replaced fixed 92-character string slicing with pixel-accurate `ctx.measureText()` truncation so long diagnostic summaries never collide with the right-aligned attribution badge on exported PNG cards.

8. **Desktop-Only Setting Clarity (`src/components/SettingsModal.tsx`)**
   - Labeled `Auto-save (Desktop only)` with an explanatory tooltip clarifying that automatic local disk writes apply to the native Windows application while the web client provides manual JSON, CSV, and Bundle exports.

---

## Performance Optimizations

1. **O(1) Fixed-Capacity `Float64Array` Frame Ring Buffer (`src/engine/ringBuffer.ts`, `src/App.tsx`)**
   - Replaced `frameDurations` React array state (which copied and re-allocated up to 15,000 elements every 250 ms tick via `.concat()` / `.slice()`) with a ref-backed `FrameRingBuffer` (`Float64Array`, 16,384 slots).
   - Eliminated per-tick GC churn and unnecessary React re-renders during long capture sessions.

2. **Lazy Session Benchmark Computation (`src/App.tsx`)**
   - Deferred `computeBenchmarkSummary()` (which sorts frame arrays for 1% / 0.1% low percentiles) so it only executes when the **Session Summary** modal is open or when exporting a session bundle, instead of running every 250 ms in the background.

3. **Drift-Free Monotonic Capture Timing (`src/App.tsx`)**
   - Replaced fixed `prev + 250` interval increments with `performance.now()` delta tracking (clamped to `[50, 2000] ms`) so background-tab timer throttling does not skew elapsed session time or frame cadence.

---

## UX & Feature Additions

- **Inline Frame Pacing Sparkline (`src/components/ReportInspector.tsx`)**: Renders a compact SVG timeline bar chart above the monospace report highlighting trigger frames, pacing stalls, and baseline reference lines.
- **CSV Timeline Export & Full Session Bundle Export (`src/engine/benchmark.ts`, `ReportInspector.tsx`, `SessionSummaryModal.tsx`)**: Added **Export CSV** (RFC 4180 CRLF per-frame timeline) in the inspector and **Export Bundle** (Schema `v1.1` full session JSON) in the Session Summary modal.
- **Periodic Stutter Pattern Detection (`src/engine/benchmark.ts`, `SessionSummaryModal.tsx`)**: Added `detectPeriodicTrend()` to flag recurring stutter intervals (e.g. background polling every ~15s) in the Session Summary modal, Markdown summary, and JSON benchmark export.
- **Sortable Table & Keyboard Navigation (`src/components/StutterTable.tsx`)**: Added column sorting (`#`, `Target Process`, `Duration`, `Confidence`) with `aria-sort` indicators, `ArrowUp`/`ArrowDown` row navigation, and live chronological auto-scroll during capture.
- **Drag-and-Drop Trace Import (`src/App.tsx`)**: Dragging `.json` or `.jsonl` Stuttometer files anywhere onto the workspace opens a dark drop overlay and imports the trace immediately.
- **Modal Accessibility (`src/utils/useModalA11y.ts`)**: Added `Escape`-to-close, background scroll lock, and trigger focus restoration across Settings, Session Summary, and Stutter Card modals.

---

## Test Coverage (`src/engine/engine.test.ts`)

Expanded the automated unit test suite from 5 to 10 test suites using `node:test` (`npx tsx --test src/engine/engine.test.ts`):

- `applyDetectionPreset` preset invariant parity
- `sanitizeGuiConfig` bounds clamping, `NaN` handling, `ui_scale` snapping, and enum fallbacks
- `FrameRingBuffer` wraparound chronological ordering, invalid value filtering, and `clear()`
- `classifySeverity` and `meetsMinSeverity` thresholds
- `scrubPaths` coverage for quoted Windows paths with spaces, UNC paths, `/home/...`, and `/Users/...`
- `correlateWindow` ranking, attribution tagging, and deterministic redaction
- `detectPeriodicTrend` positive cadence detection and rejection of sparse/irregular spikes
- `computeBenchmarkSummary` 1% / 0.1% frame count gates, pause frame filter, and transition suppression
- `exportFrameTimelineCsv` RFC 4180 CRLF output and `exportSessionBundleJson` Schema `v1.1` redaction
- `parseImportedStuttometerTrace` multi-line `.jsonl` parsing, enum validation, `event_context` preservation, and frame/duration extraction

## Verification

- `npx tsx --test src/engine/engine.test.ts`: 10/10 passing
- `npm run lint` (`tsc --noEmit`): 0 errors
- `npm run build`: clean Vite production bundle
- End-to-end headless Chromium verification (`1440x900`) covering Settings clamping & `Escape` handling, OSD Min Severity selector, live capture with sparkline & CSV export, table sorting & keyboard navigation, Session Summary modal & Export Bundle, with 0 console errors.
