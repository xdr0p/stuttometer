#pragma once

#include <cstdint>
#include <atomic>
#include <memory>
#include <cstddef>
#include <cstring>
#include <type_traits>
#include "fixed_table.hpp"

namespace stuttometer {

enum class FilterKind : uint8_t {
    SEVERITY_GATE = 0,
    VBLANK_FLOOR  = 1
};

struct FilteredEvent {
    uint64_t qpc_timestamp{0};    // offset  0, size 8
    double   duration_ms{0.0};      // offset  8, size 8
    double   baseline_avg_ms{0.0};  // offset 16, size 8
    double   spike_ratio{0.0};      // offset 24, size 8
    uint32_t target_pid{0};         // offset 32, size 4
    uint32_t target_tid{0};         // offset 36, size 4
    uint16_t reason{0};             // offset 40, size 2 (TriggerReason)
    uint16_t source{0};             // offset 42, size 2 (TriggerSource)
    uint8_t  severity{0};           // offset 44, size 1 (MetricSeverity)
    uint8_t  cpu_index{0};          // offset 45, size 1
    uint8_t  filter_kind{0};        // offset 46, size 1 (FilterKind)
    uint8_t  _pad[9]{0};            // offset 47, size 9
};
static_assert(sizeof(FilteredEvent) == 56, "FilteredEvent must be exactly 56 bytes");
static_assert(alignof(FilteredEvent) == 8, "FilteredEvent must be 8-byte aligned");
static_assert(offsetof(FilteredEvent, qpc_timestamp) == 0);
static_assert(offsetof(FilteredEvent, severity) == 44);
static_assert(offsetof(FilteredEvent, filter_kind) == 46);
static_assert(std::is_trivially_copyable_v<FilteredEvent>,
              "FilteredEvent must be trivially copyable for atomic-word seqlock transfer");
static_assert(sizeof(FilteredEvent) % sizeof(uint64_t) == 0,
              "FilteredEvent size must be a multiple of 8 bytes");
static_assert(std::atomic<uint64_t>::is_always_lock_free,
              "64-bit atomics must be lock-free on target architecture");

class FilteredEventRing {
public:
    static constexpr size_t CAPACITY = 256;
    static constexpr size_t MASK = CAPACITY - 1;
    static constexpr size_t MAX_READ_SPINS = 64;
    static constexpr size_t MAX_POP_ATTEMPTS = CAPACITY * 2;
    static constexpr size_t PAYLOAD_WORDS = sizeof(FilteredEvent) / sizeof(uint64_t);

    static_assert((CAPACITY & (CAPACITY - 1)) == 0,
                  "FilteredEventRing::CAPACITY must be a power of 2");
    static_assert(PAYLOAD_WORDS == 7,
                  "FilteredEvent must occupy exactly 7 64-bit words");

    void push(const FilteredEvent& ev) noexcept {
        const uint64_t w = write_pos_.fetch_add(1, std::memory_order_relaxed);
        Cell& cell = ring_[w & MASK];

        // Fast-path drop if a newer generation has already been issued for this slot
        // (ticket w + CAPACITY exists iff write_pos_ >= w + CAPACITY + 1, i.e. cur_w - w > CAPACITY).
        // pop() accounts for dropped tickets via seq1 > expected_ready or the (cur_w - r) > CAPACITY
        // wraparound check inside seq1 < expected_writing, so push() must not also increment dropped_filtered_.
        const uint64_t cur_w = write_pos_.load(std::memory_order_relaxed);
        if (cur_w > w && (cur_w - w) > CAPACITY) {
            return;
        }

        uint64_t words[PAYLOAD_WORDS];
        std::memcpy(words, &ev, sizeof(FilteredEvent));

        const uint64_t writing_seq = (w * 2) + 1;
        const uint64_t ready_seq   = (w * 2) + 2;

        uint64_t seq_val = cell.sequence.load(std::memory_order_relaxed);
        constexpr size_t MAX_SPINS = 256;
        size_t spins = 0;

        while (true) {
            if (seq_val >= writing_seq) {
                // A later-generation writer already owns this cell.
                // Our event is stale; drop it rather than clobber the newer one.
                return;
            }
            if ((seq_val % 2) != 0) {
                // Previous writer still in-flight on this cell.
                if (++spins > MAX_SPINS) {
                    // Mark ticket w explicitly abandoned (encoded as w + 1; 0 = none) via monotonic-max CAS
                    // so a delayed older abandoner cannot regress a newer generation and pop() won't stall.
                    auto& ab_slot = abandoned_ticket_[w & MASK];
                    const uint64_t ab_val = w + 1;
                    uint64_t prev = ab_slot.load(std::memory_order_relaxed);
                    while (prev < ab_val &&
                           !ab_slot.compare_exchange_weak(
                               prev, ab_val, std::memory_order_release, std::memory_order_relaxed)) {
                    }
                    return;
                }
                cpu_pause();
                seq_val = cell.sequence.load(std::memory_order_relaxed);
                continue;
            }
            if (cell.sequence.compare_exchange_weak(
                    seq_val, writing_seq, std::memory_order_acq_rel, std::memory_order_relaxed)) {
                // Claimed. Fence before payload writes (Boehm C++20 seqlock) and publish inside success path.
                std::atomic_thread_fence(std::memory_order_release);
                for (size_t i = 0; i < PAYLOAD_WORDS; ++i) {
                    cell.payload[i].store(words[i], std::memory_order_relaxed);
                }
                cell.sequence.store(ready_seq, std::memory_order_release);
                return;
            }
            // CAS failed (spurious or older writer changed seq_val); re-check lapped state to shrink zombie window.
            const uint64_t retry_w = write_pos_.load(std::memory_order_relaxed);
            if (retry_w > w && (retry_w - w) > CAPACITY) {
                return;
            }
            cpu_pause();
        }
    }

    bool pop(FilteredEvent& out) noexcept {
        for (size_t attempts = 0; attempts < MAX_POP_ATTEMPTS; ++attempts) {
            const uint64_t r = read_pos_.load(std::memory_order_relaxed);
            const uint64_t w = write_pos_.load(std::memory_order_relaxed);
            if (r >= w) return false;

            Cell& cell = ring_[r & MASK];
            const uint64_t expected_writing = (r * 2) + 1;
            const uint64_t expected_ready   = (r * 2) + 2;

            const uint64_t seq1 = cell.sequence.load(std::memory_order_acquire);

            if (seq1 == expected_writing) {
                size_t spins = 0;
                uint64_t s = seq1;
                while (s == expected_writing && ++spins <= MAX_READ_SPINS) {
                    cpu_pause();
                    s = cell.sequence.load(std::memory_order_acquire);
                }
                if (s == expected_writing) {
                    if (try_fast_forward_if_lapped(r)) {
                        continue;
                    }
                    return false;
                }
                continue;
            }
            if (seq1 < expected_writing) {
                size_t spins = 0;
                uint64_t s = seq1;
                while (s < expected_writing && ++spins <= MAX_READ_SPINS) {
                    cpu_pause();
                    s = cell.sequence.load(std::memory_order_acquire);
                }
                if (s < expected_writing) {
                    if (try_fast_forward_if_lapped(r)) {
                        continue;
                    }
                    // Exact-match abandoned ticket check (encoded as ticket + 1):
                    // only advance past r if its own producer explicitly abandoned it on spin-timeout.
                    if (abandoned_ticket_[r & MASK].load(std::memory_order_acquire) == (r + 1)) {
                        add_dropped(1);
                        read_pos_.store(r + 1, std::memory_order_release);
                        continue;
                    }
                    return false;
                }
                continue;
            }
            if (seq1 > expected_ready) {
                advance_past_lapped(r);
                continue;
            }

            uint64_t words[PAYLOAD_WORDS];
            for (size_t i = 0; i < PAYLOAD_WORDS; ++i) {
                words[i] = cell.payload[i].load(std::memory_order_relaxed);
            }
            std::atomic_thread_fence(std::memory_order_acquire);

            // Keep acquire on seq2: on mismatch, it synchronizes-with the lapping producer's
            // CAS(acq_rel) so advance_past_lapped()'s write_pos_.load(relaxed) observes cur_w > r + CAPACITY.
            const uint64_t seq2 = cell.sequence.load(std::memory_order_acquire);
            if (seq2 != seq1) {
                advance_past_lapped(r);
                continue;
            }

            std::memcpy(&out, words, sizeof(FilteredEvent));
            read_pos_.store(r + 1, std::memory_order_release);
            return true;
        }
        return false;
    }

    /// Returns consumer-observed drops accumulated during pop() (0 if no consumer drains the ring).
    uint64_t dropped_filtered() const noexcept {
        return dropped_filtered_.load(std::memory_order_relaxed);
    }

    // Test-only accessors
    void set_cell_sequence_for_test(size_t idx, uint64_t seq) noexcept {
        ring_[idx & MASK].sequence.store(seq, std::memory_order_release);
    }
    void set_cell_event_for_test(size_t idx, const FilteredEvent& ev) noexcept {
        uint64_t words[PAYLOAD_WORDS];
        std::memcpy(words, &ev, sizeof(FilteredEvent));
        Cell& cell = ring_[idx & MASK];
        for (size_t i = 0; i < PAYLOAD_WORDS; ++i) {
            cell.payload[i].store(words[i], std::memory_order_relaxed);
        }
    }
    uint64_t get_cell_sequence_for_test(size_t idx) const noexcept {
        return ring_[idx & MASK].sequence.load(std::memory_order_acquire);
    }
    uint64_t get_abandoned_ticket_for_test(size_t idx) const noexcept {
        return abandoned_ticket_[idx & MASK].load(std::memory_order_acquire);
    }
    void set_write_pos_for_test(uint64_t w) noexcept {
        write_pos_.store(w, std::memory_order_release);
    }
    void set_read_pos_for_test(uint64_t r) noexcept {
        read_pos_.store(r, std::memory_order_release);
    }
    uint64_t get_write_pos_for_test() const noexcept {
        return write_pos_.load(std::memory_order_acquire);
    }
    uint64_t get_read_pos_for_test() const noexcept {
        return read_pos_.load(std::memory_order_acquire);
    }

private:
    /// Single-consumer drop counter increment (avoids atomic RMW on x86-64).
    void add_dropped(uint64_t delta) noexcept {
        dropped_filtered_.store(
            dropped_filtered_.load(std::memory_order_relaxed) + delta,
            std::memory_order_relaxed);
    }

    /// Fast-forwards read_pos_ to the oldest un-lapped ticket if write_pos_ is more than CAPACITY ahead of r.
    bool try_fast_forward_if_lapped(uint64_t r) noexcept {
        const uint64_t cur_w = write_pos_.load(std::memory_order_relaxed);
        if (cur_w > r && (cur_w - r) > CAPACITY) {
            const uint64_t safe_r = cur_w - CAPACITY;
            add_dropped(safe_r - r);
            read_pos_.store(safe_r, std::memory_order_release);
            return true;
        }
        return false;
    }

    /// Advances read_pos_ past a lapped/torn slot, fast-forwarding to the oldest
    /// un-lapped ticket when write_pos_ is more than CAPACITY ahead of r.
    void advance_past_lapped(uint64_t r) noexcept {
        const uint64_t cur_w = write_pos_.load(std::memory_order_relaxed);
        const uint64_t safe_r = (cur_w > r && (cur_w - r) > CAPACITY)
            ? (cur_w - CAPACITY) : (r + 1);
        add_dropped(safe_r - r);
        read_pos_.store(safe_r, std::memory_order_release);
    }

    struct alignas(64) Cell {
        std::atomic<uint64_t> sequence{0};
        std::atomic<uint64_t> payload[PAYLOAD_WORDS]{};
    };
    static_assert(sizeof(Cell) == 64, "Cell must be exactly one cache line");

    std::unique_ptr<Cell[]> ring_ = std::make_unique<Cell[]>(CAPACITY);
    std::unique_ptr<std::atomic<uint64_t>[]> abandoned_ticket_ = std::make_unique<std::atomic<uint64_t>[]>(CAPACITY);
    alignas(64) std::atomic<uint64_t> write_pos_{0};
    alignas(64) std::atomic<uint64_t> read_pos_{0};
    alignas(64) std::atomic<uint64_t> dropped_filtered_{0};
};

} // namespace stuttometer
