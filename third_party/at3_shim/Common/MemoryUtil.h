/* Shim: aligned allocation for at3_standalone. */
#pragma once
#include <stdlib.h>
#if defined(__vita__)
#include <malloc.h>
#endif
static inline void *AllocateAlignedMemory(size_t size, size_t align) {
    void *p = NULL;
#if defined(_WIN32)
    p = _aligned_malloc(size ? size : 1, align);
#elif defined(__vita__)
    p = memalign(align, size ? size : 1);
#else
    if (posix_memalign(&p, align, size ? size : 1)) p = NULL;
#endif
    return p;
}
static inline void FreeAlignedMemory(void *p) {
#if defined(_WIN32)
    _aligned_free(p);
#else
    free(p);
#endif
}
