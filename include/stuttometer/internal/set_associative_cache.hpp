#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <memory>
#include <type_traits>

namespace stuttometer::internal {

// Single-threaded, zero-allocation N-way set-associative cache with LRU eviction on bucket collision.
// Designed for kernel ETW consumer-only maps (tid_to_pid_, in_flight_threads_) where removing
// background evict_stale() eliminates cross-thread sharing, atomics, seqlocks, and tombstones.
template <typename Value, size_t Capacity, size_t Ways = 8>
class SetAssociativeCache {
    static_assert((Capacity & (Capacity - 1)) == 0, "Capacity must be a power of 2");
    static_assert((Ways & (Ways - 1)) == 0, "Ways must be a power of 2");
    static_assert(Ways > 0 && Capacity >= Ways, "Capacity must be >= Ways");
    static_assert(std::is_trivially_copyable_v<Value>, "Value must be trivially copyable");

public:
    SetAssociativeCache()
        : buckets_(std::make_unique<Bucket[]>(NUM_BUCKETS))
    {
        clear();
    }

    ~SetAssociativeCache() = default;

    SetAssociativeCache(const SetAssociativeCache&) = delete;
    SetAssociativeCache& operator=(const SetAssociativeCache&) = delete;

    void clear() noexcept {
        for (size_t b = 0; b < NUM_BUCKETS; ++b) {
            for (size_t w = 0; w < Ways; ++w) {
                buckets_[b].keys[w] = 0;
                buckets_[b].stamps[w] = 0;
            }
            std::memset(buckets_[b].values, 0, sizeof(buckets_[b].values));
        }
        clock_ = 0;
        lru_evictions_.store(0, std::memory_order_relaxed);
        insertion_failures_.store(0, std::memory_order_relaxed);
    }

    bool insert(uint64_t key, const Value& val) noexcept {
        if (key == 0) {
            insertion_failures_.store(
                insertion_failures_.load(std::memory_order_relaxed) + 1,
                std::memory_order_relaxed);
            return false;
        }

        Bucket& bucket = buckets_[hash_key(key) & BUCKET_MASK];
        size_t empty_way = Ways;
        size_t oldest_way = 0;
        uint64_t oldest_stamp = std::numeric_limits<uint64_t>::max();

        for (size_t w = 0; w < Ways; ++w) {
            const uint64_t k = bucket.keys[w];
            if (k == key) {
                bucket.values[w] = val;
                bucket.stamps[w] = ++clock_;
                return true;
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

        const size_t target_way = (empty_way < Ways) ? empty_way : oldest_way;
        if (empty_way == Ways && bucket.keys[target_way] != 0) {
            lru_evictions_.store(
                lru_evictions_.load(std::memory_order_relaxed) + 1,
                std::memory_order_relaxed);
        }
        bucket.keys[target_way] = key;
        bucket.values[target_way] = val;
        bucket.stamps[target_way] = ++clock_;
        return true;
    }

    bool lookup(uint64_t key, Value& out_val) noexcept {
        if (key == 0) {
            return false;
        }

        Bucket& bucket = buckets_[hash_key(key) & BUCKET_MASK];
        for (size_t w = 0; w < Ways; ++w) {
            if (bucket.keys[w] == key) {
                out_val = bucket.values[w];
                bucket.stamps[w] = ++clock_;
                return true;
            }
        }
        return false;
    }

    // Const read-only lookup without mutating LRU timestamps (for test inspectors).
    bool peek(uint64_t key, Value& out_val) const noexcept {
        if (key == 0) {
            return false;
        }

        const Bucket& bucket = buckets_[hash_key(key) & BUCKET_MASK];
        for (size_t w = 0; w < Ways; ++w) {
            if (bucket.keys[w] == key) {
                out_val = bucket.values[w];
                return true;
            }
        }
        return false;
    }

    // Single-threaded in-place update or insert with LRU eviction on miss (bounded by Ways).
    template <typename UpdaterFn>
    bool upsert(uint64_t key, const Value& default_val, UpdaterFn&& updater) noexcept {
        if (key == 0) {
            insertion_failures_.store(
                insertion_failures_.load(std::memory_order_relaxed) + 1,
                std::memory_order_relaxed);
            return false;
        }

        Bucket& bucket = buckets_[hash_key(key) & BUCKET_MASK];
        size_t empty_way = Ways;
        size_t oldest_way = 0;
        uint64_t oldest_stamp = std::numeric_limits<uint64_t>::max();

        for (size_t w = 0; w < Ways; ++w) {
            const uint64_t k = bucket.keys[w];
            if (k == key) {
                updater(bucket.values[w]);
                bucket.stamps[w] = ++clock_;
                return true;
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

        const size_t target_way = (empty_way < Ways) ? empty_way : oldest_way;
        if (empty_way == Ways && bucket.keys[target_way] != 0) {
            lru_evictions_.store(
                lru_evictions_.load(std::memory_order_relaxed) + 1,
                std::memory_order_relaxed);
        }
        bucket.keys[target_way] = key;
        bucket.values[target_way] = default_val;
        updater(bucket.values[target_way]);
        bucket.stamps[target_way] = ++clock_;
        return true;
    }

    // Single-threaded predicate-based erasure (returns number of entries erased).
    template <typename PredFn>
    size_t erase_if(PredFn&& pred) noexcept {
        size_t erased = 0;
        for (size_t b = 0; b < NUM_BUCKETS; ++b) {
            Bucket& bucket = buckets_[b];
            for (size_t w = 0; w < Ways; ++w) {
                if (bucket.keys[w] != 0 && pred(bucket.values[w])) {
                    bucket.keys[w] = 0;
                    bucket.stamps[w] = 0;
                    ++erased;
                }
            }
        }
        return erased;
    }

    // Single-threaded / post-quiescence visitor over all occupied entries: fn(uint64_t key, Value& val).
    template <typename Fn>
    void for_each(Fn&& fn) noexcept {
        for (size_t b = 0; b < NUM_BUCKETS; ++b) {
            Bucket& bucket = buckets_[b];
            for (size_t w = 0; w < Ways; ++w) {
                if (bucket.keys[w] != 0) {
                    fn(bucket.keys[w], bucket.values[w]);
                }
            }
        }
    }

    bool find_and_erase(uint64_t key, Value& out_val) noexcept {
        if (key == 0) {
            return false;
        }

        Bucket& bucket = buckets_[hash_key(key) & BUCKET_MASK];
        for (size_t w = 0; w < Ways; ++w) {
            if (bucket.keys[w] == key) {
                out_val = bucket.values[w];
                bucket.keys[w] = 0;
                bucket.stamps[w] = 0;
                return true;
            }
        }
        return false;
    }

    [[nodiscard]] uint64_t lru_evictions() const noexcept {
        return lru_evictions_.load(std::memory_order_relaxed);
    }
    [[nodiscard]] uint64_t insertion_failures() const noexcept {
        return insertion_failures_.load(std::memory_order_relaxed);
    }

private:
    static constexpr size_t NUM_BUCKETS = Capacity / Ways;
    static constexpr size_t BUCKET_MASK = NUM_BUCKETS - 1;

    struct alignas(64) Bucket {
        uint64_t keys[Ways]{};
        uint64_t stamps[Ways]{};
        Value values[Ways]{};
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
    std::atomic<uint64_t> lru_evictions_{0};
    std::atomic<uint64_t> insertion_failures_{0};
};

} // namespace stuttometer::internal
