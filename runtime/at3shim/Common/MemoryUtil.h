/* Stand-in for PPSSPP's Common/MemoryUtil.h (only the aligned allocator at3_standalone uses). */
#pragma once
#include <cstdlib>
#ifdef _WIN32
#include <malloc.h>
#endif

inline void *AllocateAlignedMemory(size_t size, size_t alignment) {
#ifdef _WIN32
    return _aligned_malloc(size, alignment);
#else
#ifdef __3DS__
    uintptr_t raw = (uintptr_t)malloc(size + alignment + sizeof(void *));
    if (!raw) return nullptr;
    uintptr_t aligned = (raw + sizeof(void *) + alignment - 1) & ~(uintptr_t)(alignment - 1);
    ((void **)aligned)[-1] = (void *)raw;
    return (void *)aligned;
#else
    void *p = nullptr;
    return posix_memalign(&p, alignment, size) == 0 ? p : nullptr;
#endif
#endif
}

inline void FreeAlignedMemory(void *p) {
#ifdef _WIN32
    _aligned_free(p);
#else
#ifdef __3DS__
    if (p) free(((void **)p)[-1]);
#else
    free(p);
#endif
#endif
}
