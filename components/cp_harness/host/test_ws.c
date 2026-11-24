#include <stdlib.h>

#include "cph_stt_stream.h"
#include "cph_ws.h"
#include "fake_stream.h"
#include "heap_meter.h"
#include "test_util.h"

static uint32_t g_now = 1000;
static uint32_t g_rng_state = 42;
static fake_ws_server_t g_srv;
static cph_ws_t g_ws;

static uint32_t clk(void *ctx)
{
    (void)ctx;
    return g_now;
}

static cph_clock_t test_clock(void)
{
    cph_clock_t c;
    c.now_ms = clk;
    c.ctx = NULL;
    return c;
}

static void hex20(const uint8_t *d, char *out)
{
    size_t i;
    for (i = 0; i < 20; i++) {
        sprintf(out + 2 * i, "%02x", d[i]);
    }
}

static void test_sha1_base64_accept(void)
{
    uint8_t d[20];
    char h[41], b[64];
    static uint8_t million[1000000];
    cph_sha1((const uint8_t *)"abc", 3, d);
    hex20(d, h);
    CHECK_STR(h, "a9993e364706816aba3e25717850c26c9cd0d89d");
    cph_sha1((const uint8_t *)"", 0, d);
    hex20(d, h);
    CHECK_STR(h, "da39a3ee5e6b4b0d3255bfef95601890afd80709");
    cph_sha1((const uint8_t *)"abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq", 56, d);
    hex20(d, h);
    CHECK_STR(h, "84983e441c3bd26ebaae4aa1f95129e5e54670f1");
    memset(million, 'a', sizeof(million));
    cph_sha1(million, sizeof(million), d);
    hex20(d, h);
    CHECK_STR(h, "34aa973cd4c4daa4f61eeb2bdbad27316534016f");
    CHECK_EQ(cph_base64_encode((const uint8_t *)"f", 1, b, sizeof(b)), 4);
    CHECK_STR(b, "Zg==");
    cph_base64_encode((const uint8_t *)"fo", 2, b, sizeof(b));
    CHECK_STR(b, "Zm8=");
    cph_base64_encode((const uint8_t *)"foobar", 6, b, sizeof(b));
    CHECK_STR(b, "Zm9vYmFy");
    CHECK_EQ(cph_base64_encode((const uint8_t *)"foobar", 6, b, 8), 0);
    /* RFC 6455 section 1.3 example */
    cph_ws_accept_for_key("dGhlIHNhbXBsZSBub25jZQ==", b);
    CHECK_STR(b, "s3pPLMBiTxaQ9kYGzzhZRbK+xOo=");
}

static cph_ws_err_t connect_default(void)
{
    static const cph_header_t hdr[] = {{"Authorization", "Token sk-dg-SECRET", true}};
    return cph_ws_connect(&g_ws, fs_stream(&g_srv), test_rng(&g_rng_state), test_clock(), "api.deepgram.com", 443, true,
                          "/v1/listen?model=nova-3", hdr, 1, 0, 3000);
}

static void test_handshake_good(void)
{
    size_t i;
    fs_init(&g_srv, &g_now);
    g_srv.read_chunk = 1; /* response header split over many reads */
    REQUIRE(connect_default() == CPH_WS_OK);
    CHECK_EQ(g_ws.state, CPH_WSS_OPEN);
    CHECK_STR(g_srv.host, "api.deepgram.com");
    CHECK_EQ(g_srv.port, 443);
    CHECK(g_srv.tls);
    CHECK(strncmp(g_srv.request, "GET /v1/listen?model=nova-3 HTTP/1.1\r\nHost: api.deepgram.com\r\n", 61) == 0);
    CHECK(strstr(g_srv.request, "\r\nUpgrade: websocket\r\n") != NULL);
    CHECK(strstr(g_srv.request, "\r\nConnection: Upgrade\r\n") != NULL);
    CHECK(strstr(g_srv.request, "\r\nSec-WebSocket-Version: 13\r\n") != NULL);
    CHECK(strstr(g_srv.request, "\r\nAuthorization: Token sk-dg-SECRET\r\n") != NULL);
    CHECK(strstr(g_srv.request, "Sec-WebSocket-Extensions") == NULL);
    {
        const char *k = strstr(g_srv.request, "Sec-WebSocket-Key: ");
        REQUIRE(k != NULL);
        CHECK(k[19 + 22] == '=' && k[19 + 23] == '=' && k[19 + 24] == '\r'); /* 16 random bytes in base64 */
    }
    /* the scratch that held the key is wiped */
    for (i = 0; i + 6 <= sizeof(g_ws.hs); i++) {
        CHECK(memcmp(g_ws.hs + i, "SECRET", 6) != 0);
    }
    CHECK_EQ(cph_ws_close(&g_ws, 1000, 500), CPH_WS_OK);
    CHECK_EQ(g_srv.client_close_code, 1000);
    CHECK(!g_srv.connected);
    /* non-default port appears in Host */
    fs_init(&g_srv, &g_now);
    REQUIRE(cph_ws_connect(&g_ws, fs_stream(&g_srv), test_rng(&g_rng_state), test_clock(), "127.0.0.1", 8080, false, "/x",
                           NULL, 0, 0, 3000) == CPH_WS_OK);
    CHECK(strstr(g_srv.request, "Host: 127.0.0.1:8080\r\n") != NULL);
    cph_ws_abort(&g_ws);
}

static void test_handshake_failures(void)
{
    static const struct {
        const char *resp;
        cph_ws_err_t expect;
        int status;
    } cases[] = {
        {"HTTP/1.1 401 Unauthorized\r\nContent-Length: 0\r\n\r\n", CPH_WS_HANDSHAKE, 401},
        {"HTTP/1.1 400 Bad Request\r\n\r\n", CPH_WS_HANDSHAKE, 400},
        {"HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
         "Sec-WebSocket-Accept: AAAAAAAAAAAAAAAAAAAAAAAAAAA=\r\n\r\n",
         CPH_WS_HANDSHAKE, 101},
        {"HTTP/1.1 101 Switching Protocols\r\nConnection: Upgrade\r\n\r\n", CPH_WS_HANDSHAKE, 101},
        {"garbage\r\n\r\n", CPH_WS_HANDSHAKE, 0},
    };
    size_t i;
    for (i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        fs_init(&g_srv, &g_now);
        g_srv.handshake_override = cases[i].resp;
        CHECK_EQ(connect_default(), cases[i].expect);
        CHECK_EQ(g_ws.http_status, cases[i].status);
        CHECK(!g_srv.connected);
    }
    /* server selects an extension we never offered */
    {
        static char resp[512];
        fs_init(&g_srv, &g_now);
        g_srv.handshake_override = resp;
        /* accept cannot be known before the key: test the extension check with a correct accept */
        g_rng_state = 7;
        {
            uint32_t st = 7;
            uint8_t raw[16];
            char key[32], acc[29];
            test_rng(&st).fill(&st, raw, 16);
            cph_base64_encode(raw, 16, key, sizeof(key));
            cph_ws_accept_for_key(key, acc);
            snprintf(resp, sizeof(resp),
                     "HTTP/1.1 101 OK\r\nUpgrade: WebSocket\r\nConnection: keep-alive, Upgrade\r\nSec-WebSocket-Accept: "
                     "%s\r\nSec-WebSocket-Extensions: permessage-deflate\r\n\r\n",
                     acc);
        }
        CHECK_EQ(connect_default(), CPH_WS_HANDSHAKE);
        /* same response without the extension is accepted (case-insensitive tokens) */
        {
            uint32_t st = 7;
            uint8_t raw[16];
            char key[32], acc[29];
            test_rng(&st).fill(&st, raw, 16);
            cph_base64_encode(raw, 16, key, sizeof(key));
            cph_ws_accept_for_key(key, acc);
            snprintf(resp, sizeof(resp),
                     "HTTP/1.1 101 OK\r\nupgrade: WebSocket\r\nCONNECTION: keep-alive, Upgrade\r\nsec-websocket-accept: "
                     "%s\r\n\r\n",
                     acc);
        }
        fs_init(&g_srv, &g_now);
        g_srv.handshake_override = resp;
        g_rng_state = 7;
        CHECK_EQ(connect_default(), CPH_WS_OK);
        cph_ws_abort(&g_ws);
    }
    /* connect failure, timeout without response, bad arguments */
    fs_init(&g_srv, &g_now);
    g_srv.connect_failures = 1;
    CHECK_EQ(connect_default(), CPH_WS_CONNECT);
    fs_init(&g_srv, &g_now);
    g_srv.handshake_override = "";
    CHECK_EQ(connect_default(), CPH_WS_TIMEOUT);
    CHECK_EQ(cph_ws_connect(&g_ws, fs_stream(&g_srv), test_rng(&g_rng_state), test_clock(), "h", 443, true, "no-slash",
                            NULL, 0, 0, 100),
             CPH_WS_BAD_ARG);
    {
        static const cph_header_t bad[] = {{"X", "a\r\nInjected: 1", false}};
        CHECK_EQ(cph_ws_connect(&g_ws, fs_stream(&g_srv), test_rng(&g_rng_state), test_clock(), "h", 443, true, "/",
                                bad, 1, 0, 100),
                 CPH_WS_BAD_ARG);
    }
}

/* Feeds `stream` into a parser in random chunks and collects data messages as "<op>:<payload>|". */
static size_t collect(const uint8_t *stream, size_t len, uint32_t seed, char *out, size_t cap, cph_wsp_event_t *last)
{
    static uint8_t msg[80000]; /* > 65535 to exercise the 64-bit length class */
    cph_ws_parser_t p;
    size_t pos = 0, olen = 0;
    cph_ws_parser_init(&p, msg, sizeof(msg));
    *last = CPH_WSP_NEED_MORE;
    out[0] = '\0';
    while (pos < len) {
        size_t chunk = seed == 0 ? len - pos : 1 + test_rand(&seed) % 17u, c = 0;
        if (chunk > len - pos) {
            chunk = len - pos;
        }
        {
            size_t off = 0;
            while (off < chunk) {
                cph_wsp_event_t e = cph_ws_parser_feed(&p, stream + pos + off, chunk - off, &c);
                off += c;
                if (e == CPH_WSP_TEXT || e == CPH_WSP_BINARY || e == CPH_WSP_PING || e == CPH_WSP_CLOSE) {
                    size_t n = e == CPH_WSP_TEXT || e == CPH_WSP_BINARY ? p.msg_len : p.ctl_len;
                    const uint8_t *d = e == CPH_WSP_TEXT || e == CPH_WSP_BINARY ? p.msg : p.ctl;
                    if (olen + n + 8 < cap) {
                        out[olen++] = (char)('0' + (int)e);
                        out[olen++] = ':';
                        memcpy(out + olen, d, n);
                        olen += n;
                        out[olen++] = '|';
                        out[olen] = '\0';
                    }
                }
                if (e == CPH_WSP_ERROR) {
                    *last = e;
                    return olen;
                }
                if (e != CPH_WSP_NEED_MORE) {
                    *last = e;
                }
                if (c == 0) {
                    break;
                }
            }
        }
        pos += chunk;
    }
    return olen;
}

static void test_frame_sizes_and_chunking(void)
{
    static uint8_t stream[300000];
    static uint8_t payload[70000];
    static char ref[400000], got[400000];
    static const size_t sizes[] = {0, 1, 125, 126, 127, 65535, 65536, 69999};
    size_t n = 0, i;
    cph_wsp_event_t last;
    uint32_t seed;
    for (i = 0; i < sizeof(payload); i++) {
        payload[i] = (uint8_t)('a' + i % 26);
    }
    for (i = 0; i < sizeof(sizes) / sizeof(sizes[0]); i++) {
        n += fs_frame(stream + n, 0x82, payload, sizes[i]);
    }
    /* fragmented text with an interleaved ping */
    n += fs_frame(stream + n, 0x01, (const uint8_t *)"Прив", 8);
    n += fs_frame(stream + n, 0x89, (const uint8_t *)"pi", 2);
    n += fs_frame(stream + n, 0x00, (const uint8_t *)"ет, ", 6);
    n += fs_frame(stream + n, 0x80, (const uint8_t *)"мир", 6);
    n += fs_frame(stream + n, 0x88, (const uint8_t *)"\x03\xe8" "bye", 5);
    collect(stream, n, 0, ref, sizeof(ref), &last);
    CHECK_EQ(last, CPH_WSP_CLOSE);
    CHECK(strstr(ref, "1:Привет, мир|") != NULL);
    CHECK(strstr(ref, "3:pi|") != NULL);
    /* property: any chunking yields the same events */
    for (seed = 1; seed <= 40; seed++) {
        collect(stream, n, seed, got, sizeof(got), &last);
        CHECK(strcmp(ref, got) == 0);
        CHECK_EQ(last, CPH_WSP_CLOSE);
    }
}

static cph_wsp_event_t parse_one(const uint8_t *b, size_t n, cph_ws_parser_t *p, uint8_t *msg, size_t cap)
{
    size_t c;
    cph_wsp_event_t e = CPH_WSP_NEED_MORE;
    size_t pos = 0;
    cph_ws_parser_init(p, msg, cap);
    while (pos < n) {
        e = cph_ws_parser_feed(p, b + pos, n - pos, &c);
        pos += c;
        if (e != CPH_WSP_NEED_MORE || c == 0) {
            break;
        }
    }
    return e;
}

static void test_protocol_violations(void)
{
    static uint8_t msg[256];
    cph_ws_parser_t p;
    uint8_t b[64];
    size_t n;
    /* masked server frame */
    b[0] = 0x81;
    b[1] = 0x81;
    memcpy(b + 2, "\x01\x02\x03\x04x", 5);
    CHECK_EQ(parse_one(b, 7, &p, msg, sizeof(msg)), CPH_WSP_ERROR);
    CHECK_EQ(p.error_code, 1002);
    /* RSV bit */
    n = fs_frame(b, 0xC1, (const uint8_t *)"x", 1);
    CHECK_EQ(parse_one(b, n, &p, msg, sizeof(msg)), CPH_WSP_ERROR);
    /* unknown opcode, fragmented control, oversized control */
    n = fs_frame(b, 0x83, (const uint8_t *)"x", 1);
    CHECK_EQ(parse_one(b, n, &p, msg, sizeof(msg)), CPH_WSP_ERROR);
    n = fs_frame(b, 0x09, (const uint8_t *)"x", 1);
    CHECK_EQ(parse_one(b, n, &p, msg, sizeof(msg)), CPH_WSP_ERROR);
    {
        static uint8_t big[200];
        uint8_t pl[126];
        memset(pl, 'x', sizeof(pl));
        n = fs_frame(big, 0x89, pl, 126);
        CHECK_EQ(parse_one(big, n, &p, msg, sizeof(msg)), CPH_WSP_ERROR);
    }
    /* continuation without start, new message inside a fragmented one */
    n = fs_frame(b, 0x80, (const uint8_t *)"x", 1);
    CHECK_EQ(parse_one(b, n, &p, msg, sizeof(msg)), CPH_WSP_ERROR);
    n = fs_frame(b, 0x01, (const uint8_t *)"a", 1);
    n += fs_frame(b + n, 0x81, (const uint8_t *)"b", 1);
    CHECK_EQ(parse_one(b, n, &p, msg, sizeof(msg)), CPH_WSP_ERROR);
    /* non-minimal 16-bit length, 64-bit length with MSB */
    memcpy(b, "\x82\x7e\x00\x05", 4);
    CHECK_EQ(parse_one(b, 4, &p, msg, sizeof(msg)), CPH_WSP_ERROR);
    memcpy(b, "\x82\x7f\x80\x00\x00\x00\x00\x00\x00\x00", 10);
    CHECK_EQ(parse_one(b, 10, &p, msg, sizeof(msg)), CPH_WSP_ERROR);
    /* oversize message (also across fragments) -> 1009 */
    {
        static uint8_t big[400];
        uint8_t pl[200];
        memset(pl, 'y', sizeof(pl));
        n = fs_frame(big, 0x02, pl, 200);
        n += fs_frame(big + n, 0x80, pl, 100);
        CHECK_EQ(parse_one(big, n, &p, msg, 256), CPH_WSP_ERROR);
        CHECK_EQ(p.error_code, 1009);
    }
    /* invalid UTF-8 text -> 1007, NUL inside text is fine */
    n = fs_frame(b, 0x81, (const uint8_t *)"\xC0\x80", 2);
    CHECK_EQ(parse_one(b, n, &p, msg, sizeof(msg)), CPH_WSP_ERROR);
    CHECK_EQ(p.error_code, 1007);
    n = fs_frame(b, 0x81, (const uint8_t *)"a\0b", 3);
    CHECK_EQ(parse_one(b, n, &p, msg, sizeof(msg)), CPH_WSP_TEXT);
    /* close payload of 1 byte, invalid close code */
    n = fs_frame(b, 0x88, (const uint8_t *)"\x03", 1);
    CHECK_EQ(parse_one(b, n, &p, msg, sizeof(msg)), CPH_WSP_ERROR);
    n = fs_frame(b, 0x88, (const uint8_t *)"\x03\xed", 2); /* 1005 must not be sent */
    CHECK_EQ(parse_one(b, n, &p, msg, sizeof(msg)), CPH_WSP_ERROR);
    n = fs_frame(b, 0x88, NULL, 0);
    CHECK_EQ(parse_one(b, n, &p, msg, sizeof(msg)), CPH_WSP_CLOSE);
    CHECK_EQ(p.close_code, 1005);
    /* after an error the parser stays failed */
    {
        size_t c;
        p.error_code = 1002;
        CHECK_EQ(cph_ws_parser_feed(&p, b, n, &c), CPH_WSP_ERROR);
    }
}

static void test_client_send_masking_and_ping(void)
{
    static uint8_t big[70000];
    static uint8_t frames[2048];
    cph_ws_message_t m;
    size_t n = 0, i;
    fs_init(&g_srv, &g_now);
    g_srv.write_chunk = 13; /* partial writes */
    REQUIRE(connect_default() == CPH_WS_OK);
    for (i = 0; i < sizeof(big); i++) {
        big[i] = (uint8_t)(i * 7u);
    }
    CHECK_EQ(cph_ws_send(&g_ws, CPH_WS_OP_BINARY, big, sizeof(big), 1000), CPH_WS_OK);
    CHECK_EQ(cph_ws_send(&g_ws, CPH_WS_OP_BINARY, big, 126, 1000), CPH_WS_OK);
    CHECK_EQ(cph_ws_send(&g_ws, CPH_WS_OP_TEXT, (const uint8_t *)"{\"type\":\"KeepAlive\"}", 20, 1000), CPH_WS_OK);
    CHECK(g_srv.mask_ok);
    CHECK_EQ(g_srv.audio_bytes, sizeof(big) + 126);
    CHECK(memcmp(g_srv.audio, big, sizeof(big)) == 0); /* unmasked by the server == original */
    CHECK(strstr(g_srv.texts, "{\"type\":\"KeepAlive\"}") != NULL);
    /* server ping is answered, pong ignored, then a text message */
    n += fs_frame(frames + n, 0x89, (const uint8_t *)"hb", 2);
    n += fs_frame(frames + n, 0x8A, NULL, 0);
    n += fs_text(frames + n, "{\"type\":\"Metadata\"}");
    fs_push(&g_srv, frames, n);
    {
        size_t frames_before = g_srv.frames;
        CHECK_EQ(cph_ws_recv(&g_ws, &m, 1000), CPH_WS_OK);
        CHECK_EQ(m.type, CPH_WS_OP_TEXT);
        CHECK(m.len == 19 && memcmp(m.data, "{\"type\":\"Metadata\"}", 19) == 0);
        CHECK_EQ(g_srv.frames, frames_before + 1); /* the pong */
    }
    /* nothing more: timeout */
    CHECK_EQ(cph_ws_recv(&g_ws, &m, 100), CPH_WS_TIMEOUT);
    /* server-initiated close */
    n = fs_frame(frames, 0x88, (const uint8_t *)"\x03\xe9", 2);
    fs_push(&g_srv, frames, n);
    CHECK_EQ(cph_ws_recv(&g_ws, &m, 100), CPH_WS_CLOSED);
    CHECK_EQ(g_ws.close_code, 1001);
    CHECK_EQ(g_srv.client_close_code, 1001); /* echoed */
    CHECK_EQ(cph_ws_send(&g_ws, CPH_WS_OP_TEXT, (const uint8_t *)"x", 1, 100), CPH_WS_CLOSED);
}

static void test_client_protocol_error_and_drop(void)
{
    uint8_t b[32];
    cph_ws_message_t m;
    size_t n;
    fs_init(&g_srv, &g_now);
    REQUIRE(connect_default() == CPH_WS_OK);
    b[0] = 0x81;
    b[1] = 0x81; /* masked server frame */
    memcpy(b + 2, "abcdx", 5);
    fs_push(&g_srv, b, 7);
    CHECK_EQ(cph_ws_recv(&g_ws, &m, 100), CPH_WS_PROTOCOL);
    CHECK_EQ(g_srv.client_close_code, 1002);
    /* abrupt EOF */
    fs_init(&g_srv, &g_now);
    REQUIRE(connect_default() == CPH_WS_OK);
    g_srv.dropped = true;
    CHECK_EQ(cph_ws_recv(&g_ws, &m, 100), CPH_WS_IO);
    CHECK_EQ(g_ws.close_code, 1006);
    /* oversize message with a small max_message */
    fs_init(&g_srv, &g_now);
    REQUIRE(cph_ws_connect(&g_ws, fs_stream(&g_srv), test_rng(&g_rng_state), test_clock(), "h", 443, true, "/", NULL, 0,
                           1024, 1000) == CPH_WS_OK);
    {
        static uint8_t big[3000], pl[2000];
        memset(pl, 'a', sizeof(pl));
        n = fs_frame(big, 0x81, pl, sizeof(pl));
        fs_push(&g_srv, big, n);
    }
    CHECK_EQ(cph_ws_recv(&g_ws, &m, 100), CPH_WS_PROTOCOL);
    CHECK_EQ(g_srv.client_close_code, 1009);
}

static void test_fuzz_frame_parser(void)
{
    static uint8_t msg[4096];
    static uint8_t buf[2048];
    uint32_t seed = 0xABCDEFu;
    unsigned it, events = 0;
    for (it = 0; it < 150000u; it++) {
        cph_ws_parser_t p;
        size_t len = 1 + test_rand(&seed) % sizeof(buf), pos = 0, i;
        if (it % 3 == 0) {
            for (i = 0; i < len; i++) {
                buf[i] = (uint8_t)test_rand(&seed);
            }
        } else {
            /* mostly-valid frames with random mutations */
            size_t n = 0;
            while (n + 140 < len) {
                uint8_t pl[128];
                size_t pls = test_rand(&seed) % 128u;
                for (i = 0; i < pls; i++) {
                    pl[i] = (uint8_t)('a' + test_rand(&seed) % 26u);
                }
                n += fs_frame(buf + n, (uint8_t)(0x80u | (test_rand(&seed) % 3u)), pl, pls);
            }
            len = n > 0 ? n : 1;
            for (i = 0; i < 1 + test_rand(&seed) % 3u; i++) {
                buf[test_rand(&seed) % len] = (uint8_t)test_rand(&seed);
            }
        }
        cph_ws_parser_init(&p, msg, 1 + test_rand(&seed) % sizeof(msg));
        while (pos < len) {
            size_t c = 0, chunk = 1 + test_rand(&seed) % 64u;
            cph_wsp_event_t e;
            if (chunk > len - pos) {
                chunk = len - pos;
            }
            e = cph_ws_parser_feed(&p, buf + pos, chunk, &c);
            CHECK(c <= chunk);
            if (p.msg_len > p.msg_cap || p.ctl_len > sizeof(p.ctl)) {
                CHECK(0);
            }
            if (e == CPH_WSP_ERROR) {
                CHECK(p.error_code == 1002 || p.error_code == 1007 || p.error_code == 1009);
                break;
            }
            if (e != CPH_WSP_NEED_MORE) {
                events++;
            }
            pos += c;
            if (c == 0 && e == CPH_WSP_NEED_MORE) {
                break;
            }
        }
    }
    printf("    150000 parser fuzz iterations, %u events\n", events);
    CHECK(events > 1000);
}

static void test_fuzz_deepgram_parser(void)
{
    static const char *const seeds[] = {
        "{\"type\":\"Results\",\"channel_index\":[0,1],\"duration\":1.2,\"start\":0.0,\"is_final\":true,"
        "\"speech_final\":true,\"channel\":{\"alternatives\":[{\"transcript\":\"привет робот\",\"confidence\":0.98,"
        "\"words\":[{\"word\":\"привет\",\"start\":0.1,\"end\":0.5,\"confidence\":0.99}]}]},"
        "\"metadata\":{\"request_id\":\"r\"},\"from_finalize\":false}",
        "{\"type\":\"UtteranceEnd\",\"channel\":[0,1],\"last_word_end\":2.5}",
        "{\"type\":\"SpeechStarted\",\"channel\":[0],\"timestamp\":0.3}",
        "{\"type\":\"Metadata\",\"transaction_key\":\"x\",\"request_id\":\"y\",\"created\":\"z\",\"duration\":3.0,\"channels\":1}",
        "{\"type\":\"Error\",\"variant\":\"x\",\"description\":\"bad audio\"}",
    };
    static char buf[4096];
    uint32_t seed = 99;
    unsigned it, ok = 0;
    for (it = 0; it < 120000u; it++) {
        const char *s = seeds[test_rand(&seed) % 5u];
        size_t len = strlen(s), k, ops = 1 + test_rand(&seed) % 4u;
        cph_stt_event_t ev;
        memcpy(buf, s, len);
        for (k = 0; k < ops && len > 0; k++) {
            size_t pos = test_rand(&seed) % len;
            switch (test_rand(&seed) % 3u) {
            case 0: buf[pos] = (char)test_rand(&seed); break;
            case 1: len = pos; break;
            default:
                if (len + 4 < sizeof(buf)) {
                    memmove(buf + pos + 4, buf + pos, len - pos);
                    memcpy(buf + pos, "\"\\u", 3);
                    buf[pos + 3] = '{';
                    len += 4;
                }
            }
        }
        if (cph_deepgram_live_parse(buf, len, &ev)) {
            ok++;
            CHECK(ev.text_len <= CPH_TRANSCRIPT_MAX_BYTES);
            CHECK(strlen(ev.text) == ev.text_len);
            CHECK((unsigned)ev.type <= (unsigned)CPH_SE_CLOSED);
        }
        if (heap_meter_live_blocks() != 0) {
            CHECK(0);
            break;
        }
    }
    printf("    120000 Deepgram message fuzz iterations, %u parsed\n", ok);
    CHECK(ok > 1000);
}

/* Review #2: a server that floods PONG/PING frames (each read succeeds, the clock advances slowly)
 * must not keep cph_ws_recv inside past its deadline. Before the fix the deadline was only checked
 * after an idle read: recv returned only when the flood ended (here after ~20 s instead of ~1 s). */
static void test_recv_deadline_under_control_flood(void)
{
    static uint8_t pong[16], ping[16];
    cph_ws_message_t m;
    uint32_t t0;
    size_t n;
    /* slow trickle: every successful read costs 5 ms, 4000 pongs available */
    fs_init(&g_srv, &g_now);
    REQUIRE(connect_default() == CPH_WS_OK);
    n = fs_frame(pong, 0x8A, NULL, 0);
    g_srv.flood = pong;
    g_srv.flood_len = n;
    g_srv.flood_max = 4000;
    g_srv.read_chunk = 64;
    g_srv.read_advance_ms = 5;
    t0 = g_now;
    CHECK_EQ(cph_ws_recv(&g_ws, &m, 1000), CPH_WS_TIMEOUT);
    CHECK(g_now - t0 <= 1000u + 5u);          /* deadline + one read slice */
    CHECK(g_srv.flood_done < g_srv.flood_max); /* returned before the flood ended */
    CHECK_EQ(g_ws.state, CPH_WSS_OPEN);       /* a flood is not a protocol error */
    /* instant flood (clock does not move): the per-call control frame cap returns */
    fs_init(&g_srv, &g_now);
    REQUIRE(connect_default() == CPH_WS_OK);
    n = fs_frame(ping, 0x89, (const uint8_t *)"p", 1);
    g_srv.flood = ping;
    g_srv.flood_len = n;
    g_srv.flood_max = 100000;
    g_srv.read_chunk = 64;
    t0 = g_now;
    CHECK_EQ(cph_ws_recv(&g_ws, &m, 1000), CPH_WS_TIMEOUT);
    CHECK(g_srv.flood_done <= 64u + 1u);
    CHECK(g_now == t0);
    /* a real message behind a short burst still arrives */
    fs_init(&g_srv, &g_now);
    REQUIRE(connect_default() == CPH_WS_OK);
    {
        static uint8_t burst[4096];
        unsigned i;
        n = 0;
        for (i = 0; i < 20; i++) {
            n += fs_frame(burst + n, 0x8A, NULL, 0);
        }
        n += fs_text(burst + n, "{\"type\":\"Metadata\"}");
        fs_push(&g_srv, burst, n);
    }
    CHECK_EQ(cph_ws_recv(&g_ws, &m, 1000), CPH_WS_OK);
    CHECK_EQ(m.type, CPH_WS_OP_TEXT);
}

/* send against a peer that accepts nothing: returns TIMEOUT within timeout + one slice, connection kept
 * (busy), nothing half-sent; a cut after a partial frame is IO (tx_partial). */
static void test_send_blocked_peer(void)
{
    static uint8_t data[4000];
    uint32_t t0;
    fs_init(&g_srv, &g_now);
    REQUIRE(connect_default() == CPH_WS_OK);
    g_srv.write_block = true;
    t0 = g_now;
    CHECK_EQ(cph_ws_send(&g_ws, CPH_WS_OP_BINARY, data, sizeof(data), 200), CPH_WS_IO);
    CHECK(g_now - t0 <= 200u + 200u);
    CHECK_EQ(g_ws.state, CPH_WSS_CLOSED); /* review 3 #8: dropped, never "busy but open" */
    CHECK_EQ(cph_ws_send(&g_ws, CPH_WS_OP_BINARY, data, sizeof(data), 200), CPH_WS_CLOSED);
    /* TLS-style partial record: 5 bytes of the frame are on the wire although "nothing" was written.
     * Before: TIMEOUT (busy), and the next send started a new frame after them -> garbage on the wire. */
    fs_init(&g_srv, &g_now);
    REQUIRE(connect_default() == CPH_WS_OK);
    g_srv.tls_partial = 5;
    {
        size_t frames = g_srv.frames;
        CHECK_EQ(cph_ws_send(&g_ws, CPH_WS_OP_BINARY, data, 100, 100), CPH_WS_IO);
        CHECK_EQ(g_ws.state, CPH_WSS_CLOSED);
        CHECK_EQ(cph_ws_send(&g_ws, CPH_WS_OP_TEXT, (const uint8_t *)"x", 1, 100), CPH_WS_CLOSED);
        CHECK_EQ(g_srv.frames, frames); /* no frame ever followed the torn one */
        CHECK(g_srv.mask_ok);
    }
}

/* Review #10c: a handshake request that does not fit ws->hs (long path) is refused with BAD_ARG and the
 * scratch that already holds the start of the request (with the Authorization header) is wiped. */
static void test_handshake_overflow_wipes_secret(void)
{
    static const cph_header_t hdr[] = {{"Authorization", "Token sk-dg-SECRET-0123456789", true}};
    static char path[1880]; /* the request overflows inside the Authorization header */
    size_t i;
    path[0] = '/';
    for (i = 1; i < sizeof(path) - 1; i++) {
        path[i] = 'p';
    }
    path[sizeof(path) - 1] = '\0';
    fs_init(&g_srv, &g_now);
    memset(&g_ws, 0, sizeof(g_ws));
    CHECK_EQ(cph_ws_connect(&g_ws, fs_stream(&g_srv), test_rng(&g_rng_state), test_clock(), "api.deepgram.com", 443,
                            true, path, hdr, 1, 0, 3000),
             CPH_WS_BAD_ARG);
    CHECK_EQ(g_srv.connects, 0);
    {
        size_t j;
        bool zero = true;
        for (j = 0; j < sizeof(g_ws.hs); j++) {
            zero = zero && g_ws.hs[j] == 0;
        }
        CHECK(zero);
    }
}

int main(void)
{
    heap_meter_install();
    RUN(test_sha1_base64_accept);
    RUN(test_handshake_good);
    RUN(test_handshake_failures);
    RUN(test_frame_sizes_and_chunking);
    RUN(test_protocol_violations);
    RUN(test_client_send_masking_and_ping);
    RUN(test_client_protocol_error_and_drop);
    RUN(test_handshake_overflow_wipes_secret);
    RUN(test_recv_deadline_under_control_flood);
    RUN(test_send_blocked_peer);
    RUN(test_fuzz_frame_parser);
    RUN(test_fuzz_deepgram_parser);
    CHECK_EQ(heap_meter_live_blocks(), 0);
    return test_summary("test_ws");
}
