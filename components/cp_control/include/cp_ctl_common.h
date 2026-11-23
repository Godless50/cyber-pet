/*
 * cp_control common helpers: wrap-safe time arithmetic, clamps and the fixed-size event queue.
 *
 * Time convention for the whole component: every function receives "now" as a uint32_t millisecond
 * uptime that wraps at 2^32 (49.7 days). Durations are always computed with unsigned subtraction
 * (cp_elapsed), never by comparing absolute timestamps, so the wrap is invisible as long as a single
 * measured interval stays below 2^31 ms. State machines latch their results (e.g. "heartbeat lost")
 * so an interval that has been stale for longer than that does not matter.
 *
 * Pure C99: no platform headers, no globals, no dynamic memory.
 */
#ifndef CP_CTL_COMMON_H
#define CP_CTL_COMMON_H

#include <stdbool.h>
#include <stdint.h>

#include "cp_proto.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Milliseconds elapsed from 'since' to 'now', correct across the 2^32 wrap. */
static inline uint32_t cp_elapsed(uint32_t now, uint32_t since)
{
    return (uint32_t)(now - since);
}

static inline int32_t cp_clamp_i32(int32_t v, int32_t lo, int32_t hi)
{
    return v < lo ? lo : (v > hi ? hi : v);
}

static inline float cp_clamp_f(float v, float lo, float hi)
{
    return v < lo ? lo : (v > hi ? hi : v);
}

static inline float cp_absf(float v)
{
    return v < 0.0f ? -v : v;
}

static inline int32_t cp_abs_i32(int32_t v)
{
    return v < 0 ? -v : v;
}

static inline int32_t cp_sign_i32(int32_t v)
{
    return (v > 0) - (v < 0);
}

/* Round a float to the nearest int32 (half away from zero). Caller guarantees the range. */
static inline int32_t cp_round_f(float v)
{
    return (int32_t)(v < 0.0f ? v - 0.5f : v + 0.5f);
}

/*
 * Fixed-period scheduler on a time grid (e.g. the 20 ms ESC pulse). *next_ms is the next boundary.
 * Returns true when it is due (now >= *next_ms) and advances it by exactly period_ms, so the long-term
 * period equals period_ms even with tick jitter. When more than max_late_ms behind (stall), it resyncs
 * to now + period_ms instead of bursting.
 */
bool cp_period_due(uint32_t *next_ms, uint32_t now_ms, uint32_t period_ms, uint32_t max_late_ms);

/* ---- Event queue (single producer = control logic, single consumer = the same control task) ---- */

#define CP_EVQ_CAPACITY 32u

typedef struct {
    cp_event_t items[CP_EVQ_CAPACITY];
    uint8_t head;      /* index of the oldest item */
    uint8_t count;     /* number of queued items */
    uint32_t dropped;  /* events lost because the queue was full (newest is dropped) */
} cp_evq_t;

void cp_evq_init(cp_evq_t *q);
/* Appends an event. Returns false (and counts a drop) when the queue is full. */
bool cp_evq_push(cp_evq_t *q, uint32_t now_ms, uint8_t event_id, int32_t arg);
/* Removes the oldest event into *out. Returns false when empty. */
bool cp_evq_pop(cp_evq_t *q, cp_event_t *out);

#ifdef __cplusplus
}
#endif

#endif /* CP_CTL_COMMON_H */
