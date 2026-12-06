#include "cp_ctl_common.h"

#include <stddef.h>

bool cp_period_due(uint32_t *next_ms, uint32_t now_ms, uint32_t period_ms, uint32_t max_late_ms)
{
    uint32_t late = cp_elapsed(now_ms, *next_ms);
    if (late >= 0x80000000u) {
        return false; /* boundary still in the future */
    }
    if (late > max_late_ms) {
        *next_ms = now_ms + period_ms;
    } else {
        *next_ms += period_ms;
    }
    return true;
}

void cp_evq_init(cp_evq_t *q)
{
    q->head = 0;
    q->count = 0;
    q->dropped = 0;
}

bool cp_evq_push(cp_evq_t *q, uint32_t now_ms, uint8_t event_id, int32_t arg)
{
    if (q == NULL) {
        return false;
    }
    if (q->count >= CP_EVQ_CAPACITY) {
        q->dropped++;
        return false;
    }
    uint8_t idx = (uint8_t)((q->head + q->count) % CP_EVQ_CAPACITY);
    q->items[idx].uptime_ms = now_ms;
    q->items[idx].event_id = event_id;
    q->items[idx].arg = arg;
    q->count++;
    return true;
}

bool cp_evq_pop(cp_evq_t *q, cp_event_t *out)
{
    if (q == NULL || out == NULL || q->count == 0) {
        return false;
    }
    *out = q->items[q->head];
    q->head = (uint8_t)((q->head + 1u) % CP_EVQ_CAPACITY);
    q->count--;
    return true;
}
