#pragma once
#include <stdlib.h>
#define MALLOC_CAP_SPIRAM 0
#define MALLOC_CAP_INTERNAL 1
/* SIM_NO_CACHE=1 makes the 8-slot cover cache allocation (8 x 128x128x2) fail, to test cache-off. */
static inline void *heap_caps_malloc(size_t n, unsigned caps)
{
    (void)caps;
    if (n == 8u * 128 * 128 * 2 && getenv("SIM_NO_CACHE")) return NULL;
    return malloc(n);
}
/* READY's heap fields: fixed made-up numbers on the host. */
extern size_t sim_internal_free; /* sim2.c: 40000 unless a test sets it */
static inline size_t heap_caps_get_free_size(unsigned caps) { return caps == MALLOC_CAP_INTERNAL ? sim_internal_free : 7000000; }
static inline size_t heap_caps_get_largest_free_block(unsigned caps) { (void)caps; return 30000; }
static inline size_t heap_caps_get_minimum_free_size(unsigned caps) { (void)caps; return 35000; }
