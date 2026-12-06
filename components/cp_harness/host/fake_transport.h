/* Scripted fake transport + fake clock for host tests. One script step per expected HTTP call. */
#ifndef CPH_FAKE_TRANSPORT_H
#define CPH_FAKE_TRANSPORT_H

#include "cph_transport.h"

#define FAKE_MAX_CALLS 32
#define FAKE_BODY_CAP 65536

typedef struct {
    cph_transport_err_t err; /* transport error to return (CPH_TR_OK for an HTTP response) */
    int status;
    const char *body;        /* response body (NULL = empty) */
    uint32_t elapsed_ms;     /* simulated duration; > timeout -> CPH_TR_TIMEOUT after timeout_ms */
    uint32_t retry_after_ms;
} fake_step_t;

/* Optional per-step extras (parallel to the steps array) for binary / streamed responses. */
typedef struct {
    size_t body_len;         /* 0 = strlen(body); set for binary bodies */
    size_t chunk;            /* streamed delivery chunk size pattern seed (0 = whole body at once) */
    size_t fail_after_bytes; /* streamed: CPH_TR_IO after this many delivered bytes (0 = never) */
    size_t stall_after_bytes;/* streamed: silence after this many bytes -> stall timeout (0 = never) */
    uint32_t chunk_gap_ms;   /* streamed: clock advance between chunks */
} fake_extra_t;

typedef struct {
    const fake_step_t *steps;
    const fake_extra_t *extras; /* NULL or one per step */
    size_t step_count;
    size_t calls;
    size_t uninitialised; /* posts with a request / response not built by the init functions */
    uint32_t now;
    /* captured last request */
    char url[512];
    char header_names[16][64];
    char header_values[16][600];
    int header_secret[16];
    size_t header_count;
    char body[FAKE_BODY_CAP];
    size_t body_len;
    uint32_t timeouts[FAKE_MAX_CALLS];
    size_t body_lens[FAKE_MAX_CALLS];
    size_t urls_by_call_count;
    char urls_by_call[FAKE_MAX_CALLS][128];
    /* the key buffer pointer seen during the call (to check it is wiped afterwards) */
    const char *secret_ptr;
    size_t secret_len;
    size_t pull_chunk;       /* body_read pull size (0 = 7, odd on purpose) */
    uint32_t *nowp;          /* clock to advance (default &now; point several fakes at one clock) */
    uint32_t stalls[FAKE_MAX_CALLS];
    size_t chunks_delivered;
} fake_net_t;

void fake_init(fake_net_t *f, const fake_step_t *steps, size_t n);
cph_transport_t fake_transport(fake_net_t *f);
cph_clock_t fake_clock(fake_net_t *f);
/* Returns the captured header value by case-insensitive name or NULL. */
const char *fake_header(const fake_net_t *f, const char *name);

#endif
