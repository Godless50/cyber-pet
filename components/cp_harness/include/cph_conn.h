/*
 * Platform-independent connect state machine for byte streams (review 3 #1 / #3 / #7): DNS with a
 * deadline over a slot pool, non-blocking TCP connect, a TLS handshake that waits for the direction the
 * TLS layer asked for. The platform supplies thin operations (lwIP / esp-tls on the device, fakes in the
 * host tests); every decision - slot ownership, generations, deadlines, which socket event to wait for,
 * iteration bounds - is made here and host-tested.
 *
 * DNS slot pool. A lookup that cannot be cancelled (lwIP: the answer comes from the tcpip thread, maybe
 * long after the caller gave up) must never write into memory the caller may already have reused. So:
 *   - the pool is owned by the platform module (static storage, never freed), not by a stream object;
 *   - a query takes a FREE slot and gets a token (slot index + the slot's generation); the platform's
 *     resolver callback carries only that token - no pointer - and reports through
 *     cph_dns_pool_complete(), which writes only into the slot, and only if the token's generation is
 *     still the slot's (a stale answer for an earlier query of the slot is ignored);
 *   - every access to a slot's shared fields is under the pool lock (a critical section on the device);
 *   - the waiting caller copies the result out under the lock and frees the slot; a caller that gives up
 *     marks the slot ABANDONED and leaves it: the slot is recycled only by its own callback (the callback
 *     always runs exactly once per started query: lwIP calls it with NULL on failure / timeout);
 *   - lookups for different hosts use different slots and never wait for each other; when every slot is
 *     busy the lookup fails at once (CPH_ST_CONNECT, counted) - no waiting for a slot.
 */
#ifndef CPH_CONN_H
#define CPH_CONN_H

#include "cph_ws.h"

#ifdef __cplusplus
extern "C" {
#endif

#define CPH_CONN_HOST_MAX 128u
#define CPH_CONN_ADDR_MAX 32u /* opaque platform address (lwIP ip_addr_t) */
#define CPH_DNS_SLOTS 4u
#define CPH_CONN_DNS_POLL_MS 10u
#define CPH_CONN_MAX_TLS_STEPS 4096u /* a handshake needs < 50 steps; a step loop beyond this is a bug */

typedef enum { CPH_DNS_FREE = 0, CPH_DNS_PENDING, CPH_DNS_RESOLVED, CPH_DNS_FAILED } cph_dns_state_t;

typedef struct {
    cph_dns_state_t state;
    bool abandoned;   /* the caller gave up: the callback frees the slot */
    uint32_t gen;     /* generation, bumped on every allocation */
    char host[CPH_CONN_HOST_MAX]; /* the name being looked up (read by the resolver side via the token) */
    uint8_t addr[CPH_CONN_ADDR_MAX];
    size_t addr_len;
} cph_dns_slot_t;

typedef struct {
    cph_dns_slot_t slot[CPH_DNS_SLOTS];
    void (*lock)(void *ctx);   /* must exclude the resolver callback (other task / core) */
    void (*unlock)(void *ctx);
    void *lock_ctx;
    uint32_t exhausted;        /* lookups refused because every slot was busy */
    uint32_t late_answers;     /* answers that arrived after their caller gave up */
    uint32_t stale_answers;    /* answers whose generation was no longer the slot's (ignored) */
} cph_dns_pool_t;

void cph_dns_pool_init(cph_dns_pool_t *p, void (*lock)(void *ctx), void (*unlock)(void *ctx), void *lock_ctx);
/* Resolver callback side (any task): addr == NULL for a failure. Touches only the pool. */
void cph_dns_pool_complete(cph_dns_pool_t *p, uint32_t token, const void *addr, size_t addr_len);
/* Resolver side: copies the host name of a pending query (the caller's string may be gone by the time
 * the resolver task runs). false when the token is not a pending query of the slot. */
bool cph_dns_pool_host(cph_dns_pool_t *p, uint32_t token, char *out, size_t cap);

typedef enum { CPH_CONN_WANT_READ = 1, CPH_CONN_WANT_WRITE = 2 } cph_conn_dir_t;

typedef struct {
    uint32_t (*now_ms)(void *ctx);
    void (*sleep_ms)(void *ctx, uint32_t ms);
    /* host is an address literal: write it, return true (no lookup) */
    bool (*parse_literal)(void *ctx, const char *host, uint8_t *addr, size_t *addr_len);
    /* schedules the lookup; the result comes through cph_dns_pool_complete(token). false: not started */
    bool (*dns_start)(void *ctx, const char *host, uint32_t token);
    /* 0 connected, 1 in progress, -1 failed */
    int (*tcp_start)(void *ctx, const uint8_t *addr, size_t addr_len, uint16_t port);
    /* after the socket became writable: 0 connected, -1 failed */
    int (*tcp_check)(void *ctx);
    /* sets up TLS on the connected socket (SNI / certificate name = host): 0 ok, -1 failed */
    int (*tls_start)(void *ctx, const char *host, uint16_t port);
    /* one non-blocking handshake step: 1 done, 0 not yet (*want = what the TLS layer waits for), -1 failed */
    int (*tls_step)(void *ctx, cph_conn_dir_t *want);
    /* waits for ONE direction: 1 ready, 0 ms elapsed, -1 error */
    int (*wait)(void *ctx, cph_conn_dir_t dir, uint32_t ms);
    void (*close)(void *ctx);
    void *ctx;
} cph_conn_ops_t;

/* last address that worked per stream (owned by the stream, touched only by the connecting task) */
typedef struct {
    bool valid;
    char host[CPH_CONN_HOST_MAX];
    uint8_t addr[CPH_CONN_ADDR_MAX];
    size_t addr_len;
    uint32_t hits;
} cph_conn_cache_t;

typedef struct {
    uint32_t dns_ms, tcp_ms, tls_ms;
    uint32_t tls_steps, waits;
    bool dns_from_cache;
    bool dns_pool_full;
} cph_conn_stats_t;

/* DNS with a deadline over the pool (+ the stream's cache when the lookup does not answer in time). */
cph_stream_err_t cph_conn_resolve(cph_dns_pool_t *p, const cph_conn_ops_t *ops, cph_conn_cache_t *cache,
                                  const char *host, uint32_t deadline, uint8_t *addr, size_t *addr_len,
                                  cph_conn_stats_t *st);

/*
 * Whole connect within timeout_ms (+ one wait slice + the CPU time of one TLS step): resolve, TCP
 * connect (waits for WRITE only), TLS handshake (waits for exactly the direction the TLS layer asked for,
 * never both, never a busy loop: at most one step per wait, bounded by CPH_CONN_MAX_TLS_STEPS). On any
 * failure ops->close() was called.
 */
cph_stream_err_t cph_conn_connect(cph_dns_pool_t *p, const cph_conn_ops_t *ops, cph_conn_cache_t *cache,
                                  const char *host, uint16_t port, bool tls, uint32_t timeout_ms, uint32_t slice_ms,
                                  cph_conn_stats_t *st);

#ifdef __cplusplus
}
#endif

#endif
