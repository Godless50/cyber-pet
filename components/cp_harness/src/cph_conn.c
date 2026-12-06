#include "cph_conn.h"

#include <string.h>

/* token = slot index (low 3 bits) | generation (upper 29 bits) */
#define TOKEN_IDX_BITS 3u
#define TOKEN_GEN_MASK 0x1FFFFFFFu

static uint32_t make_token(size_t idx, uint32_t gen)
{
    return ((gen & TOKEN_GEN_MASK) << TOKEN_IDX_BITS) | (uint32_t)idx;
}

void cph_dns_pool_init(cph_dns_pool_t *p, void (*lock)(void *ctx), void (*unlock)(void *ctx), void *lock_ctx)
{
    memset(p, 0, sizeof(*p));
    p->lock = lock;
    p->unlock = unlock;
    p->lock_ctx = lock_ctx;
}

static void pool_lock(cph_dns_pool_t *p)
{
    if (p->lock != NULL) {
        p->lock(p->lock_ctx);
    }
}

static void pool_unlock(cph_dns_pool_t *p)
{
    if (p->unlock != NULL) {
        p->unlock(p->lock_ctx);
    }
}

void cph_dns_pool_complete(cph_dns_pool_t *p, uint32_t token, const void *addr, size_t addr_len)
{
    size_t idx = token & ((1u << TOKEN_IDX_BITS) - 1u);
    cph_dns_slot_t *s;
    if (p == NULL || idx >= CPH_DNS_SLOTS) {
        return;
    }
    s = &p->slot[idx];
    pool_lock(p);
    if (s->state != CPH_DNS_PENDING || (s->gen & TOKEN_GEN_MASK) != (token >> TOKEN_IDX_BITS)) {
        p->stale_answers++; /* not the query this token was given for: ignored */
    } else if (s->abandoned) {
        s->abandoned = false;
        s->state = CPH_DNS_FREE; /* its caller is gone: the callback recycles the slot */
        p->late_answers++;
    } else if (addr != NULL && addr_len > 0 && addr_len <= sizeof(s->addr)) {
        memcpy(s->addr, addr, addr_len);
        s->addr_len = addr_len;
        s->state = CPH_DNS_RESOLVED;
    } else {
        s->state = CPH_DNS_FAILED;
    }
    pool_unlock(p);
}

bool cph_dns_pool_host(cph_dns_pool_t *p, uint32_t token, char *out, size_t cap)
{
    size_t idx = token & ((1u << TOKEN_IDX_BITS) - 1u), n;
    bool ok = false;
    if (p == NULL || out == NULL || cap == 0 || idx >= CPH_DNS_SLOTS) {
        return false;
    }
    pool_lock(p);
    if (p->slot[idx].state == CPH_DNS_PENDING && (p->slot[idx].gen & TOKEN_GEN_MASK) == (token >> TOKEN_IDX_BITS)) {
        n = strlen(p->slot[idx].host);
        if (n < cap) {
            memcpy(out, p->slot[idx].host, n + 1u);
            ok = true;
        }
    }
    pool_unlock(p);
    return ok;
}

static uint32_t left_ms(const cph_conn_ops_t *ops, uint32_t deadline)
{
    int32_t d = (int32_t)(deadline - ops->now_ms(ops->ctx));
    return d > 0 ? (uint32_t)d : 0u;
}

static bool from_cache(cph_conn_cache_t *cache, const char *host, uint8_t *addr, size_t *addr_len,
                       cph_conn_stats_t *st)
{
    if (cache == NULL || !cache->valid || strcmp(cache->host, host) != 0) {
        return false;
    }
    memcpy(addr, cache->addr, cache->addr_len);
    *addr_len = cache->addr_len;
    cache->hits++;
    st->dns_from_cache = true;
    return true;
}

cph_stream_err_t cph_conn_resolve(cph_dns_pool_t *p, const cph_conn_ops_t *ops, cph_conn_cache_t *cache,
                                  const char *host, uint32_t deadline, uint8_t *addr, size_t *addr_len,
                                  cph_conn_stats_t *st)
{
    size_t n = strlen(host), i, idx = CPH_DNS_SLOTS;
    uint32_t token = 0;
    cph_dns_state_t got = CPH_DNS_PENDING;
    if (n == 0 || n >= CPH_CONN_HOST_MAX) {
        return CPH_ST_BAD_ARG;
    }
    if (ops->parse_literal(ops->ctx, host, addr, addr_len)) {
        return CPH_ST_OK; /* an address literal: no lookup */
    }
    pool_lock(p);
    for (i = 0; i < CPH_DNS_SLOTS; i++) {
        if (p->slot[i].state == CPH_DNS_FREE) {
            idx = i;
            p->slot[i].state = CPH_DNS_PENDING;
            p->slot[i].abandoned = false;
            p->slot[i].gen++;
            p->slot[i].addr_len = 0;
            memcpy(p->slot[i].host, host, n + 1u);
            token = make_token(i, p->slot[i].gen);
            break;
        }
    }
    if (idx == CPH_DNS_SLOTS) {
        p->exhausted++;
    }
    pool_unlock(p);
    if (idx == CPH_DNS_SLOTS) {
        st->dns_pool_full = true; /* every slot waits for an answer: fail now, never wait for a slot */
        return from_cache(cache, host, addr, addr_len, st) ? CPH_ST_OK : CPH_ST_CONNECT;
    }
    if (!ops->dns_start(ops->ctx, host, token)) {
        pool_lock(p);
        p->slot[idx].state = CPH_DNS_FREE; /* never started: no callback will come */
        pool_unlock(p);
        return from_cache(cache, host, addr, addr_len, st) ? CPH_ST_OK : CPH_ST_CONNECT;
    }
    for (;;) {
        uint32_t l;
        pool_lock(p);
        got = p->slot[idx].state;
        if (got == CPH_DNS_RESOLVED) {
            memcpy(addr, p->slot[idx].addr, p->slot[idx].addr_len);
            *addr_len = p->slot[idx].addr_len;
        }
        if (got != CPH_DNS_PENDING) {
            p->slot[idx].state = CPH_DNS_FREE;
        } else if (left_ms(ops, deadline) == 0) {
            p->slot[idx].abandoned = true; /* the answer may still come: the slot stays the callback's */
        }
        pool_unlock(p);
        if (got != CPH_DNS_PENDING) {
            break;
        }
        l = left_ms(ops, deadline);
        if (l == 0) {
            break;
        }
        ops->sleep_ms(ops->ctx, l < CPH_CONN_DNS_POLL_MS ? l : CPH_CONN_DNS_POLL_MS);
    }
    if (got == CPH_DNS_RESOLVED) {
        if (cache != NULL) {
            cache->valid = true;
            memcpy(cache->host, host, n + 1u);
            memcpy(cache->addr, addr, *addr_len);
            cache->addr_len = *addr_len;
        }
        return CPH_ST_OK;
    }
    if (from_cache(cache, host, addr, addr_len, st)) {
        return CPH_ST_OK; /* no answer in time / failed: the last address that worked for this host */
    }
    return got == CPH_DNS_PENDING ? CPH_ST_TIMEOUT : CPH_ST_CONNECT;
}

static uint32_t slice(uint32_t left, uint32_t slice_ms)
{
    return left < slice_ms ? left : slice_ms;
}

static cph_stream_err_t fail(const cph_conn_ops_t *ops, cph_stream_err_t e)
{
    ops->close(ops->ctx);
    return e;
}

cph_stream_err_t cph_conn_connect(cph_dns_pool_t *p, const cph_conn_ops_t *ops, cph_conn_cache_t *cache,
                                  const char *host, uint16_t port, bool tls, uint32_t timeout_ms, uint32_t slice_ms,
                                  cph_conn_stats_t *st)
{
    uint8_t addr[CPH_CONN_ADDR_MAX];
    size_t addr_len = 0;
    uint32_t deadline, t0, t;
    cph_stream_err_t e;
    int r;
    if (p == NULL || ops == NULL || host == NULL || st == NULL || port == 0 || timeout_ms == 0 ||
        timeout_ms > 0x7FFFFFFFu || slice_ms == 0) {
        return CPH_ST_BAD_ARG;
    }
    memset(st, 0, sizeof(*st));
    t0 = ops->now_ms(ops->ctx);
    deadline = t0 + timeout_ms;
    e = cph_conn_resolve(p, ops, cache, host, deadline, addr, &addr_len, st);
    t = ops->now_ms(ops->ctx);
    st->dns_ms = t - t0;
    if (e != CPH_ST_OK) {
        return e;
    }
    r = ops->tcp_start(ops->ctx, addr, addr_len, port);
    if (r < 0) {
        return fail(ops, CPH_ST_CONNECT);
    }
    while (r != 0) {
        uint32_t l = left_ms(ops, deadline);
        int w;
        if (l == 0) {
            return fail(ops, CPH_ST_TIMEOUT);
        }
        st->waits++;
        w = ops->wait(ops->ctx, CPH_CONN_WANT_WRITE, slice(l, slice_ms));
        if (w < 0) {
            return fail(ops, CPH_ST_CONNECT);
        }
        if (w > 0) {
            if (ops->tcp_check(ops->ctx) != 0) {
                return fail(ops, CPH_ST_CONNECT);
            }
            r = 0;
        }
    }
    st->tcp_ms = ops->now_ms(ops->ctx) - t;
    t = ops->now_ms(ops->ctx);
    if (!tls) {
        return CPH_ST_OK;
    }
    if (ops->tls_start(ops->ctx, host, port) != 0) {
        return fail(ops, CPH_ST_TLS);
    }
    for (;;) {
        cph_conn_dir_t want = CPH_CONN_WANT_READ;
        uint32_t l = left_ms(ops, deadline);
        int w;
        if (l == 0) {
            return fail(ops, CPH_ST_TIMEOUT);
        }
        if (st->tls_steps >= CPH_CONN_MAX_TLS_STEPS) {
            return fail(ops, CPH_ST_TLS); /* the TLS layer keeps asking without progress */
        }
        st->tls_steps++;
        r = ops->tls_step(ops->ctx, &want);
        if (r > 0) {
            break;
        }
        if (r < 0) {
            return fail(ops, CPH_ST_TLS);
        }
        if (want != CPH_CONN_WANT_READ && want != CPH_CONN_WANT_WRITE) {
            return fail(ops, CPH_ST_TLS);
        }
        l = left_ms(ops, deadline);
        if (l == 0) {
            return fail(ops, CPH_ST_TIMEOUT);
        }
        st->waits++;
        w = ops->wait(ops->ctx, want, slice(l, slice_ms)); /* exactly the direction the TLS layer asked for */
        if (w < 0) {
            return fail(ops, CPH_ST_IO);
        }
    }
    st->tls_ms = ops->now_ms(ops->ctx) - t;
    return CPH_ST_OK;
}
