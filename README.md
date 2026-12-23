# Stuttometer Web

A browser-based diagnostic interface and trace analyzer inspired by [xdr0p/stuttometer](https://github.com/xdr0p/stuttometer), built with React, TypeScript, Vite, and Tailwind CSS.

## What It Does

Stuttometer Web brings Stuttometer's diagnostic correlation engine, session benchmarking, and visual stutter card generator to the browser with two modes of operation:

1. **JSON / JSONL Trace Analysis**: Import real diagnostic reports (`v1.6`), session bundles (`v1.1`), or multi-line `.jsonl` streams exported from native Windows Stuttometer (via the **Browse** button or drag-and-drop). Imported frame timelines automatically populate the **Session Summary** benchmark KPIs, cadence metrics, and culprit breakdown.
2. **Simulated ETW Telemetry**: Run a deterministic multi-scenario ETW simulation in the browser to explore correlation scoring, severity filtering, cadence judder detection, transition salience suppression, audio glitch triggers, sound cues, and the in-game OSD toast preview.

## Key Features

- **Correlation & Redaction Engine (`src/engine/`)**: Multi-factor hypothesis scoring (duration severity, CPU core affinity, temporal proximity), deterministic PID/TID remapping, and Windows/UNC/POSIX path scrubbing while preserving driver modules and routine addresses.
- **Session Benchmark & Periodic Trend Detection**: Computes Average FPS, 1% Low FPS (`>= 100` frames), 0.1% Low FPS (`>= 1,000` frames), pause-frame filtering (`>= 2000 ms`), rolling cadence floors, transition suppression counters, and recurring periodic spike detection.
- **Interactive Stutter Workspace**: Sortable columns (`#`, `Target Process`, `Duration`, `Confidence`), `ArrowUp`/`ArrowDown` keyboard row navigation, inline SVG frame pacing sparkline in the report inspector, and full modal keyboard accessibility (`Escape` close, scroll lock, focus restoration).
- **Exports**:
  - **Visual Stutter Card** (`2080x1170` PNG download and clipboard copy)
  - **Frame Timeline CSV** (RFC 4180 CRLF per-frame timeline export)
  - **Session Benchmark** (Markdown summary copy and Schema `v1.5` JSON export)
  - **Full Session Bundle** (Schema `v1.1` JSON bundle including config snapshot, benchmark summary, and all reports with optional redaction)

## Local Development

```bash
npm install
npm run dev
```

The application serves on `http://localhost:3000`.

### Running Tests & Checks

```bash
# Run engine unit tests (Node built-in test runner via tsx)
npx tsx --test src/engine/engine.test.ts

# Type-check & lint
npm run lint

# Production build
npm run build
```

## License

MIT License. See [LICENSE](./LICENSE). Original desktop ETW utility by [xdr0p](https://github.com/xdr0p/stuttometer).
