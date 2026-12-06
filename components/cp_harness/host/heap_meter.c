#include "heap_meter.h"

#include <stdlib.h>
#include <string.h>

#include "cJSON.h"

typedef union {
    size_t size;
    long double ld; /* C99 has no max_align_t: cover the strictest standard alignments */
    long long ll;
    void *p;
} block_hdr_t;

static size_t s_current;
static size_t s_peak;
static size_t s_live;
static size_t s_fail_countdown;

static void *meter_malloc(size_t n)
{
    block_hdr_t *h;
    if (s_fail_countdown > 0) {
        if (--s_fail_countdown == 0) {
            return NULL;
        }
    }
    h = (block_hdr_t *)malloc(sizeof(block_hdr_t) + n);
    if (h == NULL) {
        return NULL;
    }
    h->size = n;
    s_current += n;
    s_live++;
    if (s_current > s_peak) {
        s_peak = s_current;
    }
    return h + 1;
}

static void meter_free(void *p)
{
    block_hdr_t *h;
    if (p == NULL) {
        return;
    }
    h = (block_hdr_t *)p - 1;
    s_current -= h->size;
    s_live--;
    free(h);
}

void heap_meter_install(void)
{
    cJSON_Hooks hooks;
    hooks.malloc_fn = meter_malloc;
    hooks.free_fn = meter_free;
    cJSON_InitHooks(&hooks);
}

void heap_meter_reset_peak(void)
{
    s_peak = s_current;
}

size_t heap_meter_current(void)
{
    return s_current;
}

size_t heap_meter_peak(void)
{
    return s_peak;
}

size_t heap_meter_live_blocks(void)
{
    return s_live;
}

void heap_meter_fail_after(size_t n)
{
    s_fail_countdown = n;
}
