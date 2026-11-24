/*
 * The connect state machine (cph_conn, review 3 #1 / #3 / #7) against fake platform operations on a fake
 * clock: DNS slot ownership and generations (late / stale answers, abandoned slots, pool exhaustion,
 * independent hosts), connect deadlines, and the TLS handshake waiting for exactly the direction the
 * TLS layer asked for.
 */
#include <stdlib.h>

#include "cph_conn.h"
#include "heap_meter.h"
#include "test_util.h"

typedef struct {
    uint32_t now;
    /* DNS */
    unsigned dns_started;
    uint32_t last_token[8];
    const char *last_host[8];
    bool dns_refuse;
    /* the resolver answers this long after the start (0 = never by itself) */
    uint32_t dns_answer_after;
    uint32_t dns_started_at;
    bool dns_auto_pending;
    cph_dns_pool_t *pool;
    /* TCP */
    int tcp_start_r;
    uint32_t tcp_writable_at; /* 0 = never */
    int tcp_check_r;
    /* TLS: a script of wants; step i returns want[i] until the awaited event arrived */
    unsigned tls_n;                 /* steps until done */
    cph_conn_dir_t tls_want[64];
    unsigned tls_i;
    bool tls_spurious;              /* wait() reports ready although nothing happened */
    bool peer_silent;               /* the peer never answers (reads never ready) */
    cph_conn_dir_t last_want;
    bool last_event_ok;             /* the awaited event happened since the last step */
    unsigned steps_without_event;   /* a step taken although the awaited event did not happen */
    unsigned waits, wrong_dir_waits, over_slice_waits, closes;
    uint32_t max_wait_ms, slice;
    uint8_t lit[4];
} fake_plat_t;

static fake_plat_t g_p;
static unsigned g_locks, g_unlocks;
static void lk(void *c)
{
    (void)c;
    g_locks++;
}
static void ulk(void *c)
{
    (void)c;
    g_unlocks++;
}

static uint32_t f_now(void *c)
{
    return ((fake_plat_t *)c)->now;
}

static void maybe_answer(fake_plat_t *p)
{
    if (p->dns_auto_pending && p->dns_answer_after != 0 && p->now - p->dns_started_at >= p->dns_answer_after) {
        static const uint8_t a[4] = {10, 0, 0, 7};
        p->dns_auto_pending = false;
        cph_dns_pool_complete(p->pool, p->last_token[(p->dns_started - 1u) % 8u], a, sizeof(a));
    }
}

static void f_sleep(void *c, uint32_t ms)
{
    fake_plat_t *p = (fake_plat_t *)c;
    p->now += ms;
    maybe_answer(p);
}

static bool f_lit(void *c, const char *host, uint8_t *addr, size_t *len)
{
    (void)c;
    if (strcmp(host, "192.0.2.1") == 0) {
        static const uint8_t a[4] = {192, 0, 2, 1};
        memcpy(addr, a, 4);
        *len = 4;
        return true;
    }
    return false;
}

static bool f_dns_start(void *c, const char *host, uint32_t token)
{
    fake_plat_t *p = (fake_plat_t *)c;
    if (p->dns_refuse) {
        return false;
    }
    p->last_token[p->dns_started % 8u] = token;
    p->last_host[p->dns_started % 8u] = host;
    p->dns_started++;
    p->dns_started_at = p->now;
    p->dns_auto_pending = true;
    maybe_answer(p);
    return true;
}

static int f_tcp_start(void *c, const uint8_t *addr, size_t len, uint16_t port)
{
    (void)addr;
    (void)len;
    (void)port;
    return ((fake_plat_t *)c)->tcp_start_r;
}

static int f_tcp_check(void *c)
{
    return ((fake_plat_t *)c)->tcp_check_r;
}

static int f_tls_start(void *c, const char *host, uint16_t port)
{
    fake_plat_t *p = (fake_plat_t *)c;
    (void)host;
    (void)port;
    p->tls_i = 0;
    p->last_event_ok = true;
    return 0;
}

static int f_tls_step(void *c, cph_conn_dir_t *want)
{
    fake_plat_t *p = (fake_plat_t *)c;
    if (!p->last_event_ok) {
        p->steps_without_event++;
        *want = p->last_want; /* nothing happened: mbedTLS asks for the same again */
        return 0;
    }
    if (p->tls_i >= p->tls_n) {
        return 1;
    }
    *want = p->tls_want[p->tls_i++];
    p->last_want = *want;
    p->last_event_ok = false;
    return 0;
}

static int f_wait(void *c, cph_conn_dir_t dir, uint32_t ms)
{
    fake_plat_t *p = (fake_plat_t *)c;
    p->waits++;
    if (ms > p->max_wait_ms) {
        p->max_wait_ms = ms;
    }
    if (ms > p->slice) {
        p->over_slice_waits++;
    }
    if (p->tls_n == 0 && p->last_want == 0) {
        /* TCP connect phase */
        if (dir != CPH_CONN_WANT_WRITE) {
            p->wrong_dir_waits++;
        }
        if (p->tcp_writable_at != 0 && p->now + ms >= p->tcp_writable_at) {
            p->now = p->now > p->tcp_writable_at ? p->now : p->tcp_writable_at;
            return 1;
        }
        p->now += ms;
        return 0;
    }
    if (p->tls_n != 0 && dir != p->last_want && !p->last_event_ok) {
        p->wrong_dir_waits++;
    }
    if (p->tls_spurious) {
        return 1; /* claims readiness, the TLS layer sees nothing new */
    }
    if (dir == CPH_CONN_WANT_READ && p->peer_silent) {
        p->now += ms;
        return 0;
    }
    p->now += 3; /* the event arrives after 3 ms */
    p->last_event_ok = dir == p->last_want;
    return 1;
}

static void f_close(void *c)
{
    ((fake_plat_t *)c)->closes++;
}

static cph_conn_ops_t ops(void)
{
    cph_conn_ops_t o;
    o.now_ms = f_now;
    o.sleep_ms = f_sleep;
    o.parse_literal = f_lit;
    o.dns_start = f_dns_start;
    o.tcp_start = f_tcp_start;
    o.tcp_check = f_tcp_check;
    o.tls_start = f_tls_start;
    o.tls_step = f_tls_step;
    o.wait = f_wait;
    o.close = f_close;
    o.ctx = &g_p;
    return o;
}

static cph_dns_pool_t g_pool;

static void reset(void)
{
    memset(&g_p, 0, sizeof(g_p));
    g_p.now = 5000;
    g_p.pool = &g_pool;
    g_p.slice = 100;
    g_p.tcp_start_r = 1;
    g_p.tcp_writable_at = 0;
}

/* #1: the answer of an abandoned query writes only into its slot - never into the caller's memory - and
 * recycles the slot; a stale answer (older generation) is ignored; deinit frees nothing */
static void test_dns_late_answer(void)
{
    cph_conn_ops_t o;
    cph_conn_cache_t *cache;
    uint8_t addr[CPH_CONN_ADDR_MAX];
    size_t len = 0;
    cph_conn_stats_t st;
    uint32_t t0, old_token;
    static const uint8_t late[4] = {9, 9, 9, 9};
    cph_dns_pool_init(&g_pool, lk, ulk, NULL);
    reset();
    o = ops();
    cache = (cph_conn_cache_t *)malloc(sizeof(*cache)); /* the "stream object", freed below */
    REQUIRE(cache != NULL);
    memset(cache, 0, sizeof(*cache));
    memset(&st, 0, sizeof(st));
    g_p.dns_answer_after = 0; /* the resolver does not answer in time */
    t0 = g_p.now;
    CHECK_EQ(cph_conn_resolve(&g_pool, &o, cache, "api.example.com", g_p.now + 300, addr, &len, &st), CPH_ST_TIMEOUT);
    CHECK(g_p.now - t0 >= 300u && g_p.now - t0 <= 300u + CPH_CONN_DNS_POLL_MS);
    CHECK_EQ(g_pool.slot[0].state, CPH_DNS_PENDING);
    CHECK(g_pool.slot[0].abandoned);
    old_token = g_p.last_token[0];
    {
        char h[CPH_CONN_HOST_MAX];
        CHECK(cph_dns_pool_host(&g_pool, old_token, h, sizeof(h))); /* the resolver side reads the slot's copy */
        CHECK_STR(h, "api.example.com");
        CHECK(!cph_dns_pool_host(&g_pool, old_token + 8u, h, sizeof(h))); /* another generation */
    }
    free(cache); /* the stream object is gone (ASan: any later write into it is a use-after-free) */
    /* the late answer: only the slot is touched, and the slot is recycled */
    cph_dns_pool_complete(&g_pool, old_token, late, sizeof(late));
    CHECK_EQ(g_pool.slot[0].state, CPH_DNS_FREE);
    CHECK_EQ(g_pool.late_answers, 1);
    /* the slot is reused by a new query; a second (stale) answer of the old one is ignored */
    g_p.dns_answer_after = 20;
    REQUIRE(cph_conn_resolve(&g_pool, &o, NULL, "api.example.com", g_p.now + 1000, addr, &len, &st) == CPH_ST_OK);
    CHECK(len == 4 && addr[0] == 10 && addr[3] == 7);
    g_p.dns_answer_after = 0;
    CHECK_EQ(cph_conn_resolve(&g_pool, &o, NULL, "b.example.com", g_p.now + 50, addr, &len, &st), CPH_ST_TIMEOUT);
    cph_dns_pool_complete(&g_pool, old_token, late, sizeof(late)); /* generation 1: the slot is at 3 now */
    CHECK_EQ(g_pool.stale_answers, 1);
    CHECK_EQ(g_pool.slot[0].state, CPH_DNS_PENDING); /* still waiting for its own answer */
    cph_dns_pool_complete(&g_pool, g_p.last_token[(g_p.dns_started - 1u) % 8u], NULL, 0);
    CHECK_EQ(g_pool.slot[0].state, CPH_DNS_FREE);
    /* an answer that comes before the caller looked: copied out, slot freed */
    g_p.dns_answer_after = 1;
    REQUIRE(cph_conn_resolve(&g_pool, &o, NULL, "c.example.com", g_p.now + 100, addr, &len, &st) == CPH_ST_OK);
    CHECK_EQ(g_pool.slot[0].state, CPH_DNS_FREE);
    /* a resolver that cannot start: the slot is released at once (no callback will come) */
    g_p.dns_refuse = true;
    CHECK_EQ(cph_conn_resolve(&g_pool, &o, NULL, "d.example.com", g_p.now + 100, addr, &len, &st), CPH_ST_CONNECT);
    CHECK_EQ(g_pool.slot[0].state, CPH_DNS_FREE);
    /* every shared access was under the lock */
    CHECK_EQ(g_locks, g_unlocks);
    CHECK(g_locks > 0);
    /* literal: no slot, no lookup */
    g_p.dns_refuse = false;
    {
        unsigned before = g_p.dns_started;
        REQUIRE(cph_conn_resolve(&g_pool, &o, NULL, "192.0.2.1", g_p.now + 100, addr, &len, &st) == CPH_ST_OK);
        CHECK_EQ(g_p.dns_started, before);
    }
}

/* #7: a lookup that hangs for one host does not block another host; a full pool fails at once (cache
 * fallback when the host is known) */
static void test_dns_independent_and_exhaustion(void)
{
    cph_conn_ops_t o;
    cph_conn_cache_t cache;
    uint8_t addr[CPH_CONN_ADDR_MAX];
    size_t len = 0, i;
    cph_conn_stats_t st;
    uint32_t t0;
    cph_dns_pool_init(&g_pool, lk, ulk, NULL);
    reset();
    o = ops();
    memset(&cache, 0, sizeof(cache));
    memset(&st, 0, sizeof(st));
    /* the TTS host hangs (abandoned after 200 ms); the LLM host resolves right after */
    g_p.dns_answer_after = 0;
    CHECK_EQ(cph_conn_resolve(&g_pool, &o, &cache, "tts.example.com", g_p.now + 200, addr, &len, &st), CPH_ST_TIMEOUT);
    g_p.dns_answer_after = 15;
    t0 = g_p.now;
    CHECK_EQ(cph_conn_resolve(&g_pool, &o, &cache, "llm.example.com", g_p.now + 5000, addr, &len, &st), CPH_ST_OK);
    CHECK(g_p.now - t0 <= 15u + CPH_CONN_DNS_POLL_MS); /* before: blocked ~10 s by the other host's query */
    /* the same host again while its old query hangs: a new slot, not blocked either */
    g_p.dns_answer_after = 5;
    CHECK_EQ(cph_conn_resolve(&g_pool, &o, &cache, "tts.example.com", g_p.now + 5000, addr, &len, &st), CPH_ST_OK);
    /* fill the pool with hanging queries (slot 0 still holds the first tts query) */
    g_p.dns_answer_after = 0;
    for (i = 0; i + 1u < CPH_DNS_SLOTS; i++) {
        (void)cph_conn_resolve(&g_pool, &o, &cache, "hang.example.com", g_p.now + 20, addr, &len, &st);
    }
    for (i = 0; i < CPH_DNS_SLOTS; i++) {
        CHECK_EQ(g_pool.slot[i].state, CPH_DNS_PENDING);
    }
    t0 = g_p.now;
    memset(&st, 0, sizeof(st));
    CHECK_EQ(cph_conn_resolve(&g_pool, &o, &cache, "new.example.com", g_p.now + 5000, addr, &len, &st), CPH_ST_CONNECT);
    CHECK_EQ(g_p.now, t0); /* fails at once, no waiting for a slot */
    CHECK(st.dns_pool_full);
    CHECK_EQ(g_pool.exhausted, 1);
    /* a known host still connects from the cache */
    memset(&st, 0, sizeof(st));
    CHECK_EQ(cph_conn_resolve(&g_pool, &o, &cache, "tts.example.com", g_p.now + 5000, addr, &len, &st), CPH_ST_OK);
    CHECK(st.dns_from_cache);
    /* the late answers come: the slots are free again */
    for (i = 0; i < CPH_DNS_SLOTS; i++) {
        /* the last three starts are the hanging queries, start 0 was the first tts query */
        uint32_t tok = i + 1u < CPH_DNS_SLOTS ? g_p.last_token[(g_p.dns_started - 1u - i) % 8u] : g_p.last_token[0];
        cph_dns_pool_complete(&g_pool, tok, NULL, 0);
    }
    for (i = 0; i < CPH_DNS_SLOTS; i++) {
        CHECK_EQ(g_pool.slot[i].state, CPH_DNS_FREE);
    }
    CHECK_EQ(g_pool.late_answers, CPH_DNS_SLOTS);
    g_p.dns_answer_after = 5;
    CHECK_EQ(cph_conn_resolve(&g_pool, &o, &cache, "new.example.com", g_p.now + 5000, addr, &len, &st), CPH_ST_OK);
}

/* connect: TCP waits for WRITE only, the deadline holds (+ one slice), close() on every failure */
static void test_connect_deadlines(void)
{
    cph_conn_ops_t o;
    cph_conn_stats_t st;
    uint32_t t0;
    cph_dns_pool_init(&g_pool, lk, ulk, NULL);
    reset();
    o = ops();
    /* a SYN that is never answered */
    t0 = g_p.now;
    CHECK_EQ(cph_conn_connect(&g_pool, &o, NULL, "192.0.2.1", 443, true, 2000, 100, &st), CPH_ST_TIMEOUT);
    CHECK(g_p.now - t0 >= 2000u && g_p.now - t0 <= 2000u + 100u);
    CHECK_EQ(g_p.wrong_dir_waits, 0);
    CHECK_EQ(g_p.over_slice_waits, 0);
    CHECK_EQ(g_p.closes, 1);
    CHECK(st.waits <= 2000u / 100u + 1u);
    /* refused */
    reset();
    g_p.tcp_start_r = -1;
    CHECK_EQ(cph_conn_connect(&g_pool, &o, NULL, "192.0.2.1", 443, true, 2000, 100, &st), CPH_ST_CONNECT);
    CHECK_EQ(g_p.closes, 1);
    reset();
    g_p.tcp_writable_at = g_p.now + 250;
    g_p.tcp_check_r = -1; /* writable with a pending error (RST) */
    CHECK_EQ(cph_conn_connect(&g_pool, &o, NULL, "192.0.2.1", 443, true, 2000, 100, &st), CPH_ST_CONNECT);
    /* plain TCP */
    reset();
    g_p.tcp_writable_at = g_p.now + 250;
    CHECK_EQ(cph_conn_connect(&g_pool, &o, NULL, "192.0.2.1", 80, false, 2000, 100, &st), CPH_ST_OK);
    CHECK_EQ(g_p.closes, 0);
    /* DNS time counts against the same deadline */
    reset();
    g_p.dns_answer_after = 0;
    t0 = g_p.now;
    CHECK_EQ(cph_conn_connect(&g_pool, &o, NULL, "slow.example.com", 443, true, 700, 100, &st), CPH_ST_TIMEOUT);
    CHECK(g_p.now - t0 <= 700u + CPH_CONN_DNS_POLL_MS);
    /* bad arguments */
    CHECK_EQ(cph_conn_connect(&g_pool, &o, NULL, "x", 0, true, 700, 100, &st), CPH_ST_BAD_ARG);
    CHECK_EQ(cph_conn_connect(&g_pool, &o, NULL, "x", 443, true, 0, 100, &st), CPH_ST_BAD_ARG);
}

/* #3: the handshake waits for exactly the direction the TLS layer asked for; a step is only retried after
 * the awaited event or the expiry of a slice; the number of iterations is bounded */
static void test_tls_wants(void)
{
    static const cph_conn_dir_t script[] = {CPH_CONN_WANT_READ, CPH_CONN_WANT_WRITE, CPH_CONN_WANT_READ,
                                            CPH_CONN_WANT_READ, CPH_CONN_WANT_WRITE, CPH_CONN_WANT_READ};
    cph_conn_ops_t o;
    cph_conn_stats_t st;
    uint32_t t0;
    cph_dns_pool_init(&g_pool, lk, ulk, NULL);
    reset();
    o = ops();
    g_p.tcp_start_r = 0; /* connected at once */
    g_p.tls_n = sizeof(script) / sizeof(script[0]);
    memcpy(g_p.tls_want, script, sizeof(script));
    REQUIRE(cph_conn_connect(&g_pool, &o, NULL, "192.0.2.1", 443, true, 5000, 100, &st) == CPH_ST_OK);
    CHECK_EQ(g_p.wrong_dir_waits, 0);
    CHECK_EQ(g_p.steps_without_event, 0);
    CHECK_EQ(st.tls_steps, g_p.tls_n + 1u);
    CHECK_EQ(st.waits, g_p.tls_n);
    /* a silent server (ServerHello never comes): one step per slice, ends at the deadline */
    reset();
    g_p.tcp_start_r = 0;
    g_p.tls_n = 2;
    g_p.tls_want[0] = CPH_CONN_WANT_READ;
    g_p.tls_want[1] = CPH_CONN_WANT_READ;
    g_p.peer_silent = true;
    t0 = g_p.now;
    CHECK_EQ(cph_conn_connect(&g_pool, &o, NULL, "192.0.2.1", 443, true, 3000, 100, &st), CPH_ST_TIMEOUT);
    CHECK(g_p.now - t0 >= 3000u && g_p.now - t0 <= 3000u + 100u);
    CHECK(st.tls_steps <= 3000u / 100u + 2u); /* bounded: before (read|write select on a writable socket) */
    CHECK_EQ(g_p.over_slice_waits, 0);          /* the loop spun without any wait */
    CHECK_EQ(g_p.wrong_dir_waits, 0);
    CHECK_EQ(g_p.closes, 1);
    /* a wait() that keeps claiming readiness: the step loop is bounded */
    reset();
    g_p.tcp_start_r = 0;
    g_p.tls_n = 2;
    g_p.tls_want[0] = CPH_CONN_WANT_READ;
    g_p.tls_want[1] = CPH_CONN_WANT_READ;
    g_p.tls_spurious = true;
    CHECK_EQ(cph_conn_connect(&g_pool, &o, NULL, "192.0.2.1", 443, true, 3000, 100, &st), CPH_ST_TLS);
    CHECK_EQ(st.tls_steps, CPH_CONN_MAX_TLS_STEPS);
}

int main(void)
{
    heap_meter_install();
    RUN(test_dns_late_answer);
    RUN(test_dns_independent_and_exhaustion);
    RUN(test_connect_deadlines);
    RUN(test_tls_wants);
    CHECK_EQ(heap_meter_live_blocks(), 0);
    return test_summary("test_conn");
}
