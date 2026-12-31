#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <memory>
#include <type_traits>

namespace stuttometer::internal {

// Single-writer, multi-reader wait-free N-way set-associative seqlock table using
// Boehm C++20 std::atomic<uint64_t> payload words.
// - Zero heap allocations after construction, zero locks, zero Win32 calls, zero C++20 data races.
// - Writer (e.g. user_consumer_thread_) uses LRU replacement within each bucket; no background
//   eviction thread is required.
// - Readers (e.g. CorrelationEngine on worker/main threads) are strictly wait-free with bounded retries.
template <typename Value, size_t Capacity, size_t Ways = 4>
class WaitFreeSeqlockTable {
    static_assert(Capacity > 0 && (Capacity & (Capacity - 1)) == 0, "Capacity must be a non-zero power of 2");
    static_assert(Ways > 0 && (Ways & (Ways - 1)) == 0 && Capacity >= Ways, "Ways must be a power of 2 <= Capacity");
    static_assert(std::is_trivially_copyable_v<Value>, "Value must be trivially copyable");
    static_assert((sizeof(Value) % sizeof(uint64_t)) == 0, "sizeof(Value) must be a multiple of 8 bytes");
    static_assert(std::atomic<uint64_t>::is_always_lock_free, "WaitFreeSeqlockTable requires lock-free 64-bit atomics");

public:
    WaitFreeSeqlockTable()
        : buckets_(std::make_unique<Bucket[]>(NUM_BUCKETS))
    {
        clear();
    }

    ~WaitFreeSeqlockTable() = default;

    WaitFreeSeqlockTable(const WaitFreeSeqlockTable&) = delete;
    WaitFreeSeqlockTable& operator=(const WaitFreeSeqlockTable&) = delete;

    // Post-quiescence reset (must not run concurrently with insert() or lookup()).
    void clear() noexcept {
        for (size_t b = 0; b < NUM_BUCKETS; ++b) {
            for (size_t w = 0; w < Ways; ++w) {
                Slot& slot = buckets_[b].slots[w];
                slot.sequence.store(0, std::memory_order_relaxed);
                slot.key.store(0, std::memory_order_relaxed);
                for (size_t k = 0; k < NUM_WORDS; ++k) {
                    slot.words[k].store(0, std::memory_order_relaxed);
                }
                buckets_[b].stamps[w] = 0;
            }
        }
        clock_ = 0;
        insertion_failures_.store(0, std::memory_order_relaxed);
    }

    // Single-writer insert/update with LRU eviction on bucket collision.
    bool insert(uint64_t key, const Value& val) noexcept {
        if (key == 0) {
            insertion_failures_.fetch_add(1, std::memory_order_relaxed);
            return false;
        }

        Bucket& bucket = buckets_[hash_key(key) & BUCKET_MASK];
        size_t empty_way = Ways;
        size_t oldest_way = 0;
        uint64_t oldest_stamp = std::numeric_limits<uint64_t>::max();
        size_t target_way = Ways;

        for (size_t w = 0; w < Ways; ++w) {
            const uint64_t k = bucket.slots[w].key.load(std::memory_order_relaxed);
            if (k == key) {
                target_way = w;
                break;
            }
            if (k == 0) {
                if (empty_way == Ways) {
                    empty_way = w;
                }
            } else if (bucket.stamps[w] < oldest_stamp) {
                oldest_stamp = bucket.stamps[w];
                oldest_way = w;
            }
        }

        if (target_way == Ways) {
            target_way = (empty_way < Ways) ? empty_way : oldest_way;
        }

        uint64_t tmp[NUM_WORDS];
        std::memcpy(tmp, &val, sizeof(Value));

        Slot& slot = bucket.slots[target_way];
        const uint64_t seq = slot.sequence.load(std::memory_order_relaxed);
        slot.sequence.store(seq + 1, std::memory_order_release); // odd = write in progress
        std::atomic_thread_fence(std::memory_order_release);

        slot.key.store(key, std::memory_order_relaxed);
        for (size_t k = 0; k < NUM_WORDS; ++k) {
            slot.words[k].store(tmp[k], std::memory_order_relaxed);
        }

        slot.sequence.store(seq + 2, std::memory_order_release); // even = published
        bucket.stamps[target_way] = ++clock_;
        return true;
    }

    // Strictly wait-free multi-reader lookup with Boehm C++20 seqlock validation.
    [[nodiscard]] bool lookup(uint64_t key, Value& out_val) const noexcept {
        if (key == 0) {
            return false;
        }

        const Bucket& bucket = buckets_[hash_key(key) & BUCKET_MASK];
        constexpr size_t MAX_READ_RETRIES = 4;
        uint64_t tmp[NUM_WORDS];

        for (size_t w = 0; w < Ways; ++w) {
            const Slot& slot = bucket.slots[w];
            for (size_t attempt = 0; attempt < MAX_READ_RETRIES; ++attempt) {
                const uint64_t seq1 = slot.sequence.load(std::memory_order_acquire);
                if ((seq1 & 1ULL) != 0) {
                    continue;
                }
                const uint64_t slot_key = slot.key.load(std::memory_order_relaxed);
                if (slot_key != key) {
                    // Confirm key mismatch was not observed mid-overwrite of this slot
                    std::atomic_thread_fence(std::memory_order_acquire);
                    if (slot.sequence.load(std::memory_order_acquire) == seq1) {
                        break; // Stable mismatch; advance to next way
                    }
                    continue;
                }

                for (size_t k = 0; k < NUM_WORDS; ++k) {
                    tmp[k] = slot.words[k].load(std::memory_order_relaxed);
                }
                std::atomic_thread_fence(std::memory_order_acquire);

                const uint64_t seq2 = slot.sequence.load(std::memory_order_acquire);
                if (seq1 == seq2) {
                    std::memcpy(&out_val, tmp, sizeof(Value));
                    return true;
                }
            }
        }
        return false;
    }

    [[nodiscard]] uint64_t insertion_failures() const noexcept {
        return insertion_failures_.load(std::memory_order_relaxed);
    }

private:
    static constexpr size_t NUM_WORDS = sizeof(Value) / sizeof(uint64_t);
    static constexpr size_t NUM_BUCKETS = Capacity / Ways;
    static constexpr size_t BUCKET_MASK = NUM_BUCKETS - 1;

    struct alignas(64) Slot {
        std::atomic<uint64_t> sequence{0};
        std::atomic<uint64_t> key{0};
        std::atomic<uint64_t> words[NUM_WORDS]{};
    };

    struct Bucket {
        Slot slots[Ways]{};
        uint64_t stamps[Ways]{}; // Writer-only LRU timestamps
    };

    static constexpr size_t hash_key(uint64_t x) noexcept {
        x ^= x >> 30;
        x *= 0xbf58476d1ce4e5b9ULL;
        x ^= x >> 27;
        x *= 0x94d049bb133111ebULL;
        x ^= x >> 31;
        return static_cast<size_t>(x);
    }

    std::unique_ptr<Bucket[]> buckets_;
    uint64_t clock_{0};
    std::atomic<uint64_t> insertion_failures_{0};
};

} // namespace stuttometer::internal
