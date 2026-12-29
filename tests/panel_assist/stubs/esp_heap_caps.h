#pragma once
#include <cstdlib>
#define MALLOC_CAP_SPIRAM 1
#define MALLOC_CAP_8BIT 2
#define MALLOC_CAP_INTERNAL 4
inline void* heap_caps_malloc(size_t n, uint32_t) { return std::malloc(n); }
inline void* heap_caps_calloc(size_t n, size_t size, uint32_t) { return std::calloc(n, size); }
inline void heap_caps_free(void* p) { std::free(p); }
inline size_t heap_caps_get_free_size(uint32_t) { return 100000; }
