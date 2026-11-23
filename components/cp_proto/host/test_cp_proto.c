/* Self-contained tests for cp_proto. Returns non-zero when any check fails. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "cp_proto.h"

static unsigned long g_checks;
static unsigned long g_fail;

#define CHECK(cond)                                                              \
    do {                                                                         \
        g_checks++;                                                              \
        if (!(cond)) {                                                           \
            g_fail++;                                                            \
            if (g_fail <= 50) {                                                  \
                fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);  \
            }                                                                    \
        }                                                                        \
    } while (0)

#define CHECK_EQ(a, b) CHECK((unsigned long long)(a) == (unsigned long long)(b))
#define CHECK_BYTES(a, b, n) CHECK(memcmp((a), (b), (n)) == 0)

/* ---- helpers ---- */

static uint32_t g_rng = 0x1234ABCDu;
static uint32_t rnd(void)
{
    g_rng ^= g_rng << 13;
    g_rng ^= g_rng >> 17;
    g_rng ^= g_rng << 5;
    return g_rng;
}
static uint32_t rnd_below(uint32_t n) { return rnd() % n; }

typedef struct {
    cp_frame_t f[64];
    size_t n;
} frames_t;

/* Feeds the whole buffer in one go and drains (the documented caller loop). */
static void feed_all(cp_parser_t *p, const uint8_t *d, size_t len, frames_t *out)
{
    size_t used;
    cp_frame_t f;
    for (;;) {
        bool ok = cp_parser_feed(p, d, len, &used, &f);
        CHECK(used <= len);
        d += used;
        len -= used;
        if (!ok) {
            CHECK_EQ(len, 0);
            break;
        }
        if (out != NULL && out->n < 64) {
            out->f[out->n] = f;
        }
        if (out != NULL) {
            out->n++;
        }
    }
}

static void feed_bytewise(cp_parser_t *p, const uint8_t *d, size_t len, frames_t *out)
{
    size_t i;
    for (i = 0; i < len; i++) {
        feed_all(p, d + i, 1, out);
    }
}

static bool frame_is(const cp_frame_t *f, uint8_t type, uint8_t seq, const uint8_t *pl, size_t len)
{
    return f->type == type && f->seq == seq && f->len == len &&
           (len == 0 || memcmp(f->payload, pl, len) == 0);
}

static size_t mk(uint8_t *out, uint8_t type, uint8_t seq, const uint8_t *pl, size_t len)
{
    size_t n = cp_frame_encode(type, seq, pl, len, out, CP_MAX_FRAME);
    CHECK_EQ(n, len + CP_FRAME_OVERHEAD);
    return n;
}

/* ---- tests ---- */

static void test_crc(void)
{
    const uint8_t s[] = "123456789";
    uint16_t c;
    CHECK_EQ(cp_crc16(0xFFFFu, s, 9), 0x29B1);
    c = cp_crc16(0xFFFFu, s, 4);
    c = cp_crc16(c, s + 4, 5);
    CHECK_EQ(c, 0x29B1);
    CHECK_EQ(cp_crc16(0xFFFFu, s, 0), 0xFFFF);
    CHECK_EQ(cp_crc16(0xFFFFu, NULL, 0), 0xFFFF);
}

static void test_roundtrip(void)
{
    uint8_t b[32];
    size_t n;
    unsigned i;

    {
        const uint32_t v[] = {0u, 1u, 0x01020304u, 0x80000000u, 0xFFFFFFFFu};
        for (i = 0; i < 5; i++) {
            cp_heartbeat_t m = {v[i]}, d;
            n = cp_heartbeat_encode(&m, b);
            CHECK_EQ(n, CP_LEN_HEARTBEAT);
            CHECK(cp_heartbeat_decode(b, n, &d));
            CHECK_EQ(d.sender_uptime_ms, v[i]);
        }
    }
    {
        const int16_t tv[] = {0, 1, -1, 1000, -1000, 1001, -1001, INT16_MAX, INT16_MIN};
        const uint16_t dv[] = {0, 1, 2000, 2001, 65535};
        unsigned a, c, e;
        for (a = 0; a < 9; a++) {
            for (c = 0; c < 9; c++) {
                for (e = 0; e < 5; e++) {
                    cp_motion_cmd_t m, d;
                    m.throttle_permille = tv[a];
                    m.steer_permille = tv[c];
                    m.duration_ms = dv[e];
                    n = cp_motion_cmd_encode(&m, b);
                    CHECK_EQ(n, CP_LEN_MOTION_CMD);
                    CHECK(cp_motion_cmd_decode(b, n, &d));
                    CHECK(d.throttle_permille == tv[a] && d.steer_permille == tv[c] && d.duration_ms == dv[e]);
                }
            }
        }
    }
    {
        const int16_t pv[] = {0, -1, 1, INT16_MIN, INT16_MAX};
        for (i = 0; i < 5; i++) {
            cp_gesture_t m, d;
            m.gesture_id = (uint8_t)(i + 1);
            m.param = pv[i];
            m.duration_ms = (uint16_t)(65535u - i);
            n = cp_gesture_encode(&m, b);
            CHECK_EQ(n, CP_LEN_GESTURE);
            CHECK(cp_gesture_decode(b, n, &d));
            CHECK(d.gesture_id == m.gesture_id && d.param == m.param && d.duration_ms == m.duration_ms);
        }
    }
    for (i = 0; i < 256; i += 85) {
        cp_stop_t m, d;
        m.reason = (uint8_t)i;
        n = cp_stop_encode(&m, b);
        CHECK_EQ(n, CP_LEN_STOP);
        CHECK(cp_stop_decode(b, n, &d));
        CHECK_EQ(d.reason, i);
    }
    {
        const int32_t av[] = {0, 1, -1, 1000, INT32_MAX, INT32_MIN, INT32_MIN + 1, 0x12345678, -0x12345678};
        for (i = 0; i < 9; i++) {
            cp_service_t m, d;
            m.op = (uint8_t)(i % 6);
            m.arg = av[i];
            n = cp_service_encode(&m, b);
            CHECK_EQ(n, CP_LEN_SERVICE);
            CHECK(cp_service_decode(b, n, &d));
            CHECK(d.op == m.op && d.arg == av[i]);
        }
    }
    {
        cp_telemetry_t m, d;
        n = 0;
        memset(&m, 0, sizeof(m));
        m.uptime_ms = 0xFFFFFFFFu;
        m.vbat_drive_mv = 65535;
        m.vbat_logic_mv = 65535;
        m.throttle_target_permille = INT16_MIN;
        m.throttle_applied_permille = INT16_MAX;
        m.esc_pulse_us = 65535;
        m.steer_target_permille = -1;
        m.steer_pos_permille = CP_STEER_POS_UNKNOWN;
        m.steer_adc_raw = 65535;
        m.steer_drive_permille = -1000;
        m.speed_mm_s = INT16_MIN;
        m.state = 255;
        m.flags = 255;
        m.fault_flags = 65535;
        n = cp_telemetry_encode(&m, b);
        CHECK_EQ(n, CP_LEN_TELEMETRY);
        CHECK(cp_telemetry_decode(b, n, &d));
        CHECK(memcmp(&m, &d, sizeof(m)) == 0);
        memset(&m, 0, sizeof(m));
        n = cp_telemetry_encode(&m, b);
        CHECK(cp_telemetry_decode(b, n, &d));
        CHECK(memcmp(&m, &d, sizeof(m)) == 0);
        m.uptime_ms = 0x80000001u;
        m.throttle_target_permille = -250;
        m.steer_pos_permille = 1000;
        m.state = CP_STATE_FAULT;
        n = cp_telemetry_encode(&m, b);
        CHECK(cp_telemetry_decode(b, n, &d));
        CHECK(memcmp(&m, &d, sizeof(m)) == 0);
    }
    {
        const int32_t av[] = {0, -1, INT32_MIN, INT32_MAX, (int32_t)0x7FFF8000};
        for (i = 0; i < 5; i++) {
            cp_event_t m, d;
            m.uptime_ms = 0xDEADBEEFu;
            m.event_id = (uint8_t)(i + 1);
            m.arg = av[i];
            n = cp_event_encode(&m, b);
            CHECK_EQ(n, CP_LEN_EVENT);
            CHECK(cp_event_decode(b, n, &d));
            CHECK(d.uptime_ms == m.uptime_ms && d.event_id == m.event_id && d.arg == av[i]);
        }
    }
    {
        cp_info_t m, d;
        m.proto_version = 1;
        m.fw_major = 255;
        m.fw_minor = 0;
        m.fw_patch = 7;
        m.git_sha_short = 0xA1B2C3D4u;
        m.throttle_limit_permille = 1000;
        m.reset_reason = 255;
        m.board_role = 1;
        n = cp_info_encode(&m, b);
        CHECK_EQ(n, CP_LEN_INFO);
        CHECK(cp_info_decode(b, n, &d));
        CHECK(memcmp(&m, &d, sizeof(m)) == 0);
        CHECK_EQ(b[4], 0xD4); /* little-endian */
        CHECK_EQ(b[7], 0xA1);
    }
    {
        cp_ack_t m = {0x7F, 255}, d;
        n = cp_ack_encode(&m, b);
        CHECK_EQ(n, CP_LEN_ACK);
        CHECK(cp_ack_decode(b, n, &d));
        CHECK(d.type == 0x7F && d.seq == 255);
    }
    {
        cp_nack_t m = {0x02, 200, CP_NACK_BUSY}, d;
        n = cp_nack_encode(&m, b);
        CHECK_EQ(n, CP_LEN_NACK);
        CHECK(cp_nack_decode(b, n, &d));
        CHECK(d.type == 2 && d.seq == 200 && d.reason == CP_NACK_BUSY);
    }
}

static void test_decode_lengths(void)
{
    uint8_t b[40];
    size_t len;
    memset(b, 0x11, sizeof(b));
#define LENTEST(name, N, T)                                  \
    do {                                                     \
        T m;                                                 \
        for (len = 0; len <= 33; len++) {                    \
            CHECK(cp_##name##_decode(b, len, &m) == (len == (N))); \
        }                                                    \
        CHECK(!cp_##name##_decode(NULL, (N), &m));           \
        CHECK(!cp_##name##_decode(b, (N), NULL));            \
    } while (0)
    LENTEST(heartbeat, CP_LEN_HEARTBEAT, cp_heartbeat_t);
    LENTEST(motion_cmd, CP_LEN_MOTION_CMD, cp_motion_cmd_t);
    LENTEST(gesture, CP_LEN_GESTURE, cp_gesture_t);
    LENTEST(stop, CP_LEN_STOP, cp_stop_t);
    LENTEST(service, CP_LEN_SERVICE, cp_service_t);
    LENTEST(telemetry, CP_LEN_TELEMETRY, cp_telemetry_t);
    LENTEST(event, CP_LEN_EVENT, cp_event_t);
    LENTEST(info, CP_LEN_INFO, cp_info_t);
    LENTEST(ack, CP_LEN_ACK, cp_ack_t);
    LENTEST(nack, CP_LEN_NACK, cp_nack_t);
#undef LENTEST
}

static void test_motion_valid(void)
{
    cp_motion_cmd_t m = {0, 0, 1};
    CHECK(cp_motion_cmd_valid(&m));
    m.throttle_permille = 1000;
    m.steer_permille = -1000;
    CHECK(cp_motion_cmd_valid(&m));
    m.throttle_permille = -1000;
    m.steer_permille = 1000;
    CHECK(cp_motion_cmd_valid(&m));
    m.throttle_permille = 1001;
    CHECK(!cp_motion_cmd_valid(&m));
    m.throttle_permille = -1001;
    CHECK(!cp_motion_cmd_valid(&m));
    m.throttle_permille = 0;
    m.steer_permille = 1001;
    CHECK(!cp_motion_cmd_valid(&m));
    m.steer_permille = -1001;
    CHECK(!cp_motion_cmd_valid(&m));
    m.steer_permille = INT16_MIN;
    CHECK(!cp_motion_cmd_valid(&m));
    m.steer_permille = 0;
    m.duration_ms = 0;
    CHECK(!cp_motion_cmd_valid(&m));
    m.duration_ms = 1;
    CHECK(cp_motion_cmd_valid(&m));
    m.duration_ms = 2000;
    CHECK(cp_motion_cmd_valid(&m));
    m.duration_ms = 2001;
    CHECK(!cp_motion_cmd_valid(&m));
    m.duration_ms = 65535;
    CHECK(!cp_motion_cmd_valid(&m));
    CHECK(!cp_motion_cmd_valid(NULL));
}

static void test_golden(void)
{
    /* Written out by hand from docs/protocol.md (CRCs computed with an independent Python model). */
    static const uint8_t hb[] = {0xAA, 0x55, 0x01, 0x00, 0x04, 0x04, 0x03, 0x02, 0x01, 0x25, 0x4B};
    static const uint8_t mc[] = {0xAA, 0x55, 0x02, 0x2A, 0x06, 0x18, 0xFC, 0xF4, 0x01, 0xD0, 0x07, 0x31, 0xD3};
    static const uint8_t tm[] = {
        0xAA, 0x55, 0x10, 0xFE, 0x1C,
        0x44, 0x33, 0x22, 0x11, /* uptime 0x11223344 */
        0x38, 0x31,             /* vbat_drive 12600 */
        0xE8, 0x1C,             /* vbat_logic 7400 */
        0x18, 0xFC,             /* thr target -1000 */
        0x06, 0xFF,             /* thr applied -250 */
        0xDC, 0x05,             /* esc pulse 1500 */
        0x2C, 0x01,             /* steer target 300 */
        0x00, 0x80,             /* steer pos INT16_MIN */
        0x00, 0x08,             /* adc raw 2048 */
        0x00, 0xFE,             /* drive -512 */
        0x2E, 0xFB,             /* speed -1234 */
        0x03, 0x81,             /* state MOVING, flags 0x81 */
        0x11, 0x00,             /* fault flags 0x0011 */
        0xE4, 0xEA};
    uint8_t out[CP_MAX_FRAME], pl[CP_LEN_TELEMETRY];
    size_t n;

    cp_heartbeat_t h = {0x01020304u};
    n = cp_heartbeat_encode(&h, pl);
    n = cp_frame_encode(CP_MSG_HEARTBEAT, 0, pl, n, out, sizeof(out));
    CHECK_EQ(n, sizeof(hb));
    CHECK_BYTES(out, hb, sizeof(hb));

    {
        cp_motion_cmd_t m = {-1000, 500, 2000};
        n = cp_motion_cmd_encode(&m, pl);
        n = cp_frame_encode(CP_MSG_MOTION_CMD, 0x2A, pl, n, out, sizeof(out));
        CHECK_EQ(n, sizeof(mc));
        CHECK_BYTES(out, mc, sizeof(mc));
    }
    {
        cp_telemetry_t t;
        memset(&t, 0, sizeof(t));
        t.uptime_ms = 0x11223344u;
        t.vbat_drive_mv = 12600;
        t.vbat_logic_mv = 7400;
        t.throttle_target_permille = -1000;
        t.throttle_applied_permille = -250;
        t.esc_pulse_us = 1500;
        t.steer_target_permille = 300;
        t.steer_pos_permille = CP_STEER_POS_UNKNOWN;
        t.steer_adc_raw = 2048;
        t.steer_drive_permille = -512;
        t.speed_mm_s = -1234;
        t.state = CP_STATE_MOVING;
        t.flags = CP_FLAG_HEARTBEAT_OK | CP_FLAG_ESC_ARMED;
        t.fault_flags = CP_FAULT_STEER_STALL | CP_FAULT_LINK_RX_OVERFLOW;
        n = cp_telemetry_encode(&t, pl);
        n = cp_frame_encode(CP_MSG_TELEMETRY, 0xFE, pl, n, out, sizeof(out));
        CHECK_EQ(n, sizeof(tm));
        CHECK_BYTES(out, tm, sizeof(tm));
    }
    /* and the parser accepts every golden frame back */
    {
        cp_parser_t p;
        frames_t fr;
        cp_parser_init(&p);
        fr.n = 0;
        feed_all(&p, hb, sizeof(hb), &fr);
        feed_all(&p, mc, sizeof(mc), &fr);
        feed_all(&p, tm, sizeof(tm), &fr);
        CHECK_EQ(fr.n, 3);
        if (fr.n == 3) {
            CHECK(frame_is(&fr.f[0], 1, 0, hb + 5, 4));
            CHECK(frame_is(&fr.f[1], 2, 0x2A, mc + 5, 6));
            CHECK(frame_is(&fr.f[2], 0x10, 0xFE, tm + 5, 28));
        }
    }
}

static void test_frame_encode(void)
{
    uint8_t out[CP_MAX_FRAME + 4], pl[256];
    size_t i, n;
    cp_parser_t p;
    frames_t fr;

    for (i = 0; i < sizeof(pl); i++) {
        pl[i] = (uint8_t)(i * 7 + 3);
    }
    /* capacity */
    CHECK_EQ(cp_frame_encode(1, 2, pl, 4, out, 10), 0);
    CHECK_EQ(cp_frame_encode(1, 2, pl, 4, out, 0), 0);
    CHECK_EQ(cp_frame_encode(1, 2, pl, 4, out, 11), 11);
    CHECK_EQ(cp_frame_encode(1, 2, pl, 4, NULL, 100), 0);
    CHECK_EQ(cp_frame_encode(1, 2, NULL, 4, out, 100), 0);
    /* LEN = 0 */
    CHECK_EQ(cp_frame_encode(0x04, 9, NULL, 0, out, 6), 0);
    n = cp_frame_encode(0x04, 9, NULL, 0, out, 7);
    CHECK_EQ(n, 7);
    CHECK(out[0] == 0xAA && out[1] == 0x55 && out[2] == 0x04 && out[3] == 9 && out[4] == 0);
    CHECK_EQ((out[5] << 8) | out[6], cp_crc16(0xFFFF, out + 2, 3));
    /* LEN = 255 */
    CHECK_EQ(cp_frame_encode(0x14, 255, pl, 255, out, 261), 0);
    n = cp_frame_encode(0x14, 255, pl, 255, out, 262);
    CHECK_EQ(n, 262);
    CHECK_EQ(n, CP_MAX_FRAME);
    CHECK_EQ(out[4], 255);
    CHECK_BYTES(out + 5, pl, 255);
    CHECK_EQ((out[260] << 8) | out[261], cp_crc16(0xFFFF, out + 2, 258));
    cp_parser_init(&p);
    fr.n = 0;
    feed_all(&p, out, n, &fr);
    CHECK_EQ(fr.n, 1);
    if (fr.n == 1) {
        CHECK(frame_is(&fr.f[0], 0x14, 255, pl, 255));
    }
    /* too long */
    CHECK_EQ(cp_frame_encode(0x14, 0, pl, 256, out, sizeof(out)), 0);
    /* LEN=0 through parser */
    n = cp_frame_encode(0x04, 9, NULL, 0, out, sizeof(out));
    cp_parser_init(&p);
    fr.n = 0;
    feed_all(&p, out, n, &fr);
    CHECK_EQ(fr.n, 1);
    if (fr.n == 1) {
        CHECK(frame_is(&fr.f[0], 4, 9, NULL, 0));
    }
}

static void test_parser_basic(void)
{
    uint8_t a[CP_MAX_FRAME], b[CP_MAX_FRAME], c[CP_MAX_FRAME], s[1024];
    const uint8_t pa[4] = {1, 2, 3, 4}, pb[3] = {0xAA, 0x55, 0xAA};
    size_t na, nb, nc, ns, i;
    cp_parser_t p;
    frames_t fr;

    na = mk(a, 0x01, 1, pa, 4);
    nb = mk(b, 0x7F, 2, pb, 3); /* payload contains AA 55 AA */
    nc = mk(c, 0x04, 3, NULL, 0);

    /* byte at a time */
    cp_parser_init(&p);
    fr.n = 0;
    feed_bytewise(&p, a, na, &fr);
    feed_bytewise(&p, b, nb, &fr);
    feed_bytewise(&p, c, nc, &fr);
    CHECK_EQ(fr.n, 3);
    CHECK_EQ(p.frames_ok, 3);
    CHECK_EQ(p.crc_errors, 0);
    CHECK_EQ(p.dropped_bytes, 0);
    CHECK_EQ(p.fill, 0);
    if (fr.n == 3) {
        CHECK(frame_is(&fr.f[0], 1, 1, pa, 4));
        CHECK(frame_is(&fr.f[1], 0x7F, 2, pb, 3));
        CHECK(frame_is(&fr.f[2], 4, 3, NULL, 0));
    }

    /* many frames in one buffer; consumed reported correctly, one frame per call */
    ns = 0;
    for (i = 0; i < 5; i++) {
        memcpy(s + ns, a, na);
        ns += na;
        memcpy(s + ns, b, nb);
        ns += nb;
    }
    cp_parser_init(&p);
    {
        size_t off = 0, used, calls = 0;
        cp_frame_t f;
        while (cp_parser_feed(&p, s + off, ns - off, &used, &f)) {
            CHECK(used > 0);
            off += used;
            calls++;
            CHECK(frame_is(&f, (calls & 1) ? 0x01 : 0x7F, (calls & 1) ? 1 : 2,
                           (calls & 1) ? pa : pb, (calls & 1) ? 4 : 3));
        }
        CHECK_EQ(calls, 10);
        CHECK_EQ(off + used, ns);
        CHECK_EQ(p.frames_ok, 10);
        CHECK_EQ(p.dropped_bytes, 0);
    }

    /* garbage prefix (boot text without AA), exact dropped count */
    {
        const char boot[] = "ets Jun  8 2016 00:22:57\r\nrst:0x1 (POWERON_RESET)\r\n";
        cp_parser_init(&p);
        fr.n = 0;
        feed_all(&p, (const uint8_t *)boot, sizeof(boot) - 1, &fr);
        feed_all(&p, a, na, &fr);
        CHECK_EQ(fr.n, 1);
        CHECK_EQ(p.dropped_bytes, sizeof(boot) - 1);
        CHECK_EQ(p.crc_errors, 0);
    }
    /* garbage prefix with AA bytes */
    {
        const uint8_t g[] = {0x00, 0xAA, 0xAA, 0x55, 0xAA, 0x12, 0xAA, 0xAA};
        cp_parser_init(&p);
        fr.n = 0;
        feed_all(&p, g, sizeof(g), &fr);
        feed_all(&p, a, na, &fr);
        /* "AA 55 AA 12 AA" in g is a fake header with LEN=170: it holds the frame until it completes */
        memset(s, 0, 200);
        feed_all(&p, s, 200, &fr);
        CHECK_EQ(fr.n, 1);
        if (fr.n == 1) {
            CHECK(frame_is(&fr.f[0], 1, 1, pa, 4));
        }
        CHECK_EQ(p.frames_ok, 1);
    }

    /* truncated frame followed by a valid one */
    {
        size_t cut;
        for (cut = 1; cut < nb; cut++) {
            cp_parser_init(&p);
            fr.n = 0;
            feed_all(&p, b, cut, &fr);
            feed_all(&p, a, na, &fr);
            feed_all(&p, c, nc, &fr);
            /* a candidate may still be waiting for bytes; flush with zeros */
            memset(s, 0, 300);
            feed_all(&p, s, 300, &fr);
            CHECK_EQ(fr.n, 2);
            if (fr.n == 2) {
                CHECK(frame_is(&fr.f[0], 1, 1, pa, 4));
                CHECK(frame_is(&fr.f[1], 4, 3, NULL, 0));
            }
        }
    }

    /* payload with AA 55 sequences and a nested valid frame inside the payload */
    {
        uint8_t inner[CP_MAX_FRAME], outer[CP_MAX_FRAME];
        size_t ni = mk(inner, 0x01, 7, pa, 4), no;
        no = mk(outer, 0x14, 8, inner, ni);
        cp_parser_init(&p);
        fr.n = 0;
        feed_all(&p, outer, no, &fr);
        CHECK_EQ(fr.n, 1);
        CHECK_EQ(p.crc_errors, 0);
        if (fr.n == 1) {
            CHECK(frame_is(&fr.f[0], 0x14, 8, inner, ni));
        }
        /* the same, but outer corrupted: the inner frame must be recovered */
        outer[no - 1] ^= 0x01;
        cp_parser_init(&p);
        fr.n = 0;
        feed_all(&p, outer, no, &fr);
        CHECK_EQ(fr.n, 1);
        CHECK_EQ(p.crc_errors, 1);
        if (fr.n == 1) {
            CHECK(frame_is(&fr.f[0], 0x01, 7, pa, 4));
        }
    }

    /* fake sync inside garbage followed by the real frame (resync case) */
    {
        const uint8_t fake[] = {0xAA, 0x55, 0x02, 0x00, 0x08, 0x01, 0x02}; /* claims LEN=8 */
        cp_parser_init(&p);
        fr.n = 0;
        feed_all(&p, fake, sizeof(fake), &fr);
        feed_all(&p, a, na, &fr); /* completes the fake candidate (15 bytes) inside this frame */
        feed_all(&p, c, nc, &fr);
        memset(s, 0, 20);
        feed_all(&p, s, 20, &fr);
        CHECK_EQ(fr.n, 2);
        CHECK_EQ(p.crc_errors, 1);
        if (fr.n == 2) {
            CHECK(frame_is(&fr.f[0], 1, 1, pa, 4));
            CHECK(frame_is(&fr.f[1], 4, 3, NULL, 0));
        }
    }
    /* NULL safety */
    {
        size_t used = 99;
        cp_frame_t f;
        cp_parser_init(&p);
        CHECK(!cp_parser_feed(&p, NULL, 0, &used, &f));
        CHECK_EQ(used, 0);
        CHECK(!cp_parser_feed(&p, NULL, 5, &used, &f));
        CHECK(!cp_parser_feed(NULL, a, na, &used, &f));
        CHECK(!cp_parser_feed(&p, a, na, NULL, &f));
        CHECK(!cp_parser_feed(&p, a, na, &used, NULL));
    }
}

/*
 * Rescan with a complete second frame already buffered: a fake LEN=255 candidate swallows F1 and F2.
 * When the candidate completes and fails its CRC, F1 is emitted and F2 stays in the parser buffer;
 * it must come out on the next call, even with zero new bytes.
 */
static void test_parser_pending(void)
{
    uint8_t s[CP_MAX_FRAME], f1[32], f2[32];
    const uint8_t p1[4] = {1, 1, 1, 1}, p2[4] = {2, 2, 2, 2};
    size_t n1 = mk(f1, 0x01, 10, p1, 4), n2 = mk(f2, 0x01, 11, p2, 4), pos = 0, used;
    int variant;

    for (variant = 0; variant < 3; variant++) {
        cp_parser_t p;
        cp_frame_t f;
        static const uint8_t hdr[5] = {0xAA, 0x55, 0x01, 0x00, 0xFF};
        cp_parser_init(&p);
        pos = 0;
        memcpy(s, hdr, 5);
        pos = 5;
        memcpy(s + pos, f1, n1);
        pos += n1;
        memcpy(s + pos, f2, n2);
        pos += n2;
        memset(s + pos, 0x00, CP_MAX_FRAME - pos);
        pos = CP_MAX_FRAME;

        CHECK(cp_parser_feed(&p, s, pos, &used, &f));
        CHECK_EQ(used, CP_MAX_FRAME); /* frame completed by the last byte */
        CHECK(frame_is(&f, 1, 10, p1, 4));
        CHECK_EQ(p.crc_errors, 1);
        CHECK_EQ(p.frames_ok, 1);

        if (variant == 0) {
            /* zero new bytes */
            CHECK(cp_parser_feed(&p, NULL, 0, &used, &f));
            CHECK_EQ(used, 0);
        } else if (variant == 1) {
            /* data pointer with len 0 */
            CHECK(cp_parser_feed(&p, s, 0, &used, &f));
            CHECK_EQ(used, 0);
        } else {
            /* unrelated new bytes: buffered frame first, consuming nothing */
            static const uint8_t extra[3] = {0x00, 0x00, 0x00};
            CHECK(cp_parser_feed(&p, extra, 3, &used, &f));
            CHECK_EQ(used, 0);
        }
        CHECK(frame_is(&f, 1, 11, p2, 4));
        CHECK_EQ(p.frames_ok, 2);
        CHECK(!cp_parser_feed(&p, NULL, 0, &used, &f));
        CHECK_EQ(p.crc_errors, 1);
        /* header 5 bytes dropped + trailing zero filler */
        CHECK_EQ(p.dropped_bytes, 5u + (CP_MAX_FRAME - 5u - n1 - n2));
        CHECK_EQ(p.fill, 0);
    }
}

static void test_bitflips(void)
{
    static const size_t lens[] = {0, 1, 4, 6, 28, 100, 255};
    uint8_t good[CP_MAX_FRAME], bad[CP_MAX_FRAME], tail[32], stream[2 * CP_MAX_FRAME + 400];
    uint8_t pl[255];
    const uint8_t pt[4] = {9, 8, 7, 6};
    size_t li, nt = mk(tail, 0x01, 77, pt, 4), i, bit;
    cp_parser_t p;
    frames_t fr;

    for (i = 0; i < sizeof(pl); i++) {
        pl[i] = (uint8_t)(i ^ 0xA5);
    }
    pl[0] = 0xAA;
    pl[1] = 0x55;
    for (li = 0; li < sizeof(lens) / sizeof(lens[0]); li++) {
        size_t n = mk(good, 0x10, 5, pl, lens[li]);
        for (bit = 0; bit < n * 8; bit++) {
            size_t sl;
            memcpy(bad, good, n);
            bad[bit / 8] ^= (uint8_t)(1u << (bit % 8));
            /* corrupt frame, then a valid one, then zero flush */
            memcpy(stream, bad, n);
            memcpy(stream + n, tail, nt);
            memset(stream + n + nt, 0, 300);
            sl = n + nt + 300;
            cp_parser_init(&p);
            fr.n = 0;
            feed_all(&p, stream, sl, &fr);
            CHECK_EQ(fr.n, 1);
            if (fr.n >= 1) {
                CHECK(frame_is(&fr.f[0], 0x01, 77, pt, 4));
            }
            /* corrupt frame alone (zero flush) never yields anything */
            cp_parser_init(&p);
            fr.n = 0;
            memcpy(stream, bad, n);
            memset(stream + n, 0, 300);
            feed_all(&p, stream, n + 300, &fr);
            CHECK_EQ(fr.n, 0);
            CHECK(p.crc_errors >= 1 || bit < 16);
            /* bytewise feeding gives the same result */
            cp_parser_init(&p);
            fr.n = 0;
            feed_bytewise(&p, stream, n + 300, &fr);
            CHECK_EQ(fr.n, 0);
        }
    }
}

typedef struct {
    uint8_t *d;
    size_t n, cap;
} vec_t;

static void vec_push(vec_t *v, const uint8_t *s, size_t n)
{
    if (v->n + n > v->cap) {
        size_t nc = v->cap ? v->cap : 4096;
        uint8_t *nd;
        while (nc < v->n + n) {
            nc *= 2;
        }
        nd = (uint8_t *)realloc(v->d, nc);
        if (nd == NULL) {
            fprintf(stderr, "out of memory\n");
            exit(2);
        }
        v->d = nd;
        v->cap = nc;
    }
    memcpy(v->d + v->n, s, n);
    v->n += n;
}

static void test_fuzz(void)
{
    enum { ITER = 150000 };
    vec_t stream = {0, 0, 0}, expect = {0, 0, 0};
    uint8_t fb[CP_MAX_FRAME], tmp[CP_MAX_FRAME + 64], pl[255], zeros[300];
    size_t it, pos, exp_off, n, emitted = 0, emitted_bytes = 0, n_expected = 0, i;
    cp_parser_t p;
    cp_frame_t f;
    int mismatch = 0;

    g_rng = 0xC0FFEE11u;
    memset(zeros, 0, sizeof(zeros));
    for (it = 0; it < ITER; it++) {
        uint32_t kind = rnd_below(100);
        size_t len, n, k;
        uint8_t type = (uint8_t)rnd(), seq = (uint8_t)rnd();
        if (kind < 55 || kind >= 80) {
            /* build a frame; classes: intact (55..), corrupted, truncated */
            uint32_t r = rnd_below(10);
            len = (r < 7) ? rnd_below(32) : (r < 9 ? rnd_below(256) : 255);
            for (i = 0; i < len; i++) {
                uint32_t q = rnd_below(8);
                pl[i] = q == 0 ? 0xAA : (q == 1 ? 0x55 : (uint8_t)rnd());
            }
            n = cp_frame_encode(type, seq, pl, len, fb, sizeof(fb));
            if (n == 0) {
                fprintf(stderr, "encode failed\n");
                exit(2);
            }
            if (kind < 55 || kind >= 95) {
                vec_push(&stream, fb, n);
                vec_push(&expect, fb, n);
                n_expected++;
            } else if (kind < 90) {
                size_t bit = rnd_below((uint32_t)(n * 8));
                fb[bit / 8] ^= (uint8_t)(1u << (bit % 8));
                vec_push(&stream, fb, n);
            } else {
                vec_push(&stream, fb, 1 + rnd_below((uint32_t)(n - 1)));
            }
        } else if (kind < 70) {
            len = 1 + rnd_below(40);
            for (k = 0; k < len; k++) {
                uint32_t q = rnd_below(6);
                tmp[k] = q == 0 ? 0xAA : (q == 1 ? 0x55 : (uint8_t)rnd());
            }
            vec_push(&stream, tmp, len);
        } else {
            /* fake header with a random LEN, then random bytes */
            tmp[0] = 0xAA;
            tmp[1] = 0x55;
            tmp[2] = (uint8_t)rnd();
            tmp[3] = (uint8_t)rnd();
            tmp[4] = (uint8_t)rnd();
            len = rnd_below(20);
            for (k = 0; k < len; k++) {
                tmp[5 + k] = (uint8_t)rnd();
            }
            vec_push(&stream, tmp, 5 + len);
        }
    }
    vec_push(&stream, zeros, sizeof(zeros));

    cp_parser_init(&p);
    pos = 0;
    exp_off = 0;
    while (pos < stream.n) {
        size_t chunk = 1 + rnd_below(rnd_below(4) == 0 ? 300 : 12), used;
        const uint8_t *d;
        size_t remain;
        if (chunk > stream.n - pos) {
            chunk = stream.n - pos;
        }
        d = stream.d + pos;
        remain = chunk;
        for (;;) {
            bool ok = cp_parser_feed(&p, d, remain, &used, &f);
            d += used;
            remain -= used;
            if (!ok) {
                break;
            }
            n = cp_frame_encode(f.type, f.seq, f.payload, f.len, tmp, sizeof(tmp));
            if (exp_off + n > expect.n || memcmp(tmp, expect.d + exp_off, n) != 0) {
                if (!mismatch) {
                    fprintf(stderr, "fuzz: emitted frame #%zu (type %02x seq %02x len %u) was not the next sent frame\n",
                            emitted, f.type, f.seq, f.len);
                }
                mismatch++;
                break;
            }
            exp_off += n;
            emitted++;
            emitted_bytes += n;
        }
        if (mismatch) {
            break;
        }
        pos += chunk;
    }
    CHECK_EQ(mismatch, 0);
    CHECK_EQ(emitted, n_expected);
    CHECK_EQ(exp_off, expect.n);
    CHECK_EQ(p.frames_ok, emitted);
    /* byte accounting: fed == emitted frames + dropped + still buffered */
    CHECK_EQ(stream.n, emitted_bytes + p.dropped_bytes + p.fill);
    CHECK_EQ(p.fill, 0);
    CHECK(p.crc_errors > 1000);
    printf("fuzz: %d iterations, %zu frames sent intact, %zu recovered, crc_errors=%u dropped=%u stream=%zu bytes\n",
           (int)ITER, n_expected, emitted, (unsigned)p.crc_errors, (unsigned)p.dropped_bytes, stream.n);
    free(stream.d);
    free(expect.d);
}

static void test_parser_flush(void)
{
    static const uint8_t hdr[5] = {0xAA, 0x55, 0x01, 0x00, 0xFF};
    const uint8_t p1[4] = {1, 1, 1, 1}, p2[4] = {2, 2, 2, 2};
    uint8_t s[64], f1[32], f2[32];
    size_t n1 = mk(f1, 0x01, 10, p1, 4), n2 = mk(f2, 0x01, 11, p2, 4), used;
    cp_parser_t p;
    cp_frame_t f;

    /* empty parser: nothing to flush */
    cp_parser_init(&p);
    CHECK(!cp_parser_flush(&p, &f));
    CHECK(!cp_parser_flush(NULL, &f));
    CHECK(!cp_parser_flush(&p, NULL));

    /* false header with LEN=255 hides two valid frames until the idle flush */
    memcpy(s, hdr, 5);
    memcpy(s + 5, f1, n1);
    memcpy(s + 5 + n1, f2, n2);
    CHECK(!cp_parser_feed(&p, s, 5 + n1 + n2, &used, &f));
    CHECK_EQ(used, 5 + n1 + n2);
    CHECK_EQ(p.frames_ok, 0);
    CHECK(cp_parser_flush(&p, &f));
    CHECK(frame_is(&f, 1, 10, p1, 4));
    CHECK(cp_parser_flush(&p, &f));
    CHECK(frame_is(&f, 1, 11, p2, 4));
    CHECK(!cp_parser_flush(&p, &f));
    CHECK_EQ(p.fill, 0);
    CHECK_EQ(p.frames_ok, 2);
    CHECK_EQ(p.dropped_bytes, 5);

    /* truncated valid frame is discarded, parser is clean for the next frame */
    CHECK(!cp_parser_feed(&p, f1, n1 - 2, &used, &f));
    CHECK(!cp_parser_flush(&p, &f));
    CHECK_EQ(p.fill, 0);
    CHECK(cp_parser_feed(&p, f2, n2, &used, &f));
    CHECK(frame_is(&f, 1, 11, p2, 4));
    CHECK_EQ(p.frames_ok, 3);
}

/* ---- worst-case throughput and exact behaviour against a reference model (review item 8) ---- */

/* Reference: the original straightforward parser (bitwise CRC, one memmove per dropped byte).
 * Kept here verbatim in behaviour so the optimised parser can be compared byte for byte. */
static uint16_t ref_crc16(uint16_t crc, const uint8_t *data, size_t len)
{
    size_t i;
    for (i = 0; i < len; i++) {
        int b;
        crc = (uint16_t)(crc ^ ((uint16_t)data[i] << 8));
        for (b = 0; b < 8; b++) {
            crc = (crc & 0x8000u) ? (uint16_t)((crc << 1) ^ 0x1021u) : (uint16_t)(crc << 1);
        }
    }
    return crc;
}

typedef struct {
    uint8_t buf[CP_MAX_FRAME];
    uint16_t fill;
    uint32_t frames_ok, crc_errors, dropped_bytes;
} ref_parser_t;

static void ref_drop(ref_parser_t *p, uint16_t n)
{
    if (n >= p->fill) {
        p->dropped_bytes += p->fill;
        p->fill = 0;
        return;
    }
    memmove(p->buf, p->buf + n, (size_t)(p->fill - n));
    p->fill = (uint16_t)(p->fill - n);
    p->dropped_bytes += n;
}

static int ref_resolve(ref_parser_t *p, cp_frame_t *out)
{
    for (;;) {
        uint16_t total, i;
        if (p->fill == 0) {
            return 0;
        }
        if (p->buf[0] != CP_SYNC0) {
            for (i = 1; i < p->fill && p->buf[i] != CP_SYNC0; i++) {
            }
            ref_drop(p, i);
            continue;
        }
        if (p->fill >= 2 && p->buf[1] != CP_SYNC1) {
            ref_drop(p, 1);
            continue;
        }
        if (p->fill < 5) {
            return 0;
        }
        total = (uint16_t)(p->buf[4] + CP_FRAME_OVERHEAD);
        if (p->fill < total) {
            return 0;
        }
        if (ref_crc16(0xFFFFu, &p->buf[2], (size_t)(total - 4u)) !=
            (uint16_t)(((uint16_t)p->buf[total - 2] << 8) | p->buf[total - 1])) {
            p->crc_errors++;
            ref_drop(p, 1);
            continue;
        }
        out->type = p->buf[2];
        out->seq = p->buf[3];
        out->len = p->buf[4];
        memset(out->payload, 0, sizeof(out->payload));
        memcpy(out->payload, &p->buf[5], out->len);
        p->frames_ok++;
        if (total < p->fill) {
            memmove(p->buf, p->buf + total, (size_t)(p->fill - total));
        }
        p->fill = (uint16_t)(p->fill - total);
        return 1;
    }
}

/* Feeds the whole stream through both parsers (byte by byte for the reference) and compares every
 * emitted frame, the consumed counts and all counters. */
static void compare_with_reference(const uint8_t *data, size_t n)
{
    cp_parser_t p;
    ref_parser_t r;
    cp_frame_t f, rf;
    size_t off = 0;
    cp_parser_init(&p);
    memset(&r, 0, sizeof(r));
    while (off < n) {
        size_t used = 0;
        bool got = cp_parser_feed(&p, data + off, n - off, &used, &f);
        /* reference: same bytes, one at a time */
        int rgot = ref_resolve(&r, &rf);
        size_t k = 0;
        while (!rgot && k < used) {
            r.buf[r.fill++] = data[off + k];
            k++;
            rgot = ref_resolve(&r, &rf);
        }
        CHECK_EQ(k, used);
        CHECK_EQ(got, rgot != 0);
        if (got && rgot) {
            CHECK(f.type == rf.type && f.seq == rf.seq && f.len == rf.len);
            CHECK_BYTES(f.payload, rf.payload, sizeof(f.payload));
        }
        if (!got && used == 0) {
            break;
        }
        off += used;
    }
    CHECK_EQ(p.fill, r.fill);
    CHECK_BYTES(p.buf, r.buf, r.fill);
    CHECK_EQ(p.frames_ok, r.frames_ok);
    CHECK_EQ(p.crc_errors, r.crc_errors);
    CHECK_EQ(p.dropped_bytes, r.dropped_bytes);
}

static void test_parser_worst_case(void)
{
    static uint8_t in[1u << 20];
    static const uint8_t pat[5] = {0xAA, 0x55, 0x00, 0x00, 0xFF};
    size_t n = sizeof(in), i, off = 0;
    cp_parser_t p;
    cp_frame_t f;
    clock_t t0, t1;
    double s_per_mb;

    /* CRC table == bitwise definition, any chunking */
    for (i = 0; i < 4096; i++) {
        in[i] = (uint8_t)rnd();
    }
    CHECK_EQ(cp_crc16(0xFFFFu, in, 4096), ref_crc16(0xFFFFu, in, 4096));
    CHECK_EQ(cp_crc16(cp_crc16(0xFFFFu, in, 1000), in + 1000, 3096), ref_crc16(0xFFFFu, in, 4096));
    CHECK_EQ(cp_crc16(0xFFFFu, (const uint8_t *)"123456789", 9), 0x29B1);

    for (i = 0; i < n; i++) {
        in[i] = pat[i % 5];
    }
    cp_parser_init(&p);
    t0 = clock();
    while (off < n) {
        size_t used = 0;
        cp_parser_feed(&p, in + off, n - off, &used, &f);
        if (used == 0) {
            break;
        }
        off += used;
    }
    t1 = clock();
    s_per_mb = (double)(t1 - t0) / (double)CLOCKS_PER_SEC;
    printf("parser worst case (AA 55 00 00 FF)*: %.3f s per MiB (%.0f ns/byte, this build)\n", s_per_mb,
           s_per_mb * 1e9 / (double)n);
    CHECK_EQ(off, n);
    CHECK_EQ(p.crc_errors, n / 5u - 52u); /* one failed LEN=255 candidate per 5 bytes, last ones pending */
    /* Sane bound even for an unoptimised sanitizer build: 921600 baud is ~90 KiB/s, so this keeps the
     * worst case well below the line rate. */
    CHECK(s_per_mb < 1.0);

    /* exact behaviour preserved: pathological, random, frames mixed with garbage */
    compare_with_reference(in, 20000);
    for (i = 0; i < 60000; i++) {
        in[i] = (uint8_t)rnd();
    }
    compare_with_reference(in, 60000);
    {
        size_t pos = 0;
        while (pos < 60000u - 300u) {
            uint8_t pl[255];
            size_t len = rnd() % 40u, j;
            for (j = 0; j < len; j++) {
                pl[j] = (uint8_t)rnd();
            }
            if (rnd() % 3u == 0u) {
                in[pos++] = 0xAA;
                in[pos++] = 0x55;
                in[pos++] = (uint8_t)rnd();
            } else if (rnd() % 2u == 0u) {
                pos += mk(in + pos, (uint8_t)rnd(), (uint8_t)rnd(), pl, len);
            } else {
                size_t m = mk(in + pos, 0x02, 7, pl, len);
                in[pos + rnd() % m] ^= (uint8_t)(1u << (rnd() % 8u));
                pos += m;
            }
        }
        compare_with_reference(in, pos);
    }
}

int main(void)
{
    test_crc();
    test_roundtrip();
    test_decode_lengths();
    test_motion_valid();
    test_golden();
    test_frame_encode();
    test_parser_basic();
    test_parser_pending();
    test_parser_flush();
    test_bitflips();
    test_fuzz();
    test_parser_worst_case();
    printf("%lu checks, %lu failed\n", g_checks, g_fail);
    return g_fail ? 1 : 0;
}
