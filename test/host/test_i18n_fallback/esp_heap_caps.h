// Host-test shim: heap_caps on the C heap.
#pragma once

#include <cstddef>
#include <cstdlib>

#define MALLOC_CAP_SPIRAM (1 << 10)
#define MALLOC_CAP_8BIT (1 << 2)

inline void* heap_caps_malloc(size_t size, unsigned) { return std::malloc(size); }
inline void heap_caps_free(void* p) { std::free(p); }
/// Reports 0 bytes, so a release hook zeroizes nothing before it frees.
inline size_t heap_caps_get_allocated_size(void*) { return 0; }
