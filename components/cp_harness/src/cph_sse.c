#include <string.h>

#include "cph_sse.h"

void cph_sse_init(cph_sse_t *p, cph_sse_cb cb, void *user)
{
    memset(p, 0, sizeof(*p));
    p->cb = cb;
    p->user = user;
    p->line_empty = true;
}

static void reset_event(cph_sse_t *p)
{
    p->event_len = 0;
    p->event[0] = '\0';
    p->data_len = 0;
    p->data[0] = '\0';
    p->has_data = false;
}

static void reset_line(cph_sse_t *p)
{
    p->in_value = false;
    p->skip_space = false;
    p->line_empty = true;
    p->field_len = 0;
    p->field[0] = '\0';
    p->field_overflow = false;
    p->target = 0;
    p->data_line_started = false;
}

static void select_target(cph_sse_t *p)
{
    p->target = 0;
    if (p->field_overflow) {
        return;
    }
    if (strcmp(p->field, "event") == 0) {
        p->target = 1;
        p->event_len = 0; /* the last event field wins */
        p->event[0] = '\0';
    } else if (strcmp(p->field, "data") == 0) {
        p->target = 2;
        if (p->has_data) {
            /* a further data line: separated by '\n' */
            if (p->data_len >= CPH_SSE_DATA_MAX) {
                p->status = CPH_SSE_OVERFLOW;
                return;
            }
            p->data[p->data_len++] = '\n';
            p->data[p->data_len] = '\0';
        }
        p->has_data = true;
    }
    /* id, retry, unknown fields: ignored */
}

static void end_of_line(cph_sse_t *p)
{
    if (p->line_empty) {
        /* blank line: dispatch */
        if (p->has_data) {
            p->events++;
            if (!p->cb(p->user, p->event, p->data, p->data_len)) {
                p->status = CPH_SSE_ABORTED;
            }
        }
        reset_event(p);
        reset_line(p);
        return;
    }
    if (!p->in_value) {
        /* a line with a field name but no ':' -> the whole line is the field name, value "" */
        if (p->field[0] != ':' || p->field_len == 0) {
            select_target(p);
        }
    }
    reset_line(p);
}

bool cph_sse_feed(cph_sse_t *p, const char *bytes, size_t len)
{
    size_t i;
    for (i = 0; i < len && p->status == CPH_SSE_OK; i++) {
        char c = bytes[i];
        if (c == '\n' && p->last_cr) {
            p->last_cr = false; /* LF of a CRLF pair: the line already ended */
            continue;
        }
        p->last_cr = false;
        if (c == '\r' || c == '\n') {
            p->last_cr = c == '\r';
            end_of_line(p);
            continue;
        }
        if (p->line_empty && c == ':') {
            /* comment line: consume until end of line */
            p->line_empty = false;
            p->in_value = true;
            p->target = 0;
            p->field[0] = ':';
            p->field_len = 1;
            continue;
        }
        p->line_empty = false;
        if (!p->in_value) {
            if (c == ':') {
                p->field[p->field_len] = '\0';
                p->in_value = true;
                p->skip_space = true;
                select_target(p);
                continue;
            }
            if (p->field_len < CPH_SSE_FIELD_MAX) {
                p->field[p->field_len++] = c;
                p->field[p->field_len] = '\0';
            } else {
                p->field_overflow = true;
            }
            continue;
        }
        if (p->skip_space) {
            p->skip_space = false;
            if (c == ' ') {
                continue;
            }
        }
        if (p->target == 1) {
            if (p->event_len >= CPH_SSE_EVENT_NAME_MAX) {
                p->status = CPH_SSE_OVERFLOW;
                break;
            }
            p->event[p->event_len++] = c;
            p->event[p->event_len] = '\0';
        } else if (p->target == 2) {
            if (p->data_len >= CPH_SSE_DATA_MAX) {
                p->status = CPH_SSE_OVERFLOW;
                break;
            }
            p->data[p->data_len++] = c;
            p->data[p->data_len] = '\0';
        }
    }
    return p->status == CPH_SSE_OK;
}

bool cph_sse_finish(cph_sse_t *p)
{
    bool clean;
    if (p->status != CPH_SSE_OK) {
        return false;
    }
    if (!p->line_empty) {
        end_of_line(p);
    }
    clean = !p->has_data;
    reset_event(p);
    reset_line(p);
    return clean;
}
