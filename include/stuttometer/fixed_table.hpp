#pragma once

#include <algorithm>
#include <cstdint>
#include <atomic>
#include <cstring>
#include <type_traits>
#include <thread>
#include <memory>

#if defined(_M_X64) || defined(_M_IX86) || defined(__x86_64__) || defined(__i386__)
#include <immintrin.h>
#endif

namespace stuttometer {

inline void cpu_pause() noexcept {
#if defined(_M_X64) || defined(_M_IX86) || defined(__x86_64__) || defined(__i386__)
    _mm_pause();
#elif defined(_M_ARM64) || defined(__aarch64__)
    __yield();
#else
    std::this_thread::yield();
#endif
}

// Lock-free, zero-allocation, pre-allocated open-addressing table with spin-wait & eviction.
// Concurrency note (Boehm C++20 atomic-word seqlock): slots store trivially-copyable Value
// payloads as std::atomic<uint64_t> words guarded by odd/even sequence numbers and explicit
// acquire/release fences, eliminating C++20 data races on concurrent seqlock reads/writes.
//
// STANDING CONCURRENCY INVARIANT (Single-Inserter + Tombstone-Only Evictor):
// - FixedInFlightTable is NOT multi-writer safe. Each instance MUST have strictly ONE inserting
//   thread (calling insert/update/upsert/find_and_erase), with evict_stale() on the flush worker
//   as the only other concurrent mutator (tombstone-only eviction). Concurrent readers (lookup)
//   are safe under this model.
// - Owning inserter thread per production instance:
//     * EtwSessionManager::in_flight_disk_                       -> kernel consumer thread
//     * EtwSessionManager::{in_flight_present_, in_flight_scans_,
//       antimalware_paths_, in_flight_pso_table_,
//       in_flight_ws_trims_, last_present_table_,
//       last_flip_table_}                                        -> user consumer thread
//     * TriggerEngine::{pacing_table_, dxgi_pid_timestamps_}     -> user consumer thread
// - WARNING: Moving an ETW provider between kernel and user sessions or introducing a second
//   concurrent inserting thread for any table instance reintroduces a duplicate-key insertion
//   race across open-addressing probe chains and requires seq_cst CAS + post-claim re-scan
//   hardening before doing so.
template <typename Value, size_t Capacity = 2048>
class FixedInFlightTable {
    static_assert(Capacity > 0 && (Capacity & (Capacity - 1)) == 0, "Capacity must be a non-zero power of 2");
    static_assert(std::is_trivially_copyable_v<Value>, "Value must be trivially copyable");

public:
    enum SlotState : uint8_t {
        STATE_EMPTY     = 0,
        STATE_WRITING   = 1,
        STATE_VALID     = 2,
        STATE_TOMBSTONE = 3
    };

    static constexpr size_t NUM_VALUE_WORDS = (sizeof(Value) + sizeof(uint64_t) - 1) / sizeof(uint64_t);
    static_assert(std::atomic<uint64_t>::is_always_lock_free,
                  "FixedInFlightTable requires lock-free 64-bit atomics");

    struct alignas(64) Slot {
        std::atomic<uint64_t> sequence{0};
        std::atomic<uint64_t> key{0};
        std::atomic<uint8_t> state{STATE_EMPTY};
        std::atomic<uint64_t> value_words[NUM_VALUE_WORDS]{};
    };

    FixedInFlightTable()
        : slots_(std::make_unique<Slot[]>(Capacity))
    {
        clear();
    }

    ~FixedInFlightTable() = default;

    // Non-copyable, non-movable
    FixedInFlightTable(const FixedInFlightTable&) = delete;
    FixedInFlightTable& operator=(const FixedInFlightTable&) = delete;

    void clear() noexcept {
        for (size_t i = 0; i < Capacity; ++i) {
            slots_[i].sequence.store(0, std::memory_order_relaxed);
            slots_[i].key.store(0, std::memory_order_relaxed);
            slots_[i].state.store(STATE_EMPTY, std::memory_order_relaxed);
            for (size_t w = 0; w < NUM_VALUE_WORDS; ++w) {
                slots_[i].value_words[w].store(0, std::memory_order_relaxed);
            }
        }
        insertion_failures_.store(0, std::memory_order_relaxed);
        unpaired_evictions_.store(0, std::memory_order_relaxed);
        tombstones_created_.store(0, std::memory_order_relaxed);
        last_sweep_tombstones_created_.store(0, std::memory_order_relaxed);
        active_count_.store(0, std::memory_order_relaxed);
        tombstone_count_.store(0, std::memory_order_relaxed);
    }

    // Insert or update an in-flight key-value pair with spin-wait on STATE_WRITING
    bool insert(uint64_t key, const Value& val) noexcept {
        if (key == 0) {
            insertion_failures_.fetch_add(1, std::memory_order_relaxed);
            return false;
        }

        maybe_sweep_tombstones();

        const size_t start_idx = hash_key(key) & MASK;
        constexpr size_t MAX_SLOT_SPINS = 64;
        constexpr size_t MAX_INSERT_RETRIES = 8;

        for (size_t retry = 0; retry < MAX_INSERT_RETRIES; ++retry) {
            int first_tombstone_idx = -1;
            bool retry_needed = false;
            bool saw_writing = false;

            for (size_t probe = 0; probe < MAX_PROBES; ++probe) {
                const size_t idx = (start_idx + probe) & MASK;
                Slot& slot = slots_[idx];

                while (true) {
                    uint8_t current_state = slot.state.load(std::memory_order_acquire);

                    // Bounded spin-wait if slot is currently in an active write transaction
                    size_t spins = 0;
                    while (current_state == STATE_WRITING) {
                        if (++spins > MAX_SLOT_SPINS) {
                            saw_writing = true;
                            std::this_thread::yield();
                            break;
                        }
                        cpu_pause();
                        current_state = slot.state.load(std::memory_order_acquire);
                    }

                    if (current_state == STATE_WRITING) {
                        saw_writing = true;
                        break; // Advance probe along collision chain, but remember writer was active
                    }

                    // 1. If slot already holds this key and is valid, update value in-place
                    if (current_state == STATE_VALID && slot.key.load(std::memory_order_relaxed) == key) {
                        if (slot.state.compare_exchange_strong(current_state, STATE_WRITING, std::memory_order_acquire)) {
                            if (slot.key.load(std::memory_order_relaxed) != key) {
                                slot.state.store(STATE_VALID, std::memory_order_release);
                                break; // Slot was recycled for a different key, advance probe
                            }

                            const uint64_t seq = slot.sequence.load(std::memory_order_relaxed);
                            slot.sequence.store(seq + 1, std::memory_order_release);
                            std::atomic_thread_fence(std::memory_order_release);

                            store_value_words(slot, val);

                            std::atomic_thread_fence(std::memory_order_release);
                            slot.sequence.store(seq + 2, std::memory_order_release);
                            slot.state.store(STATE_VALID, std::memory_order_release);
                            return true;
                        }
                        continue; // CAS failed, retry this slot
                    }

                    // 2. If slot is a tombstone, remember the first tombstone and continue probing to check for existing key
                    if (current_state == STATE_TOMBSTONE) {
                        if (first_tombstone_idx == -1) {
                            first_tombstone_idx = static_cast<int>(idx);
                        }
                        break; // Advance probe along collision chain
                    }

                    // 3. If slot is empty:
                    if (current_state == STATE_EMPTY) {
                        // If we saw a concurrent writer earlier in the chain, we cannot assume our key is absent.
                        // Re-probe from start_idx after a yield.
                        if (saw_writing) {
                            retry_needed = true;
                            std::this_thread::yield();
                            break;
                        }

                        if (first_tombstone_idx != -1) {
                            Slot& target_slot = slots_[static_cast<size_t>(first_tombstone_idx)];
                            uint8_t target_state = target_slot.state.load(std::memory_order_acquire);
                            if (target_state == STATE_EMPTY || target_state == STATE_TOMBSTONE) {
                                if (target_slot.state.compare_exchange_strong(target_state, STATE_WRITING, std::memory_order_acquire)) {
                                    if (target_state == STATE_TOMBSTONE) {
                                        tombstone_count_.fetch_sub(1, std::memory_order_relaxed);
                                    }
                                    const uint64_t seq = target_slot.sequence.load(std::memory_order_relaxed);
                                    target_slot.sequence.store(seq + 1, std::memory_order_release);
                                    std::atomic_thread_fence(std::memory_order_release);

                                    target_slot.key.store(key, std::memory_order_relaxed);
                                    store_value_words(target_slot, val);

                                    std::atomic_thread_fence(std::memory_order_release);
                                    target_slot.sequence.store(seq + 2, std::memory_order_release);
                                    active_count_.fetch_add(1, std::memory_order_release);
                                    target_slot.state.store(STATE_VALID, std::memory_order_release);
                                    return true;
                                }
                            }
                            // Lost CAS on remembered tombstone: another thread claimed it.
                            // Re-probe from start_idx to prevent duplicate insertion.
                            retry_needed = true;
                            break;
                        }

                        // No tombstone seen; claim this empty slot
                        uint8_t target_state = STATE_EMPTY;
                        if (slot.state.compare_exchange_strong(target_state, STATE_WRITING, std::memory_order_acquire)) {
                            const uint64_t seq = slot.sequence.load(std::memory_order_relaxed);
                            slot.sequence.store(seq + 1, std::memory_order_release);
                            std::atomic_thread_fence(std::memory_order_release);

                            slot.key.store(key, std::memory_order_relaxed);
                            store_value_words(slot, val);

                            std::atomic_thread_fence(std::memory_order_release);
                            slot.sequence.store(seq + 2, std::memory_order_release);
                            active_count_.fetch_add(1, std::memory_order_release);
                            slot.state.store(STATE_VALID, std::memory_order_release);
                            return true;
                        }
                        continue; // Lost CAS on empty slot, retry this slot
                    }

                    // Slot is valid for a different key; advance probe
                    break;
                }

                if (retry_needed) {
                    break;
                }
            }

            if (retry_needed || saw_writing) {
                const size_t pause_cycles = 1ULL << std::min(retry, static_cast<size_t>(6));
                for (size_t p = 0; p < pause_cycles; ++p) {
                    cpu_pause();
                }
                if (retry_needed) {
                    continue; // Re-probe from start_idx with backoff
                }
            }

            // If probe chain ended without finding EMPTY, but we found a tombstone, claim it
            if (first_tombstone_idx != -1 && !saw_writing) {
                Slot& target_slot = slots_[static_cast<size_t>(first_tombstone_idx)];
                uint8_t target_state = target_slot.state.load(std::memory_order_acquire);
                if (target_state == STATE_EMPTY || target_state == STATE_TOMBSTONE) {
                    if (target_slot.state.compare_exchange_strong(target_state, STATE_WRITING, std::memory_order_acquire)) {
                        if (target_state == STATE_TOMBSTONE) {
                            tombstone_count_.fetch_sub(1, std::memory_order_relaxed);
                        }
                        const uint64_t seq = target_slot.sequence.load(std::memory_order_relaxed);
                        target_slot.sequence.store(seq + 1, std::memory_order_release);
                        std::atomic_thread_fence(std::memory_order_release);

                        target_slot.key.store(key, std::memory_order_relaxed);
                        store_value_words(target_slot, val);

                        std::atomic_thread_fence(std::memory_order_release);
                        target_slot.sequence.store(seq + 2, std::memory_order_release);
                        active_count_.fetch_add(1, std::memory_order_release);
                        target_slot.state.store(STATE_VALID, std::memory_order_release);
                        return true;
                    }
                }
                // Lost CAS on tombstone, retry whole probe
                continue;
            }
        }

        insertion_failures_.fetch_add(1, std::memory_order_relaxed);
        return false; // Table at capacity or high collision
    }

    // Atomically mutate the value associated with key in-place using updater_fn(Value&)
    template <typename UpdaterFn>
    bool update(uint64_t key, UpdaterFn&& updater) noexcept {
        if (key == 0) return false;

        const size_t start_idx = hash_key(key) & MASK;
        constexpr size_t MAX_SLOT_SPINS = 64;
        constexpr size_t MAX_RETRIES = 4;

        for (size_t retry = 0; retry < MAX_RETRIES; ++retry) {
            bool saw_writing = false;
            bool retry_needed = false;

            for (size_t probe = 0; probe < MAX_PROBES; ++probe) {
                const size_t idx = (start_idx + probe) & MASK;
                Slot& slot = slots_[idx];

                while (true) {
                    uint8_t current_state = slot.state.load(std::memory_order_acquire);

                    size_t spins = 0;
                    while (current_state == STATE_WRITING) {
                        if (++spins > MAX_SLOT_SPINS) {
                            saw_writing = true;
                            std::this_thread::yield();
                            break;
                        }
                        cpu_pause();
                        current_state = slot.state.load(std::memory_order_acquire);
                    }

                    if (current_state == STATE_WRITING) {
                        saw_writing = true;
                        break;
                    }

                    if (current_state == STATE_EMPTY) {
                        if (saw_writing) {
                            retry_needed = true;
                            break; // Re-probe from start_idx if writer was seen
                        }
                        return false; // Key not present in table
                    }

                    if (current_state == STATE_VALID && slot.key.load(std::memory_order_relaxed) == key) {
                        if (slot.state.compare_exchange_strong(current_state, STATE_WRITING, std::memory_order_acquire)) {
                            if (slot.key.load(std::memory_order_relaxed) != key) {
                                slot.state.store(STATE_VALID, std::memory_order_release);
                                break; // Slot was recycled for a different key, advance probe
                            }

                            Value local{};
                            load_value_words(slot, local);
                            updater(local);

                            const uint64_t seq = slot.sequence.load(std::memory_order_relaxed);
                            slot.sequence.store(seq + 1, std::memory_order_release);
                            std::atomic_thread_fence(std::memory_order_release);

                            store_value_words(slot, local);

                            std::atomic_thread_fence(std::memory_order_release);
                            slot.sequence.store(seq + 2, std::memory_order_release);
                            slot.state.store(STATE_VALID, std::memory_order_release);
                            return true;
                        }
                        continue; // CAS failed, retry this slot
                    }

                    // Slot is tombstone or different key, advance probe
                    break;
                }
                if (retry_needed) break;
            }

            if (retry_needed) {
                cpu_pause();
                continue;
            }
            if (!saw_writing) {
                break;
            }
        }
        return false;
    }

    // Atomically mutate if present, or initialize with default_val and apply updater_fn in a single atomic transaction
    template <typename UpdaterFn>
    bool upsert(uint64_t key, const Value& default_val, UpdaterFn&& updater) noexcept {
        if (key == 0) {
            insertion_failures_.fetch_add(1, std::memory_order_relaxed);
            return false;
        }

        maybe_sweep_tombstones();

        const size_t start_idx = hash_key(key) & MASK;
        constexpr size_t MAX_SLOT_SPINS = 64;
        constexpr size_t MAX_INSERT_RETRIES = 8;

        for (size_t retry = 0; retry < MAX_INSERT_RETRIES; ++retry) {
            int first_tombstone_idx = -1;
            bool retry_needed = false;
            bool saw_writing = false;

            for (size_t probe = 0; probe < MAX_PROBES; ++probe) {
                const size_t idx = (start_idx + probe) & MASK;
                Slot& slot = slots_[idx];

                while (true) {
                    uint8_t current_state = slot.state.load(std::memory_order_acquire);

                    size_t spins = 0;
                    while (current_state == STATE_WRITING) {
                        if (++spins > MAX_SLOT_SPINS) {
                            saw_writing = true;
                            std::this_thread::yield();
                            break;
                        }
                        cpu_pause();
                        current_state = slot.state.load(std::memory_order_acquire);
                    }

                    if (current_state == STATE_WRITING) {
                        saw_writing = true;
                        break;
                    }

                    // 1. If slot already holds this key and is valid, update value in-place
                    if (current_state == STATE_VALID && slot.key.load(std::memory_order_relaxed) == key) {
                        if (slot.state.compare_exchange_strong(current_state, STATE_WRITING, std::memory_order_acquire)) {
                            if (slot.key.load(std::memory_order_relaxed) != key) {
                                slot.state.store(STATE_VALID, std::memory_order_release);
                                break;
                            }

                            Value local{};
                            load_value_words(slot, local);
                            updater(local);

                            const uint64_t seq = slot.sequence.load(std::memory_order_relaxed);
                            slot.sequence.store(seq + 1, std::memory_order_release);
                            std::atomic_thread_fence(std::memory_order_release);

                            store_value_words(slot, local);

                            std::atomic_thread_fence(std::memory_order_release);
                            slot.sequence.store(seq + 2, std::memory_order_release);
                            slot.state.store(STATE_VALID, std::memory_order_release);
                            return true;
                        }
                        continue;
                    }

                    // 2. If slot is a tombstone
                    if (current_state == STATE_TOMBSTONE) {
                        if (first_tombstone_idx == -1) {
                            first_tombstone_idx = static_cast<int>(idx);
                        }
                        break;
                    }

                    // 3. If slot is empty
                    if (current_state == STATE_EMPTY) {
                        if (saw_writing) {
                            retry_needed = true;
                            std::this_thread::yield();
                            break;
                        }

                        if (first_tombstone_idx != -1) {
                            Slot& target_slot = slots_[static_cast<size_t>(first_tombstone_idx)];
                            uint8_t target_state = target_slot.state.load(std::memory_order_acquire);
                            if (target_state == STATE_EMPTY || target_state == STATE_TOMBSTONE) {
                                if (target_slot.state.compare_exchange_strong(target_state, STATE_WRITING, std::memory_order_acquire)) {
                                    if (target_state == STATE_TOMBSTONE) {
                                        tombstone_count_.fetch_sub(1, std::memory_order_relaxed);
                                    }
                                    Value local = default_val;
                                    updater(local);

                                    const uint64_t seq = target_slot.sequence.load(std::memory_order_relaxed);
                                    target_slot.sequence.store(seq + 1, std::memory_order_release);
                                    std::atomic_thread_fence(std::memory_order_release);

                                    target_slot.key.store(key, std::memory_order_relaxed);
                                    store_value_words(target_slot, local);

                                    std::atomic_thread_fence(std::memory_order_release);
                                    target_slot.sequence.store(seq + 2, std::memory_order_release);
                                    active_count_.fetch_add(1, std::memory_order_release);
                                    target_slot.state.store(STATE_VALID, std::memory_order_release);
                                    return true;
                                }
                            }
                            retry_needed = true;
                            break;
                        }

                        uint8_t target_state = STATE_EMPTY;
                        if (slot.state.compare_exchange_strong(target_state, STATE_WRITING, std::memory_order_acquire)) {
                            Value local = default_val;
                            updater(local);

                            const uint64_t seq = slot.sequence.load(std::memory_order_relaxed);
                            slot.sequence.store(seq + 1, std::memory_order_release);
                            std::atomic_thread_fence(std::memory_order_release);

                            slot.key.store(key, std::memory_order_relaxed);
                            store_value_words(slot, local);

                            std::atomic_thread_fence(std::memory_order_release);
                            slot.sequence.store(seq + 2, std::memory_order_release);
                            active_count_.fetch_add(1, std::memory_order_release);
                            slot.state.store(STATE_VALID, std::memory_order_release);
                            return true;
                        }
                        continue;
                    }

                    break;
                }

                if (retry_needed) {
                    break;
                }
            }

            if (retry_needed || saw_writing) {
                const size_t pause_cycles = 1ULL << std::min(retry, static_cast<size_t>(6));
                for (size_t p = 0; p < pause_cycles; ++p) {
                    cpu_pause();
                }
                if (retry_needed) {
                    continue; // Re-probe from start_idx with backoff
                }
            }

            if (first_tombstone_idx != -1 && !saw_writing) {
                Slot& target_slot = slots_[static_cast<size_t>(first_tombstone_idx)];
                uint8_t target_state = target_slot.state.load(std::memory_order_acquire);
                if (target_state == STATE_EMPTY || target_state == STATE_TOMBSTONE) {
                    if (target_slot.state.compare_exchange_strong(target_state, STATE_WRITING, std::memory_order_acquire)) {
                        if (target_state == STATE_TOMBSTONE) {
                            tombstone_count_.fetch_sub(1, std::memory_order_relaxed);
                        }
                        Value local = default_val;
                        updater(local);

                        const uint64_t seq = target_slot.sequence.load(std::memory_order_relaxed);
                        target_slot.sequence.store(seq + 1, std::memory_order_release);
                        std::atomic_thread_fence(std::memory_order_release);

                        target_slot.key.store(key, std::memory_order_relaxed);
                        store_value_words(target_slot, local);

                        std::atomic_thread_fence(std::memory_order_release);
                        target_slot.sequence.store(seq + 2, std::memory_order_release);
                        active_count_.fetch_add(1, std::memory_order_release);
                        target_slot.state.store(STATE_VALID, std::memory_order_release);
                        return true;
                    }
                }
                continue;
            }
        }

        insertion_failures_.fetch_add(1, std::memory_order_relaxed);
        return false;
    }

    // Lookup and erase the key in a single atomic transaction
    bool find_and_erase(uint64_t key, Value& out_val) noexcept {
        if (key == 0) return false;

        const size_t start_idx = hash_key(key) & MASK;
        constexpr size_t MAX_SLOT_SPINS = 64;
        constexpr size_t MAX_RETRIES = 4;

        for (size_t retry = 0; retry < MAX_RETRIES; ++retry) {
            bool saw_writing = false;
            bool retry_needed = false;

            for (size_t probe = 0; probe < MAX_PROBES; ++probe) {
                const size_t idx = (start_idx + probe) & MASK;
                Slot& slot = slots_[idx];

                while (true) {
                    uint8_t current_state = slot.state.load(std::memory_order_acquire);

                    // Bounded spin-wait if slot is currently being written
                    size_t spins = 0;
                    while (current_state == STATE_WRITING) {
                        if (++spins > MAX_SLOT_SPINS) {
                            saw_writing = true;
                            std::this_thread::yield();
                            break;
                        }
                        cpu_pause();
                        current_state = slot.state.load(std::memory_order_acquire);
                    }

                    if (current_state == STATE_WRITING) {
                        saw_writing = true;
                        break;
                    }

                    if (current_state == STATE_EMPTY) {
                        if (saw_writing) {
                            retry_needed = true;
                            break; // Re-probe from start_idx if writer was seen
                        }
                        return false; // Key not present in table
                    }

                    if (current_state == STATE_VALID && slot.key.load(std::memory_order_relaxed) == key) {
                        if (slot.state.compare_exchange_strong(current_state, STATE_WRITING, std::memory_order_acquire)) {
                            if (slot.key.load(std::memory_order_relaxed) != key) {
                                slot.state.store(STATE_VALID, std::memory_order_release);
                                break; // Slot was recycled for a different key, advance probe
                            }

                            const uint64_t seq = slot.sequence.load(std::memory_order_relaxed);
                            slot.sequence.store(seq + 1, std::memory_order_release);
                            std::atomic_thread_fence(std::memory_order_release);

                            load_value_words(slot, out_val);
                            slot.key.store(0, std::memory_order_relaxed);

                            std::atomic_thread_fence(std::memory_order_release);
                            slot.sequence.store(seq + 2, std::memory_order_release);
                            const bool next_is_empty =
                                (slots_[(idx + 1) & MASK].state.load(std::memory_order_acquire) == STATE_EMPTY);
                            if (next_is_empty) {
                                slot.state.store(STATE_EMPTY, std::memory_order_release);
                                active_count_.fetch_sub(1, std::memory_order_release);
                                for (size_t step = 1; step <= MAX_PROBES; ++step) {
                                    const size_t prev_idx = (idx - step) & MASK;
                                    uint8_t expected = STATE_TOMBSTONE;
                                    if (!slots_[prev_idx].state.compare_exchange_strong(
                                            expected, STATE_EMPTY, std::memory_order_acq_rel)) {
                                        break;
                                    }
                                    tombstone_count_.fetch_sub(1, std::memory_order_relaxed);
                                }
                            } else {
                                tombstone_count_.fetch_add(1, std::memory_order_relaxed);
                                tombstones_created_.fetch_add(1, std::memory_order_relaxed);
                                slot.state.store(STATE_TOMBSTONE, std::memory_order_release);
                                active_count_.fetch_sub(1, std::memory_order_release);
                            }
                            return true;
                        }
                        continue; // CAS failed, retry this slot
                    }

                    // Slot is tombstone or different key, advance probe
                    break;
                }
                if (retry_needed) break;
            }

            if (retry_needed) {
                cpu_pause();
                continue;
            }
            if (!saw_writing) {
                break;
            }
        }
        return false;
    }

    // Lookup without erasing (with torn read validation)
    bool lookup(uint64_t key, Value& out_val) const noexcept {
        if (key == 0) return false;

        const size_t start_idx = hash_key(key) & MASK;
        constexpr size_t MAX_SLOT_SPINS = 64;
        constexpr size_t MAX_RETRIES = 4;

        for (size_t retry = 0; retry < MAX_RETRIES; ++retry) {
            bool saw_writing = false;
            bool retry_needed = false;

            for (size_t probe = 0; probe < MAX_PROBES; ++probe) {
                const size_t idx = (start_idx + probe) & MASK;
                const Slot& slot = slots_[idx];

                constexpr size_t MAX_TORN_RETRIES = 16;
                size_t torn_retries = 0;

                while (true) {
                    uint8_t current_state = slot.state.load(std::memory_order_acquire);
                    size_t spins = 0;
                    while (current_state == STATE_WRITING) {
                        if (++spins > MAX_SLOT_SPINS) {
                            saw_writing = true;
                            std::this_thread::yield();
                            break;
                        }
                        cpu_pause();
                        current_state = slot.state.load(std::memory_order_acquire);
                    }

                    if (current_state == STATE_WRITING) {
                        saw_writing = true;
                        break;
                    }

                    if (current_state == STATE_EMPTY) {
                        if (saw_writing) {
                            retry_needed = true;
                            break; // Re-probe from start_idx if writer was seen
                        }
                        return false;
                    }

                    if (current_state == STATE_VALID && slot.key.load(std::memory_order_acquire) == key) {
                        const uint64_t seq1 = slot.sequence.load(std::memory_order_acquire);
                        if (seq1 % 2 != 0) {
                            if (++torn_retries > MAX_TORN_RETRIES) {
                                saw_writing = true;
                                break;
                            }
                            cpu_pause();
                            continue; // Writing in progress
                        }

                        std::atomic_thread_fence(std::memory_order_acquire);
                        Value temp_val{};
                        load_value_words(slot, temp_val);
                        std::atomic_thread_fence(std::memory_order_acquire);

                        const uint64_t seq2 = slot.sequence.load(std::memory_order_acquire);
                        if (seq1 == seq2 &&
                            slot.state.load(std::memory_order_acquire) == STATE_VALID &&
                            slot.key.load(std::memory_order_acquire) == key) {
                            out_val = temp_val;
                            return true;
                        }
                        if (++torn_retries > MAX_TORN_RETRIES) {
                            saw_writing = true;
                            break;
                        }
                        continue; // Torn read or slot modified during copy, retry
                    }

                    // Slot is tombstone or different key, advance probe
                    break;
                }
                if (retry_needed) break;
            }

            if (retry_needed) {
                cpu_pause();
                continue;
            }
            if (!saw_writing) {
                break;
            }
        }
        return false;
    }

    // Background eviction for reclaiming stale entries (called strictly from background flush worker)
    template <typename TimestampExtractor>
    size_t evict_stale(uint64_t current_qpc, uint64_t max_age_qpc, TimestampExtractor extractor) noexcept {
        size_t evicted = 0;
        for (size_t i = 0; i < Capacity; ++i) {
            Slot& slot = slots_[i];
            const uint8_t current_state = slot.state.load(std::memory_order_acquire);
            if (current_state == STATE_VALID) {
                const uint64_t seq1 = slot.sequence.load(std::memory_order_acquire);
                if ((seq1 % 2) != 0) {
                    continue; // Writing in progress by a producer, skip slot
                }

                std::atomic_thread_fence(std::memory_order_acquire);
                Value temp_val{};
                load_value_words(slot, temp_val);
                std::atomic_thread_fence(std::memory_order_acquire);

                const uint64_t seq2 = slot.sequence.load(std::memory_order_acquire);
                if (seq1 != seq2 || slot.state.load(std::memory_order_acquire) != STATE_VALID) {
                    continue; // Torn read or slot modified during copy, skip slot
                }

                const uint64_t ts = extractor(temp_val);
                if (current_qpc > ts && (current_qpc - ts) > max_age_qpc) {
                    uint8_t expected_state = STATE_VALID;
                    if (slot.state.compare_exchange_strong(expected_state, STATE_WRITING, std::memory_order_acquire)) {
                        // Verify sequence did not change right before CAS
                        if (slot.sequence.load(std::memory_order_acquire) != seq2) {
                            // Producer updated slot value in between, abort eviction
                            slot.state.store(STATE_VALID, std::memory_order_release);
                            continue;
                        }

                        const uint64_t seq = slot.sequence.load(std::memory_order_relaxed);
                        slot.sequence.store(seq + 1, std::memory_order_release);
                        std::atomic_thread_fence(std::memory_order_release);

                        slot.key.store(0, std::memory_order_relaxed);

                        std::atomic_thread_fence(std::memory_order_release);
                        slot.sequence.store(seq + 2, std::memory_order_release);
                        tombstone_count_.fetch_add(1, std::memory_order_relaxed);
                        tombstones_created_.fetch_add(1, std::memory_order_relaxed);
                        slot.state.store(STATE_TOMBSTONE, std::memory_order_release);
                        active_count_.fetch_sub(1, std::memory_order_release);
                        ++evicted;
                    }
                }
            }
        }
        if (evicted > 0) {
            unpaired_evictions_.fetch_add(evicted, std::memory_order_relaxed);
        }
        return evicted;
    }

    uint64_t insertion_failures() const noexcept { return insertion_failures_.load(std::memory_order_relaxed); }
    uint64_t unpaired_evictions() const noexcept { return unpaired_evictions_.load(std::memory_order_relaxed); }

private:
    static constexpr size_t MASK = Capacity - 1;
    static constexpr size_t MAX_PROBES = (Capacity < 128) ? Capacity : 128;

    static void store_value_words(Slot& slot, const Value& val) noexcept {
        uint64_t tmp[NUM_VALUE_WORDS]{};
        std::memcpy(tmp, &val, sizeof(Value));
        for (size_t i = 0; i < NUM_VALUE_WORDS; ++i) {
            slot.value_words[i].store(tmp[i], std::memory_order_relaxed);
        }
    }

    static void load_value_words(const Slot& slot, Value& out_val) noexcept {
        uint64_t tmp[NUM_VALUE_WORDS]{};
        for (size_t i = 0; i < NUM_VALUE_WORDS; ++i) {
            tmp[i] = slot.value_words[i].load(std::memory_order_relaxed);
        }
        std::memcpy(&out_val, tmp, sizeof(Value));
    }

    // Fast 64-bit splitmix hash
    static constexpr size_t hash_key(uint64_t x) noexcept {
        x ^= x >> 30;
        x *= 0xbf58476d1ce4e5b9ULL;
        x ^= x >> 27;
        x *= 0x94d049bb133111ebULL;
        x ^= x >> 31;
        return static_cast<size_t>(x);
    }

    void maybe_sweep_tombstones() noexcept {
        if (tombstone_count_.load(std::memory_order_relaxed) < (Capacity / 4)) {
            return;
        }
        const uint64_t created = tombstones_created_.load(std::memory_order_relaxed);
        if (active_count_.load(std::memory_order_acquire) == 0) {
            for (size_t i = 0; i < Capacity; ++i) {
                if (active_count_.load(std::memory_order_acquire) != 0) {
                    return;
                }
                uint8_t expected = STATE_TOMBSTONE;
                if (slots_[i].state.compare_exchange_strong(
                        expected, STATE_EMPTY, std::memory_order_acq_rel)) {
                    tombstone_count_.fetch_sub(1, std::memory_order_relaxed);
                }
            }
            last_sweep_tombstones_created_.store(created, std::memory_order_relaxed);
            return;
        }

        // Active-entries path (single-inserter thread): gate on total tombstones created
        // (by both evict_stale() and find_and_erase()) so pinned-active erase churn cannot wedge.
        if ((created - last_sweep_tombstones_created_.load(std::memory_order_relaxed)) < (Capacity / 8)) {
            return;
        }

        // Pass 1: single-pass backward cluster collapse from every STATE_EMPTY slot.
        bool saw_empty = false;
        for (size_t i = 0; i < Capacity; ++i) {
            if (slots_[i].state.load(std::memory_order_acquire) == STATE_EMPTY) {
                saw_empty = true;
                for (size_t step = 1; step <= MAX_PROBES; ++step) {
                    const size_t prev_idx = (i - step) & MASK;
                    uint8_t expected = STATE_TOMBSTONE;
                    if (!slots_[prev_idx].state.compare_exchange_strong(
                            expected, STATE_EMPTY, std::memory_order_acq_rel)) {
                        break;
                    }
                    tombstone_count_.fetch_sub(1, std::memory_order_relaxed);
                }
            }
        }

        // Pass 2: Zero-STATE_EMPTY fallback using a zero-alloc stack bitset.
        // Marks every slot on [home..v] for every currently STATE_VALID entry; aborts cleanly
        // without updating last_sweep_evictions_ if any concurrent mutation is observed.
        if (!saw_empty && active_count_.load(std::memory_order_acquire) < Capacity) {
            constexpr size_t BITSET_WORDS = (Capacity + 63) / 64;
            uint64_t needed[BITSET_WORDS]{};

            for (size_t v = 0; v < Capacity; ++v) {
                const uint8_t st = slots_[v].state.load(std::memory_order_acquire);
                if (st == STATE_WRITING) {
                    return;
                }
                if (st == STATE_EMPTY) {
                    saw_empty = true;
                    continue;
                }
                if (st == STATE_VALID) {
                    const uint64_t k = slots_[v].key.load(std::memory_order_acquire);
                    if (k == 0 || slots_[v].state.load(std::memory_order_acquire) != STATE_VALID) {
                        return;
                    }
                    const size_t home = hash_key(k) & MASK;
                    const size_t dist = (v - home) & MASK;
                    if (dist >= MAX_PROBES) {
                        return;
                    }
                    for (size_t p = 0; p <= dist; ++p) {
                        const size_t idx = (home + p) & MASK;
                        needed[idx >> 6] |= (uint64_t{1} << (idx & 63));
                    }
                }
            }

            for (size_t i = 0; i < Capacity; ++i) {
                if ((needed[i >> 6] & (uint64_t{1} << (i & 63))) != 0) {
                    continue;
                }
                uint8_t expected = STATE_TOMBSTONE;
                if (slots_[i].state.compare_exchange_strong(
                        expected, STATE_EMPTY, std::memory_order_acq_rel)) {
                    tombstone_count_.fetch_sub(1, std::memory_order_relaxed);
                }
            }
        }

        last_sweep_tombstones_created_.store(created, std::memory_order_relaxed);
    }

    std::unique_ptr<Slot[]> slots_;
    alignas(64) std::atomic<uint64_t> insertion_failures_{0};
    alignas(64) std::atomic<uint64_t> unpaired_evictions_{0};
    alignas(64) std::atomic<uint64_t> tombstones_created_{0};
    std::atomic<uint64_t> last_sweep_tombstones_created_{0};
    alignas(64) std::atomic<size_t> active_count_{0};
    std::atomic<size_t> tombstone_count_{0};
};

} // namespace stuttometer
