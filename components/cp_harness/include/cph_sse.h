/*
 * Incremental Server-Sent Events parser (HTML "event stream interpretation"): fed from a transport's
 * on_chunk callback with arbitrary chunk boundaries (inside a UTF-8 sequence, inside CRLF, inside a
 * field name). Handles `event:` / `data:` (multi-line data joined with '\n') / comments (`:`) / `id:` /
 * `retry:` (ignored) / blank-line dispatch, line ends CR, LF and CRLF. Bounded: an event name longer
 * than CPH_SSE_EVENT_NAME_MAX or data longer than CPH_SSE_DATA_MAX puts the parser into a sticky error
 * state (cph_sse_feed returns false). No allocation: everything lives in the struct.
 */
#ifndef CPH_SSE_H
#define CPH_SSE_H

#include "cph_types.h"

#ifdef __cplusplus
extern "C" {
#endif

#define CPH_SSE_EVENT_NAME_MAX 63u
#define CPH_SSE_DATA_MAX 16384u
#define CPH_SSE_FIELD_MAX 15u

typedef enum { CPH_SSE_OK = 0, CPH_SSE_OVERFLOW = 1, CPH_SSE_ABORTED = 2 } cph_sse_status_t;

/* Called for every dispatched event. event is "" when no event field was given ("message" per spec).
 * data is NUL-terminated (data_len excludes it). Return false to abort parsing. */
typedef bool (*cph_sse_cb)(void *user, const char *event, const char *data, size_t data_len);

typedef struct {
    cph_sse_cb cb;
    void *user;
    cph_sse_status_t status;
    /* line state */
    bool in_value;      /* after the ':' of the current line */
    bool skip_space;    /* skip one space right after ':' */
    bool last_cr;       /* previous byte was CR (a following LF belongs to the same line end) */
    bool line_empty;    /* nothing seen on the current line yet */
    char field[CPH_SSE_FIELD_MAX + 1];
    size_t field_len;
    bool field_overflow; /* unknown long field name: line ignored */
    uint8_t target;     /* 0 ignore, 1 event, 2 data */
    bool data_line_started;
    /* event being assembled */
    char event[CPH_SSE_EVENT_NAME_MAX + 1];
    size_t event_len;
    char data[CPH_SSE_DATA_MAX + 1];
    size_t data_len;
    bool has_data;
    uint32_t events;
} cph_sse_t;

void cph_sse_init(cph_sse_t *p, cph_sse_cb cb, void *user);
/* Feeds bytes; false once the parser is in an error / aborted state. */
bool cph_sse_feed(cph_sse_t *p, const char *bytes, size_t len);
/* End of stream: an unterminated last line is processed; a pending event WITHOUT the final blank line
 * is discarded (per spec). Returns true if nothing was pending. */
bool cph_sse_finish(cph_sse_t *p);

#ifdef __cplusplus
}
#endif

#endif
