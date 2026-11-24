/* cph_http1: status mapping, framing / completeness, keep-alive reuse, hard deadlines, stall, secrets. */
#include <stdlib.h>

#include "cph_http1.h"
#include "fake_http.h"
#include "heap_meter.h"
#include "test_util.h"

static uint32_t g_now;
static fake_http_t g_srv;
static cph_http1_t g_c;
static char g_body[4096];
static char g_reqbuf[8192];

static uint32_t clk(void *ctx)
{
    (void)ctx;
    return g_now;
}

static cph_clock_t clock_iface(void)
{
    cph_clock_t c;
    c.now_ms = clk;
    c.ctx = NULL;
    return c;
}

static const cph_header_t k_hdrs[] = {{"x-api-key", "sk-ant-SECRET-0123456789", true},
                                      {"content-type", "application/json", false},
                                      {"anthropic-version", "2026-10-21", false}};

static cph_http_request_t mkreq(const char *body, uint32_t timeout_ms)
{
    cph_http_request_t r;
    memset(&r, 0, sizeof(r));
    r.url = "https://api.anthropic.com/v1/messages";
    r.headers = k_hdrs;
    r.header_count = 3;
    r.body = body;
    r.body_len = strlen(body);
    r.timeout_ms = timeout_ms;
    return r;
}

static cph_http_response_t mkresp(void)
{
    cph_http_response_t r;
    memset(&r, 0, sizeof(r));
    r.body = g_body;
    r.body_cap = sizeof(g_body);
    return r;
}

static void setup(const fh_resp_t *script, size_t n)
{
    g_now = 1000;
    fh_init(&g_srv, &g_now, script, n);
    REQUIRE(cph_http1_init(&g_c, NULL, fh_stream(&g_srv), clock_iface()) == CPH_OK);
}

static const char k_json_401[] = "{\"type\":\"error\",\"error\":{\"type\":\"authentication_error\",\"message\":\"invalid x-api-key\"}}";

static void test_url_parse(void)
{
    char host[64];
    uint16_t port;
    bool tls;
    const char *path;
    CHECK(cph_http1_parse_url("https://api.anthropic.com/v1/messages", &tls, host, sizeof(host), &port, &path));
    CHECK(tls && port == 443 && strcmp(host, "api.anthropic.com") == 0 && strcmp(path, "/v1/messages") == 0);
    CHECK(cph_http1_parse_url("http://127.0.0.1:8080?x=1", &tls, host, sizeof(host), &port, &path));
    CHECK(!tls && port == 8080 && strcmp(path, "?x=1") == 0);
    CHECK(cph_http1_parse_url("https://h", &tls, host, sizeof(host), &port, &path) && path[0] == '\0');
    CHECK(!cph_http1_parse_url("ftp://h/", &tls, host, sizeof(host), &port, &path));
    CHECK(!cph_http1_parse_url("https://user@h/", &tls, host, sizeof(host), &port, &path));
    CHECK(!cph_http1_parse_url("https://h:0/", &tls, host, sizeof(host), &port, &path));
    CHECK(!cph_http1_parse_url("https://h:70000/", &tls, host, sizeof(host), &port, &path));
    CHECK(!cph_http1_parse_url("https://h/a b", &tls, host, sizeof(host), &port, &path));
    CHECK(!cph_http1_parse_url("https://h/a\r\nX: y", &tls, host, sizeof(host), &port, &path));
    CHECK(!cph_http1_parse_url("https:///x", &tls, host, sizeof(host), &port, &path));
    CHECK(!cph_http1_parse_url("https://h/#f", &tls, host, sizeof(host), &port, &path));
}

/* Review #1: a 401 is a status with a body, not a transport error (esp_http_client's perform() turned it
 * into ESP_FAIL -> CPH_TR_IO -> retried as a network error). The connection stays usable. */
static void test_status_is_not_an_error(void)
{
    static char r401[512];
    fh_resp_t s[3];
    cph_http_request_t rq = mkreq("{}", 5000);
    cph_http_response_t rs = mkresp();
    snprintf(r401, sizeof(r401), "HTTP/1.1 401 Unauthorized\r\nContent-Type: application/json\r\nContent-Length: %u\r\n\r\n%s",
             (unsigned)strlen(k_json_401), k_json_401);
    memset(s, 0, sizeof(s));
    s[0].bytes = r401;
    s[1].bytes = "HTTP/1.1 429 Too Many Requests\r\nRetry-After: 7\r\nContent-Length: 2\r\n\r\n{}";
    s[2].bytes = "HTTP/1.1 302 Found\r\nLocation: https://evil.example/\r\nContent-Length: 0\r\n\r\n";
    setup(s, 3);
    CHECK_EQ(cph_http1_post(&g_c, &rq, &rs), CPH_TR_OK);
    CHECK_EQ(rs.err, CPH_TR_OK);
    CHECK_EQ(rs.http_status, 401);
    CHECK_STR(rs.body, k_json_401);
    CHECK(g_c.connected);
    CHECK_EQ(cph_http1_post(&g_c, &rq, &rs), CPH_TR_OK);
    CHECK_EQ(rs.http_status, 429);
    CHECK_EQ(rs.retry_after_ms, 7000);
    CHECK_EQ(cph_http1_post(&g_c, &rq, &rs), CPH_TR_OK);
    CHECK_EQ(rs.http_status, 302); /* never followed */
    CHECK_EQ(g_srv.connects, 1);    /* all three on one keep-alive connection */
    CHECK_EQ(g_srv.requests, 3);
    CHECK_EQ(g_c.reuses, 2);
}

static void test_request_format_and_secret(void)
{
    fh_resp_t s[1];
    cph_http_request_t rq = mkreq("{\"a\":1}", 5000);
    cph_http_response_t rs = mkresp();
    size_t i;
    bool secret_left = false;
    memset(s, 0, sizeof(s));
    s[0].bytes = "HTTP/1.1 200 OK\r\nContent-Length: 5\r\n\r\nhello";
    setup(s, 1);
    g_srv.write_chunk = 7; /* partial writes */
    CHECK_EQ(cph_http1_post(&g_c, &rq, &rs), CPH_TR_OK);
    CHECK_STR(rs.body, "hello");
    REQUIRE(fh_request(&g_srv, 0, g_reqbuf, sizeof(g_reqbuf)));
    CHECK_STR(g_reqbuf, "POST /v1/messages HTTP/1.1\r\nHost: api.anthropic.com\r\nUser-Agent: cyberpet-harness/1\r\n"
                        "Content-Length: 7\r\nConnection: keep-alive\r\nx-api-key: sk-ant-SECRET-0123456789\r\n"
                        "content-type: application/json\r\nanthropic-version: 2026-10-21\r\n\r\n{\"a\":1}");
    CHECK(g_srv.tls);
    CHECK_EQ(g_srv.port, 443);
    for (i = 0; i + 6 < sizeof(g_c.head); i++) {
        secret_left = secret_left || memcmp(g_c.head + i, "SECRET", 6) == 0;
    }
    CHECK(!secret_left); /* the head with the key was wiped */
    /* refused before any I/O */
    {
        static const cph_header_t bad1[] = {{"x-api-key", "a\r\nX-Injected: 1", true}};
        static const cph_header_t bad2[] = {{"Host", "evil", false}};
        static const cph_header_t bad3[] = {{"Bad Name", "v", false}};
        static const cph_header_t bad4[] = {{"Content-Length", "1", false}};
        size_t conns = g_srv.connects;
        rq.headers = bad1;
        rq.header_count = 1;
        CHECK_EQ(cph_http1_post(&g_c, &rq, &rs), CPH_TR_BAD_ARG);
        rq.headers = bad2;
        CHECK_EQ(cph_http1_post(&g_c, &rq, &rs), CPH_TR_BAD_ARG);
        rq.headers = bad3;
        CHECK_EQ(cph_http1_post(&g_c, &rq, &rs), CPH_TR_BAD_ARG);
        rq.headers = bad4;
        CHECK_EQ(cph_http1_post(&g_c, &rq, &rs), CPH_TR_BAD_ARG);
        rq.headers = k_hdrs;
        rq.header_count = 3;
        rq.url = "https://user:pw@api.anthropic.com/";
        CHECK_EQ(cph_http1_post(&g_c, &rq, &rs), CPH_TR_BAD_ARG);
        CHECK_EQ(g_srv.connects, conns);
    }
    /* non-default port and plain http in the Host header; query-only path */
    memset(s, 0, sizeof(s));
    s[0].bytes = "HTTP/1.1 204 No Content\r\n\r\n";
    setup(s, 1);
    rq = mkreq("", 5000);
    rq.url = "http://127.0.0.1:8080?model=nova-3";
    CHECK_EQ(cph_http1_post(&g_c, &rq, &rs), CPH_TR_OK);
    CHECK_EQ(rs.http_status, 204);
    REQUIRE(fh_request(&g_srv, 0, g_reqbuf, sizeof(g_reqbuf)));
    CHECK(strncmp(g_reqbuf, "POST /?model=nova-3 HTTP/1.1\r\nHost: 127.0.0.1:8080\r\n", 52) == 0);
    CHECK(!g_srv.tls);
    CHECK(g_c.connected); /* 204 without a body is complete */
}

static size_t chunked_body(char *out, size_t cap, const char *payload, size_t step)
{
    size_t n = 0, off = 0, len = strlen(payload);
    n += (size_t)snprintf(out + n, cap - n, "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\nContent-Type: text/event-stream\r\n\r\n");
    while (off < len) {
        size_t k = len - off < step ? len - off : step;
        n += (size_t)snprintf(out + n, cap - n, "%zx;ext=1\r\n", k);
        memcpy(out + n, payload + off, k);
        n += k;
        n += (size_t)snprintf(out + n, cap - n, "\r\n");
        off += k;
    }
    n += (size_t)snprintf(out + n, cap - n, "0\r\nX-Trailer: t\r\n\r\n");
    return n;
}

static char g_chunks[8192];
static size_t g_chunks_len, g_chunk_calls;
static bool g_abort_after_first;

static bool on_chunk(void *user, const char *data, size_t len)
{
    (void)user;
    if (g_chunks_len + len < sizeof(g_chunks)) {
        memcpy(g_chunks + g_chunks_len, data, len);
        g_chunks_len += len;
        g_chunks[g_chunks_len] = '\0';
    }
    g_chunk_calls++;
    return !g_abort_after_first;
}

static void test_chunked_every_split(void)
{
    static const char payload[] = "event: message_start\ndata: {\"type\":\"message_start\"}\n\n"
                                  "event: content_block_delta\ndata: {\"delta\":{\"text\":\"Привет\"}}\n\n";
    static char resp[4096];
    size_t step, rc;
    for (step = 1; step <= 40; step += 3) {
        for (rc = 1; rc <= 9; rc += 2) {
            fh_resp_t s[2];
            cph_http_request_t rq = mkreq("{}", 5000);
            cph_http_response_t rs = mkresp();
            memset(s, 0, sizeof(s));
            s[0].bytes = resp;
            s[0].len = chunked_body(resp, sizeof(resp), payload, step);
            s[1] = s[0];
            setup(s, 2);
            g_srv.read_chunk = rc;
            CHECK_EQ(cph_http1_post(&g_c, &rq, &rs), CPH_TR_OK);
            CHECK_STR(rs.body, payload);
            /* the same through on_chunk, on the reused connection */
            rs = mkresp();
            rs.on_chunk = on_chunk;
            g_chunks_len = 0;
            g_chunks[0] = '\0';
            g_abort_after_first = false;
            CHECK_EQ(cph_http1_post(&g_c, &rq, &rs), CPH_TR_OK);
            CHECK_STR(g_chunks, payload);
            CHECK_EQ(rs.body_len, strlen(payload));
            CHECK_EQ(g_srv.connects, 1);
        }
    }
}

/* Review #5: a connection cut mid-body is an I/O error (never success), and the socket is not reused. */
static void test_incomplete_body(void)
{
    static char chunked[2048];
    fh_resp_t s[4];
    cph_http_request_t rq = mkreq("{}", 5000);
    cph_http_response_t rs = mkresp();
    memset(s, 0, sizeof(s));
    s[0].bytes = "HTTP/1.1 200 OK\r\nContent-Length: 40\r\n\r\n0123456789012345678901234567890123456789";
    s[0].drop_at = 50;
    s[1].bytes = "HTTP/1.1 200 OK\r\nContent-Length: 2\r\n\r\nok";
    s[2].len = chunked_body(chunked, sizeof(chunked), "abcdefghijklmnopqrstuvwxyz", 5);
    s[2].bytes = chunked;
    s[2].drop_at = s[2].len - 5; /* before the terminating chunk */
    s[3].bytes = "HTTP/1.1 200 OK\r\n\r\nclose-delimited body";
    s[3].close_after = true;
    setup(s, 4);
    CHECK_EQ(cph_http1_post(&g_c, &rq, &rs), CPH_TR_IO);
    CHECK_EQ(rs.http_status, 200); /* status kept for diagnostics, the error decides */
    CHECK(!g_c.connected);
    CHECK_EQ(g_srv.closes, 1);
    CHECK_EQ(cph_http1_post(&g_c, &rq, &rs), CPH_TR_OK); /* a fresh connection */
    CHECK_STR(rs.body, "ok");
    CHECK_EQ(g_srv.connects, 2);
    CHECK_EQ(cph_http1_post(&g_c, &rq, &rs), CPH_TR_IO);
    CHECK(!g_c.connected);
    CHECK_EQ(cph_http1_post(&g_c, &rq, &rs), CPH_TR_OK);
    CHECK_STR(rs.body, "close-delimited body");
    CHECK(!g_c.connected); /* close-delimited: never reused */
}

static void test_stale_keepalive_retry(void)
{
    fh_resp_t s[3];
    cph_http_request_t rq = mkreq("{}", 5000);
    cph_http_response_t rs = mkresp();
    memset(s, 0, sizeof(s));
    s[0].bytes = "HTTP/1.1 200 OK\r\nContent-Length: 1\r\n\r\na";
    s[1].bytes = "HTTP/1.1 200 OK\r\nContent-Length: 1\r\n\r\nb";
    s[2].bytes = "HTTP/1.1 200 OK\r\nContent-Length: 1\r\n\r\nc";
    setup(s, 3);
    g_srv.close_idle = true;
    CHECK_EQ(cph_http1_post(&g_c, &rq, &rs), CPH_TR_OK);
    CHECK(g_c.connected); /* the client does not know yet */
    CHECK_EQ(cph_http1_post(&g_c, &rq, &rs), CPH_TR_OK);
    CHECK_STR(rs.body, "b");
    CHECK_EQ(g_c.stale_retries, 1);
    CHECK_EQ(g_srv.connects, 2);
}

static size_t g_pull_pos;
static const char g_upload[] = "RIFF....WAVEfmt binary upload of some length";
static size_t pull(void *user, char *buf, size_t cap)
{
    size_t n = sizeof(g_upload) - 1 - g_pull_pos;
    (void)user;
    if (n > cap) {
        n = cap;
    }
    if (n > 5) {
        n = 5;
    }
    memcpy(buf, g_upload + g_pull_pos, n);
    g_pull_pos += n;
    return n;
}

static void test_body_read_upload(void)
{
    fh_resp_t s[2];
    cph_http_request_t rq = mkreq("", 5000);
    cph_http_response_t rs = mkresp();
    memset(s, 0, sizeof(s));
    s[0].bytes = "HTTP/1.1 200 OK\r\nContent-Length: 1\r\n\r\na";
    s[1].bytes = "HTTP/1.1 200 OK\r\nContent-Length: 1\r\n\r\nb";
    setup(s, 2);
    rq.body = NULL;
    rq.body_read = pull;
    rq.body_len = sizeof(g_upload) - 1;
    g_pull_pos = 0;
    CHECK_EQ(cph_http1_post(&g_c, &rq, &rs), CPH_TR_OK);
    REQUIRE(fh_request(&g_srv, 0, g_reqbuf, sizeof(g_reqbuf)));
    CHECK(strstr(g_reqbuf, "\r\n\r\n" "RIFF....WAVEfmt binary upload of some length") != NULL);
    /* a stale connection with a pulled body is NOT retried (the source cannot be replayed) */
    g_srv.close_idle = true;
    g_srv.server_closed = true;
    g_pull_pos = 0;
    CHECK_EQ(cph_http1_post(&g_c, &rq, &rs), CPH_TR_IO);
    CHECK_EQ(g_c.stale_retries, 0);
}

/* Review #6: hard deadline. Every stream call gets at most one slice and post() returns no later than
 * deadline + one slice, also against a trickling server, a server that never answers and a peer that
 * accepts no data. */
static void test_hard_deadline(void)
{
    static char big[3000];
    static char resp[3200];
    fh_resp_t s[1];
    cph_http_request_t rq = mkreq("{}", 2000);
    cph_http_response_t rs = mkresp();
    uint32_t t0;
    memset(big, 'x', sizeof(big) - 1);
    snprintf(resp, sizeof(resp), "HTTP/1.1 200 OK\r\nContent-Length: %u\r\n\r\n%s", (unsigned)strlen(big), big);
    /* trickle: one byte per 30 ms (3000 bytes would take 90 s) */
    memset(s, 0, sizeof(s));
    s[0].bytes = resp;
    setup(s, 1);
    g_srv.read_chunk = 1;
    g_srv.read_advance_ms = 30;
    t0 = g_now;
    CHECK_EQ(cph_http1_post(&g_c, &rq, &rs), CPH_TR_TIMEOUT);
    CHECK(g_now - t0 <= 2000u + 100u);
    CHECK(g_srv.max_timeout_ms <= 100u);
    CHECK(!g_c.connected);
    /* never answers */
    memset(s, 0, sizeof(s));
    s[0].bytes = "";
    s[0].no_answer = true;
    setup(s, 1);
    t0 = g_now;
    CHECK_EQ(cph_http1_post(&g_c, &rq, &rs), CPH_TR_TIMEOUT);
    CHECK(g_now - t0 <= 2000u + 100u);
    CHECK(g_now - t0 >= 2000u);
    CHECK(g_srv.max_timeout_ms <= 100u);
    CHECK(g_srv.max_connect_timeout_ms <= 2000u); /* connect: min(remaining, connect_timeout_ms) */
    /* peer accepts nothing */
    setup(s, 1);
    g_srv.write_block = true;
    t0 = g_now;
    CHECK_EQ(cph_http1_post(&g_c, &rq, &rs), CPH_TR_TIMEOUT);
    CHECK(g_now - t0 <= 2000u + 100u);
    CHECK(!g_c.connected); /* half a request: dropped */
    /* slow connect eats the budget: connect gets the remaining time, the rest is a timeout */
    setup(s, 1);
    g_srv.connect_delay_ms = 1990;
    t0 = g_now;
    CHECK_EQ(cph_http1_post(&g_c, &rq, &rs), CPH_TR_TIMEOUT);
    CHECK(g_now - t0 <= 2000u + 100u);
}

static void test_stall_and_abort(void)
{
    static char resp[2048];
    fh_resp_t s[2];
    cph_http_request_t rq = mkreq("{}", 20000);
    cph_http_response_t rs = mkresp();
    uint32_t t0;
    memset(s, 0, sizeof(s));
    s[0].len = chunked_body(resp, sizeof(resp), "data: {\"a\":1}\n\ndata: {\"b\":2}\n\n", 8);
    s[0].bytes = resp;
    s[0].stall_at = s[0].len - 20; /* inside the second event */
    s[1] = s[0];
    s[1].stall_at = 0;
    setup(s, 2);
    rq.stall_timeout_ms = 500;
    rs.on_chunk = on_chunk;
    g_chunks_len = 0;
    g_abort_after_first = false;
    t0 = g_now;
    CHECK_EQ(cph_http1_post(&g_c, &rq, &rs), CPH_TR_TIMEOUT);
    CHECK(g_now - t0 < 1000u); /* the stall limit, not the 20 s deadline */
    CHECK(g_chunks_len > 0);
    CHECK(!g_c.connected);
    /* abort from on_chunk */
    g_chunks_len = 0;
    g_chunk_calls = 0;
    g_abort_after_first = true;
    CHECK_EQ(cph_http1_post(&g_c, &rq, &rs), CPH_TR_ABORTED);
    CHECK_EQ(g_chunk_calls, 1);
    CHECK(!g_c.connected);
    g_abort_after_first = false;
}

static void test_malformed_and_limits(void)
{
    static const char *const bad[] = {
        "HTTP/1.1 2OO OK\r\n\r\n",
        "HTTP/2 200 OK\r\n\r\n",
        "ICY 200 OK\r\n\r\n",
        "HTTP/1.1 200 OK\r\nContent-Length: 5\r\nContent-Length: 6\r\n\r\nhello!",
        "HTTP/1.1 200 OK\r\nContent-Length: -1\r\n\r\n",
        "HTTP/1.1 200 OK\r\nTransfer-Encoding: gzip\r\n\r\n",
        "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\nzz\r\n",
        "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n3\r\nabcdef\r\n0\r\n\r\n",
        "HTTP/1.1 101 Switching Protocols\r\n\r\n",
        "HTTP/1.1 200 OK\r\nno colon line\r\n\r\n",
    };
    size_t i;
    for (i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        fh_resp_t s[1];
        cph_http_request_t rq = mkreq("{}", 3000);
        cph_http_response_t rs = mkresp();
        memset(s, 0, sizeof(s));
        s[0].bytes = bad[i];
        s[0].close_after = true;
        setup(s, 1);
        CHECK_EQ(cph_http1_post(&g_c, &rq, &rs), CPH_TR_IO);
        CHECK(!g_c.connected);
    }
    /* 100 Continue is skipped; a body bigger than the buffer is truncated, the rest drained (reusable) */
    {
        static char big[6000], resp[6200];
        fh_resp_t s[2];
        cph_http_request_t rq = mkreq("{}", 3000);
        cph_http_response_t rs = mkresp();
        memset(big, 'y', sizeof(big) - 1);
        snprintf(resp, sizeof(resp), "HTTP/1.1 100 Continue\r\n\r\nHTTP/1.1 500 Internal\r\nContent-Length: %u\r\n\r\n%s",
                 (unsigned)strlen(big), big);
        memset(s, 0, sizeof(s));
        s[0].bytes = resp;
        s[1].bytes = "HTTP/1.1 200 OK\r\nConnection: close\r\nContent-Length: 2\r\n\r\nok";
        setup(s, 2);
        g_srv.read_chunk = 64;
        CHECK_EQ(cph_http1_post(&g_c, &rq, &rs), CPH_TR_OK);
        CHECK_EQ(rs.http_status, 500);
        CHECK(rs.truncated);
        CHECK_EQ(rs.body_len, sizeof(g_body) - 1);
        CHECK(g_c.connected);
        CHECK_EQ(cph_http1_post(&g_c, &rq, &rs), CPH_TR_OK);
        CHECK_EQ(g_srv.connects, 1);
        CHECK(!g_c.connected); /* Connection: close honoured */
    }
    /* HTTP/1.0 response: not reused */
    {
        fh_resp_t s[1];
        cph_http_request_t rq = mkreq("{}", 3000);
        cph_http_response_t rs = mkresp();
        memset(s, 0, sizeof(s));
        s[0].bytes = "HTTP/1.0 200 OK\r\nContent-Length: 2\r\n\r\nok";
        setup(s, 1);
        CHECK_EQ(cph_http1_post(&g_c, &rq, &rs), CPH_TR_OK);
        CHECK(!g_c.connected);
    }
}

static void test_connect_errors(void)
{
    fh_resp_t s[1];
    cph_http_request_t rq = mkreq("{}", 3000);
    cph_http_response_t rs = mkresp();
    memset(s, 0, sizeof(s));
    s[0].bytes = "HTTP/1.1 200 OK\r\nContent-Length: 0\r\n\r\n";
    setup(s, 1);
    g_srv.connect_failures = 1;
    g_srv.connect_err = CPH_ST_TLS;
    CHECK_EQ(cph_http1_post(&g_c, &rq, &rs), CPH_TR_TLS);
    CHECK_EQ(rs.http_status, 0);
    setup(s, 1);
    g_srv.connect_failures = 1;
    g_srv.connect_err = CPH_ST_CONNECT;
    CHECK_EQ(cph_http1_post(&g_c, &rq, &rs), CPH_TR_CONNECT);
    setup(s, 1);
    g_srv.connect_failures = 1;
    g_srv.connect_err = CPH_ST_TIMEOUT;
    CHECK_EQ(cph_http1_post(&g_c, &rq, &rs), CPH_TR_TIMEOUT);
    /* config validation */
    {
        cph_http1_cfg_t cfg;
        cph_http1_cfg_defaults(&cfg);
        cfg.slice_ms = 10;
        CHECK_EQ(cph_http1_init(&g_c, &cfg, fh_stream(&g_srv), clock_iface()), CPH_ERR_CONFIG);
        cph_http1_cfg_defaults(&cfg);
        cfg.user_agent = "a\r\nb";
        CHECK_EQ(cph_http1_init(&g_c, &cfg, fh_stream(&g_srv), clock_iface()), CPH_ERR_CONFIG);
    }
}

static fake_http_t g_srv2, g_srv3;

static void test_pool(void)
{
    static cph_http1_pool_t pool;
    fh_resp_t s[4];
    cph_stream_t st[2];
    cph_transport_t tr;
    cph_http_request_t a = mkreq("{}", 3000), b = mkreq("{}", 3000), c = mkreq("{}", 3000);
    cph_http_response_t rs = mkresp();
    size_t i;
    memset(s, 0, sizeof(s));
    for (i = 0; i < 4; i++) {
        s[i].bytes = "HTTP/1.1 200 OK\r\nContent-Length: 2\r\n\r\nok";
    }
    g_now = 0;
    fh_init(&g_srv2, &g_now, s, 4);
    fh_init(&g_srv3, &g_now, s, 4);
    st[0] = fh_stream(&g_srv2);
    st[1] = fh_stream(&g_srv3);
    REQUIRE(cph_http1_pool_init(&pool, NULL, st, 2, clock_iface()) == CPH_OK);
    tr = cph_http1_pool_transport(&pool);
    b.url = "https://api.elevenlabs.io/v1/text-to-speech/x/stream";
    c.url = "https://api.deepgram.com/v1/listen";
    CHECK_EQ(tr.post(tr.ctx, &a, &rs), CPH_TR_OK);
    g_now += 10;
    CHECK_EQ(tr.post(tr.ctx, &b, &rs), CPH_TR_OK);
    g_now += 10;
    CHECK_EQ(tr.post(tr.ctx, &a, &rs), CPH_TR_OK);
    g_now += 10;
    CHECK_EQ(tr.post(tr.ctx, &b, &rs), CPH_TR_OK);
    CHECK_EQ(g_srv2.connects, 1); /* anthropic stays on slot 0 */
    CHECK_EQ(g_srv3.connects, 1); /* elevenlabs on slot 1 */
    CHECK_EQ(pool.conn[0].reuses, 1);
    g_now += 10;
    CHECK_EQ(tr.post(tr.ctx, &c, &rs), CPH_TR_OK);
    CHECK_EQ(g_srv2.connects, 2); /* least recently used (anthropic) evicted */
    CHECK_STR(g_srv2.host, "api.deepgram.com");
    cph_http1_pool_close(&pool);
    CHECK(!pool.conn[0].connected && !pool.conn[1].connected);
}

/* Random / mutated responses: never a crash, never success for a response the parser could not frame. */
static void test_fuzz(void)
{
    static const char *const seeds[] = {
        "HTTP/1.1 200 OK\r\nContent-Length: 5\r\n\r\nhello",
        "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n5\r\nhello\r\n0\r\n\r\n",
        "HTTP/1.1 401 Unauthorized\r\nContent-Length: 2\r\nRetry-After: 3\r\n\r\n{}",
        "HTTP/1.1 100 Continue\r\n\r\nHTTP/1.1 200 OK\r\nContent-Length: 1\r\n\r\nx"};
    static char buf[512];
    uint32_t rng = 99;
    unsigned it;
    for (it = 0; it < 20000; it++) {
        fh_resp_t s[1];
        cph_http_request_t rq = mkreq("{}", 1000);
        cph_http_response_t rs = mkresp();
        const char *sd = seeds[it % 4];
        size_t n = strlen(sd), m, k;
        memcpy(buf, sd, n);
        m = 1 + (rng % 4);
        for (k = 0; k < m; k++) {
            rng ^= rng << 13;
            rng ^= rng >> 17;
            rng ^= rng << 5;
            switch (rng % 3) {
            case 0: buf[rng % n] = (char)(rng >> 8); break;
            case 1: if (n > 1) { n--; } break;
            default: if (n < sizeof(buf) - 1) { buf[n++] = (char)(rng >> 16); } break;
            }
        }
        memset(s, 0, sizeof(s));
        s[0].bytes = buf;
        s[0].len = n;
        s[0].close_after = (it & 1u) != 0;
        setup(s, 1);
        (void)cph_http1_post(&g_c, &rq, &rs);
        CHECK(rs.body_len < rs.body_cap && rs.body[rs.body_len] == '\0');
        CHECK(rs.err != CPH_TR_OK || rs.http_status >= 200);
    }
    printf("    20000 HTTP response fuzz iterations\n");
}

int main(void)
{
    heap_meter_install();
    RUN(test_url_parse);
    RUN(test_status_is_not_an_error);
    RUN(test_request_format_and_secret);
    RUN(test_chunked_every_split);
    RUN(test_incomplete_body);
    RUN(test_stale_keepalive_retry);
    RUN(test_body_read_upload);
    RUN(test_hard_deadline);
    RUN(test_stall_and_abort);
    RUN(test_malformed_and_limits);
    RUN(test_connect_errors);
    RUN(test_pool);
    RUN(test_fuzz);
    CHECK_EQ(heap_meter_live_blocks(), 0);
    return test_summary("test_http1");
}
