#pragma once

#include <stddef.h>
#include "esp_heap_caps.h"

static inline void* lv_psram_malloc(size_t s) {
    void* p = heap_caps_malloc(s, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    return p ? p : heap_caps_malloc(s, MALLOC_CAP_8BIT);
}

static inline void* lv_psram_realloc(void* p, size_t s) {
    void* r = heap_caps_realloc(p, s, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    return r ? r : heap_caps_realloc(p, s, MALLOC_CAP_8BIT);
}

static inline void lv_psram_free(void* p) {
    heap_caps_free(p);
}

#undef LV_MEM_CUSTOM_ALLOC
#undef LV_MEM_CUSTOM_FREE
#undef LV_MEM_CUSTOM_REALLOC
#define LV_MEM_CUSTOM_ALLOC(s)      lv_psram_malloc(s)
#define LV_MEM_CUSTOM_FREE(p)       lv_psram_free(p)
#define LV_MEM_CUSTOM_REALLOC(p, s) lv_psram_realloc((p), (s))
