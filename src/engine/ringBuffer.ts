/**
 * Fixed-capacity Float64Array ring buffer for frame durations (ms).
 * Mirrors Stuttometer's zero-allocation rolling frame window so live capture
 * does not reallocate and copy large arrays on every tick.
 */
export class FrameRingBuffer {
  private readonly buffer: Float64Array;
  private readonly capacity: number;
  private writeIndex = 0;
  private count = 0;

  constructor(capacity: number = 16384) {
    this.capacity = Math.max(16, Math.floor(capacity));
    this.buffer = new Float64Array(this.capacity);
  }

  get size(): number {
    return this.count;
  }

  get maxCapacity(): number {
    return this.capacity;
  }

  push(value: number): void {
    if (!Number.isFinite(value) || value <= 0) return;
    this.buffer[this.writeIndex] = value;
    this.writeIndex = (this.writeIndex + 1) % this.capacity;
    if (this.count < this.capacity) {
      this.count += 1;
    }
  }

  pushBatch(values: readonly number[]): void {
    for (let i = 0; i < values.length; i++) {
      this.push(values[i]);
    }
  }

  clear(): void {
    this.writeIndex = 0;
    this.count = 0;
  }

  /**
   * Returns a chronological snapshot array of stored durations.
   */
  toArray(): number[] {
    const out = new Array<number>(this.count);
    if (this.count === 0) return out;
    const start = this.count < this.capacity ? 0 : this.writeIndex;
    for (let i = 0; i < this.count; i++) {
      out[i] = this.buffer[(start + i) % this.capacity];
    }
    return out;
  }
}
