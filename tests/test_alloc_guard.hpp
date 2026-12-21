#pragma once

#include "test_common.hpp"
#include <new>
#include <cstdlib>
#if defined(_WIN32)
#include <malloc.h>
#endif

// Shared global allocation-guard overrides for single-TU hot-path test binaries.
// Include from at most one translation unit per executable.
inline thread_local bool g_disallow_allocations = false;
inline thread_local bool g_allocation_detected = false;

inline void* test_alloc_guard_malloc(size_t size) {
    if (g_disallow_allocations) {
        g_allocation_detected = true;
    }
    const size_t alloc_size = (size == 0) ? 1 : size;
    return std::malloc(alloc_size);
}

#if defined(__cpp_aligned_new)
inline void* test_alloc_guard_aligned_malloc(size_t size, size_t alignment) noexcept {
    if (g_disallow_allocations) {
        g_allocation_detected = true;
    }
    const size_t alloc_size = (size == 0) ? 1 : size;
#if defined(_WIN32)
    return _aligned_malloc(alloc_size, alignment);
#else
    return std::aligned_alloc(alignment, alloc_size);
#endif
}

inline void test_alloc_guard_aligned_free(void* p) noexcept {
#if defined(_WIN32)
    _aligned_free(p);
#else
    std::free(p);
#endif
}
#endif

void* operator new(size_t size) {
    void* p = test_alloc_guard_malloc(size);
    if (!p) throw std::bad_alloc();
    return p;
}

void operator delete(void* p) noexcept {
    std::free(p);
}

void operator delete(void* p, size_t) noexcept {
    std::free(p);
}

void* operator new[](size_t size) {
    void* p = test_alloc_guard_malloc(size);
    if (!p) throw std::bad_alloc();
    return p;
}

void operator delete[](void* p) noexcept {
    std::free(p);
}

void operator delete[](void* p, size_t) noexcept {
    std::free(p);
}

void* operator new(size_t size, const std::nothrow_t&) noexcept {
    return test_alloc_guard_malloc(size);
}

void operator delete(void* p, const std::nothrow_t&) noexcept {
    std::free(p);
}

void* operator new[](size_t size, const std::nothrow_t&) noexcept {
    return test_alloc_guard_malloc(size);
}

void operator delete[](void* p, const std::nothrow_t&) noexcept {
    std::free(p);
}

#if defined(__cpp_aligned_new)
void* operator new(size_t size, std::align_val_t al) {
    void* p = test_alloc_guard_aligned_malloc(size, static_cast<size_t>(al));
    if (!p) throw std::bad_alloc();
    return p;
}

void operator delete(void* p, std::align_val_t) noexcept {
    test_alloc_guard_aligned_free(p);
}

void operator delete(void* p, size_t, std::align_val_t) noexcept {
    test_alloc_guard_aligned_free(p);
}

void* operator new[](size_t size, std::align_val_t al) {
    void* p = test_alloc_guard_aligned_malloc(size, static_cast<size_t>(al));
    if (!p) throw std::bad_alloc();
    return p;
}

void operator delete[](void* p, std::align_val_t) noexcept {
    test_alloc_guard_aligned_free(p);
}

void operator delete[](void* p, size_t, std::align_val_t) noexcept {
    test_alloc_guard_aligned_free(p);
}

void* operator new(size_t size, std::align_val_t al, const std::nothrow_t&) noexcept {
    return test_alloc_guard_aligned_malloc(size, static_cast<size_t>(al));
}

void operator delete(void* p, std::align_val_t, const std::nothrow_t&) noexcept {
    test_alloc_guard_aligned_free(p);
}

void* operator new[](size_t size, std::align_val_t al, const std::nothrow_t&) noexcept {
    return test_alloc_guard_aligned_malloc(size, static_cast<size_t>(al));
}

void operator delete[](void* p, std::align_val_t, const std::nothrow_t&) noexcept {
    test_alloc_guard_aligned_free(p);
}
#endif

namespace stuttometer::test {

struct ScopedNoAllocGuard {
    bool prev_disallow;
    bool prev_detected;

    ScopedNoAllocGuard() noexcept
        : prev_disallow(g_disallow_allocations), prev_detected(g_allocation_detected) {
        g_allocation_detected = false;
        g_disallow_allocations = true;
    }

    ~ScopedNoAllocGuard() noexcept {
        g_disallow_allocations = prev_disallow;
        g_allocation_detected = prev_detected;
    }

    ScopedNoAllocGuard(const ScopedNoAllocGuard&) = delete;
    ScopedNoAllocGuard& operator=(const ScopedNoAllocGuard&) = delete;

    [[nodiscard]] bool detected() const noexcept {
        return g_allocation_detected;
    }
};

inline void verify_alloc_guard_active() {
    {
        ScopedNoAllocGuard guard;
        void* volatile probe = ::operator new(32);
        ::operator delete(probe);
        STUTTO_ASSERT(guard.detected());
    }
#if defined(__cpp_aligned_new)
    {
        ScopedNoAllocGuard guard;
        void* volatile probe = ::operator new(64, std::align_val_t{64});
        ::operator delete(probe, std::align_val_t{64});
        STUTTO_ASSERT(guard.detected());
    }
#endif
}

} // namespace stuttometer::test
