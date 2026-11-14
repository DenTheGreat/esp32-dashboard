#pragma once
/* soak.c's heap_caps: MALLOC_CAP_SPIRAM goes straight to "PSRAM" (the host heap), anything else through the
 * modelled malloc; the heap queries report the modelled internal RAM, so READY shows the model's numbers. */
#include <stddef.h>
#define MALLOC_CAP_SPIRAM 0
#define MALLOC_CAP_INTERNAL 1
void *soak_heap_caps_malloc(size_t n, unsigned caps);
size_t soak_internal_free(void);
size_t soak_internal_largest(void);
size_t soak_internal_min(void);
void heap_caps_malloc_extmem_enable(size_t limit);
static inline void *heap_caps_malloc(size_t n, unsigned caps) { return soak_heap_caps_malloc(n, caps); }
static inline size_t heap_caps_get_free_size(unsigned caps) { return caps == MALLOC_CAP_INTERNAL ? soak_internal_free() : 6000000; }
static inline size_t heap_caps_get_largest_free_block(unsigned caps) { (void)caps; return soak_internal_largest(); }
static inline size_t heap_caps_get_minimum_free_size(unsigned caps) { (void)caps; return soak_internal_min(); }
