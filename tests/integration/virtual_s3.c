/*
 * virtual_s3: the REAL cp_control (supervisor/throttle/steering/battery) and the REAL cp_proto codec,
 * glued together the way firmware/s3/main/{cp_control_task.c,cp_link.c} glue them, running on the host at
 * a 200 Hz real-time tick and talking over a pseudo-terminal. The steering plant is the one from
 * components/cp_control/host/sim_plant.c. Nothing of the logic is copied: all of it is compiled from the
 * component sources (see CMakeLists.txt), the Kconfig defaults come from firmware/s3/main/Kconfig.projbuild
 * and the config mapping is the firmware's own cp_config.c.
 *
 * What is mirrored from the firmware (and where):
 *   cp_link.c  rx_task   : read in <=1 ms slices, cp_parser_feed loop, idle flush after
 *                          CP_PARSER_IDLE_TIMEOUT_MS without bytes while the parser holds a candidate,
 *                          frames go to a 16 item queue (RX_QUEUE_LEN), a full queue drops the frame and
 *                          raises the RX overflow flag.
 *   cp_link.c  tx_task   : 48 item TX queue, one SEQ counter per link shared by all frame types and
 *                          incremented per encoded frame, LOG lines (ESP_LOG redirection) sent after the
 *                          queued frames with a budget of 8 per pass.
 *   cp_control_task.c    : tick order = period supervision, link overflow, <=16 received frames handled
 *                          (reply sent, REQUEST_INFO -> INFO), sensors -> cp_sup_tick -> actuators,
 *                          ESC pulse every 20 ms, events, telemetry, persistence hooks. INFO is sent
 *                          right after cp_sup_init, BEFORE the BOOT event (which leaves with the first tick).
 *
 * What is NOT the firmware: the pty instead of the UART, the host scheduler instead of FreeRTOS, constant
 * battery voltages, no NVS (a stored calibration is simulated by --no-calibration being absent).
 * The timing measured here is a host simulation, not the ESP32.
 *
 * Usage: virtual_s3 [options]   (see usage() / README.md). The slave path is the first line on stdout.
 * Runtime commands on stdin (one per line): drive-mv N | logic-mv N | jam 0|1 | wire-broken 0|1 | reboot |
 * stats | quit.
 */
#define _GNU_SOURCE

#include <errno.h>
#include <fcntl.h>
#include <getopt.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

#include "cp_config.h"
#include "cp_proto.h"
#include "cp_supervisor.h"
#include "sdkconfig.h"
#include "sim_plant.h"

/* ---- constants mirrored from the firmware sources ---- */
#define ESC_PERIOD_MS 20u            /* cp_control_task.c */
#define MAX_FRAMES_PER_TICK 16       /* cp_control_task.c */
#define STATS_LOG_PERIOD_MS 60000u   /* cp_control_task.c */
#define RX_READ_TIMEOUT_NS 1000000   /* cp_link.c RX_READ_TIMEOUT_MS */
#define RX_QUEUE_LEN 16              /* app_main.c */
#define TX_QUEUE_LEN 48              /* cp_link.c */
#define LOG_LINE_MAX 256             /* cp_link.c */
#define LOG_RING_LINES 32            /* (the firmware has a 4096 byte ring; lines here) */
#define LOG_BUDGET 8                 /* cp_link.c tx_task */
#define TX_RING_BYTES 16384
#define PERIOD_NS ((int64_t)CONFIG_CP_CONTROL_PERIOD_MS * 1000000)

/* ---- helpers ---- */
static int64_t mono_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000000000 + ts.tv_nsec;
}

static volatile sig_atomic_t g_quit;

static void on_signal(int sig)
{
    (void)sig;
    g_quit = 1;
}

/* ---- options ---- */
typedef struct {
    uint32_t drive_mv, logic_mv;
    bool jam, no_cal, wire_broken;
    int polarity;
    float plant_start, lo_stop, hi_stop, noise;
    uint16_t wire_value;
    int boot_delay_ms;
    int telemetry_ms;     /* 0 = firmware default */
    int overrun_ms;
    int reset_reason;
    bool have_limit;
    uint16_t limit;
    const char *trace_path;
    bool quiet;
} opts_t;

static opts_t O = {.drive_mv = 7800, .logic_mv = 7800, .polarity = 1, .plant_start = 2000.0f, .lo_stop = 800.0f,
                   .hi_stop = 3200.0f, .noise = -1.0f, .wire_value = 0, .overrun_ms = CONFIG_CP_CONTROL_OVERRUN_MS,
                   .reset_reason = 1 /* ESP_RST_POWERON */};

static void usage(FILE *f)
{
    fprintf(f,
            "usage: virtual_s3 [options]\n"
            "  --drive-mv N        simulated drive battery, mV (default 7800)\n"
            "  --logic-mv N        simulated logic battery, mV (default 7800)\n"
            "  --jam               steering shaft jammed (plant.jammed)\n"
            "  --wire-broken[=V]   potentiometer wire broken, ADC reads V (default 0)\n"
            "  --no-calibration    boot without a stored steering calibration (default: stored 800..3200)\n"
            "  --polarity +1|-1    plant polarity (default +1)\n"
            "  --plant-start ADC   initial pot position in ADC counts (default 2000)\n"
            "  --stops LO,HI       plant end stops in ADC counts (default 800,3200)\n"
            "  --noise COUNTS      ADC noise amplitude of the plant (default: sim_plant's)\n"
            "  --telemetry-ms N    initial telemetry period (default: Kconfig default)\n"
            "  --limit PERMILLE    stored throttle limit loaded at boot\n"
            "  --boot-delay-ms N   wait N ms after printing the pty path before the 'power-up'\n"
            "  --overrun-ms N      control period that latches LOOP_OVERRUN (default %d = firmware)\n"
            "  --reset-reason N    value reported in BOOT/INFO (default 1)\n"
            "  --trace FILE        write ground-truth timestamps (CLOCK_MONOTONIC ns): hb, esc, boot\n"
            "  --quiet             no diagnostics on stderr\n"
            "stdin commands: drive-mv N | logic-mv N | jam 0|1 | wire-broken 0|1 | reboot | stats | quit\n",
            CONFIG_CP_CONTROL_OVERRUN_MS);
}

static void parse_opts(int argc, char **argv)
{
    enum { OPT_JAM = 256, OPT_WIRE, OPT_NOCAL, OPT_POL, OPT_START, OPT_STOPS, OPT_NOISE, OPT_TEL, OPT_LIMIT,
           OPT_BOOTDLY, OPT_OVERRUN, OPT_RESET, OPT_TRACE, OPT_QUIET };
    static const struct option lo[] = {
        {"drive-mv", required_argument, 0, 'd'}, {"logic-mv", required_argument, 0, 'l'},
        {"jam", no_argument, 0, OPT_JAM}, {"wire-broken", optional_argument, 0, OPT_WIRE},
        {"no-calibration", no_argument, 0, OPT_NOCAL}, {"polarity", required_argument, 0, OPT_POL},
        {"plant-start", required_argument, 0, OPT_START}, {"stops", required_argument, 0, OPT_STOPS},
        {"noise", required_argument, 0, OPT_NOISE}, {"telemetry-ms", required_argument, 0, OPT_TEL},
        {"limit", required_argument, 0, OPT_LIMIT}, {"boot-delay-ms", required_argument, 0, OPT_BOOTDLY},
        {"overrun-ms", required_argument, 0, OPT_OVERRUN}, {"reset-reason", required_argument, 0, OPT_RESET},
        {"trace", required_argument, 0, OPT_TRACE}, {"quiet", no_argument, 0, OPT_QUIET},
        {"help", no_argument, 0, 'h'}, {0, 0, 0, 0}};
    int c;
    while ((c = getopt_long(argc, argv, "h", lo, NULL)) != -1) {
        switch (c) {
        case 'd': O.drive_mv = (uint32_t)atol(optarg); break;
        case 'l': O.logic_mv = (uint32_t)atol(optarg); break;
        case OPT_JAM: O.jam = true; break;
        case OPT_WIRE: O.wire_broken = true; O.wire_value = optarg ? (uint16_t)atoi(optarg) : 0; break;
        case OPT_NOCAL: O.no_cal = true; break;
        case OPT_POL: O.polarity = atoi(optarg) < 0 ? -1 : 1; break;
        case OPT_START: O.plant_start = (float)atof(optarg); break;
        case OPT_STOPS:
            if (sscanf(optarg, "%f,%f", &O.lo_stop, &O.hi_stop) != 2) {
                usage(stderr);
                exit(2);
            }
            break;
        case OPT_NOISE: O.noise = (float)atof(optarg); break;
        case OPT_TEL: O.telemetry_ms = atoi(optarg); break;
        case OPT_LIMIT: O.have_limit = true; O.limit = (uint16_t)atoi(optarg); break;
        case OPT_BOOTDLY: O.boot_delay_ms = atoi(optarg); break;
        case OPT_OVERRUN: O.overrun_ms = atoi(optarg); break;
        case OPT_RESET: O.reset_reason = atoi(optarg); break;
        case OPT_TRACE: O.trace_path = optarg; break;
        case OPT_QUIET: O.quiet = true; break;
        case 'h': usage(stdout); exit(0);
        default: usage(stderr); exit(2);
        }
    }
}

/* ---- device state ---- */
typedef struct {
    uint8_t mask;
    uint8_t type;
    uint8_t len;
    uint8_t payload[32]; /* CP_TX_ITEM_PAYLOAD */
} tx_item_t;

typedef struct {
    uint8_t link;
    cp_frame_t frame;
} rx_item_t;

typedef struct {
    int master, slave;
    FILE *trace;
    int64_t boot_ns;          /* esp_timer 0 */
    /* firmware objects */
    cp_sup_t sup;
    cp_sup_config_t cfg;
    sim_plant_t plant;
    uint32_t drive_mv, logic_mv;
    /* link: RX */
    cp_parser_t parser;
    cp_frame_t frame;
    int64_t last_byte_ns;
    uint32_t crc_seen;
    rx_item_t rxq[RX_QUEUE_LEN];
    int rx_head, rx_count;
    bool overflow;
    /* link: TX */
    tx_item_t txq[TX_QUEUE_LEN];
    int tx_head, tx_count;
    char logq[LOG_RING_LINES][LOG_LINE_MAX];
    size_t loglen[LOG_RING_LINES];
    int log_head, log_count;
    uint8_t tx_seq;
    uint8_t ring[TX_RING_BYTES];
    size_t ring_len;
    /* stdin */
    char inbuf[256];
    size_t inlen;
    /* control task locals */
    int64_t prev_start_ns;
    uint32_t last_esc_ms, last_telemetry_ms, last_stats_ms;
    int64_t last_step_ns;
    uint16_t esc_out;
    cp_sup_outputs_t out;
    /* stats */
    uint64_t ticks, overruns, tick_gt_6ms, tick_gt_10ms, tick_gt_25ms;
    int64_t max_period_ns;
    uint32_t rx_bytes, rx_frames, rx_dropped, flushes, tx_frames, tx_err, tx_drops, log_drops;
} dev_t_;

static dev_t_ D;

static uint32_t now_ms(void)
{
    return (uint32_t)((uint64_t)(mono_ns() - D.boot_ns) / 1000000u);
}

static void diag(const char *fmt, ...)
{
    if (O.quiet) {
        return;
    }
    va_list ap;
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    fputc('\n', stderr);
}

static void trace(const char *what, long v)
{
    if (D.trace) {
        fprintf(D.trace, "%lld %s %ld\n", (long long)mono_ns(), what, v);
    }
}

/* ESP_LOGx -> LOG frame (cp_link.c log_vprintf: formatted line, newline stripped, ring buffer). */
static void esp_log(char level, const char *tag, const char *fmt, ...)
{
    if (D.log_count >= LOG_RING_LINES) {
        D.log_drops++;
        return;
    }
    int slot = (D.log_head + D.log_count) % LOG_RING_LINES;
    char msg[200];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof(msg), fmt, ap);
    va_end(ap);
    int n = snprintf(D.logq[slot], LOG_LINE_MAX, "%c (%lu) %s: %s", level, (unsigned long)now_ms(), tag, msg);
    D.loglen[slot] = (size_t)(n < LOG_LINE_MAX ? n : LOG_LINE_MAX - 1);
    D.log_count++;
}

/* ---- TX side ---- */
static bool link_send(uint8_t mask, uint8_t type, const uint8_t *payload, uint8_t len)
{
    if (len > sizeof(D.txq[0].payload) || D.tx_count >= TX_QUEUE_LEN) {
        D.tx_drops++;
        return false;
    }
    tx_item_t *it = &D.txq[(D.tx_head + D.tx_count) % TX_QUEUE_LEN];
    it->mask = mask;
    it->type = type;
    it->len = len;
    if (len > 0) {
        memcpy(it->payload, payload, len);
    }
    D.tx_count++;
    return true;
}

static void write_frame(uint8_t type, const uint8_t *payload, size_t len)
{
    uint8_t out[CP_MAX_FRAME];
    size_t n = cp_frame_encode(type, D.tx_seq, payload, len, out, sizeof(out));
    if (n == 0) {
        D.tx_err++;
        return;
    }
    D.tx_seq++; /* one counter per link, shared by all frame types */
    if (D.ring_len + n > sizeof(D.ring)) {
        D.tx_err++; /* nobody is reading: the frame is dropped like a USB/UART write that cannot complete */
        return;
    }
    memcpy(D.ring + D.ring_len, out, n);
    D.ring_len += n;
    D.tx_frames++;
}

static void tx_flush_fd(void)
{
    if (D.ring_len == 0) {
        return;
    }
    ssize_t w = write(D.master, D.ring, D.ring_len);
    if (w > 0) {
        memmove(D.ring, D.ring + w, D.ring_len - (size_t)w);
        D.ring_len -= (size_t)w;
    } else if (w < 0 && errno != EAGAIN && errno != EINTR) {
        D.ring_len = 0; /* e.g. EIO: no peer */
        D.tx_err++;
    }
}

/* cp_link.c tx_task: queued frames first, then up to LOG_BUDGET log lines. */
static void tx_step(void)
{
    while (D.tx_count > 0) {
        tx_item_t *it = &D.txq[D.tx_head];
        write_frame(it->type, it->payload, it->len);
        D.tx_head = (D.tx_head + 1) % TX_QUEUE_LEN;
        D.tx_count--;
    }
    for (int b = 0; b < LOG_BUDGET && D.log_count > 0; b++) {
        size_t len = D.loglen[D.log_head];
        write_frame(CP_MSG_LOG, (const uint8_t *)D.logq[D.log_head], len > CP_MAX_PAYLOAD ? CP_MAX_PAYLOAD : len);
        D.log_head = (D.log_head + 1) % LOG_RING_LINES;
        D.log_count--;
    }
    tx_flush_fd();
}

/* ---- RX side ---- */
static void dispatch(const cp_frame_t *f)
{
    D.rx_frames++;
    if (D.rx_count >= RX_QUEUE_LEN) {
        D.rx_dropped++;
        D.overflow = true;
        return;
    }
    rx_item_t *it = &D.rxq[(D.rx_head + D.rx_count) % RX_QUEUE_LEN];
    it->link = 0;
    it->frame = *f;
    D.rx_count++;
}

/* One pass of cp_link.c rx_task after a read of n bytes (n == 0: read timed out). */
static void rx_process(const uint8_t *buf, ssize_t n, int64_t t_ns)
{
    cp_frame_t *f = &D.frame;
    if (n > 0) {
        D.last_byte_ns = t_ns;
        D.rx_bytes += (uint32_t)n;
        size_t off = 0;
        while (off < (size_t)n) {
            size_t used = 0;
            bool got = cp_parser_feed(&D.parser, buf + off, (size_t)n - off, &used, f);
            if (got) {
                dispatch(f);
            }
            if (used == 0) {
                break;
            }
            off += used;
        }
    } else if (D.parser.fill > 0 && (t_ns - D.last_byte_ns) > (int64_t)CP_PARSER_IDLE_TIMEOUT_MS * 1000000) {
        D.flushes++;
        while (cp_parser_flush(&D.parser, f)) {
            dispatch(f);
        }
    }
    D.crc_seen = D.parser.crc_errors;
}

/* ---- control task glue ---- */
static void send_reply(const cp_reply_t *r)
{
    uint8_t p[CP_LEN_NACK];
    if (r->kind == CP_REPLY_ACK) {
        cp_ack_t a = {r->type, r->seq};
        cp_ack_encode(&a, p);
        link_send(0xFF, CP_MSG_ACK, p, CP_LEN_ACK);
    } else if (r->kind == CP_REPLY_NACK) {
        cp_nack_t n = {r->type, r->seq, r->nack_reason};
        cp_nack_encode(&n, p);
        link_send(0xFF, CP_MSG_NACK, p, CP_LEN_NACK);
    }
}

static void send_info(void)
{
    cp_info_t info = {
        .proto_version = (uint8_t)CP_PROTO_VERSION,
        .fw_major = CP_FW_MAJOR,
        .fw_minor = CP_FW_MINOR,
        .fw_patch = CP_FW_PATCH,
        .git_sha_short = (uint32_t)CP_GIT_SHA,
        .throttle_limit_permille = cp_sup_throttle_limit(&D.sup),
        .reset_reason = cp_sup_reset_reason(&D.sup),
        .board_role = 1,
    };
    uint8_t p[CP_LEN_INFO];
    cp_info_encode(&info, p);
    link_send(0xFF, CP_MSG_INFO, p, CP_LEN_INFO);
}

static uint32_t pin_mv_for(uint32_t batt_mv, const cp_batt_config_t *c)
{
    return (uint32_t)((uint64_t)batt_mv * c->r_bottom_ohm / (c->r_top_ohm + c->r_bottom_ohm));
}

static void plant_apply_flags(void)
{
    D.plant.jammed = O.jam;
    D.plant.wire_broken = O.wire_broken;
    D.plant.broken_value = O.wire_value;
}

/* Power-up: what app_main + control_task do before the loop. */
static void power_up(void)
{
    memset(D.txq, 0, sizeof(D.txq));
    D.tx_head = D.tx_count = 0;
    D.log_head = D.log_count = 0;
    D.rx_head = D.rx_count = 0;
    D.ring_len = 0;
    D.tx_seq = 0; /* restarts at 0 after a reboot (protocol section 3) */
    D.overflow = false;
    cp_parser_init(&D.parser);
    D.crc_seen = 0;
    D.boot_ns = mono_ns();
    D.last_byte_ns = D.boot_ns;
    trace("boot", 0);

    sim_plant_init(&D.plant, O.plant_start, O.lo_stop, O.hi_stop, O.polarity);
    if (O.noise >= 0.0f) {
        D.plant.noise = O.noise;
    }
    plant_apply_flags();

    cp_config_build(&D.cfg);
    if (O.telemetry_ms > 0) {
        D.cfg.telemetry_period_ms = (uint16_t)O.telemetry_ms;
    }
    esp_log('I', "link", "link pc up");
    uint32_t now = now_ms();
    cp_sup_init(&D.sup, &D.cfg, now, (uint8_t)O.reset_reason);
    if (!O.no_cal) {
        cp_steer_cal_t cal = {(uint16_t)O.lo_stop, (uint16_t)O.hi_stop, (int8_t)O.polarity};
        if (cp_sup_load_calibration(&D.sup, &cal)) {
            esp_log('I', "control", "steering calibration loaded: %u..%u pol %d", cal.adc_lo, cal.adc_hi,
                    cal.polarity);
        } else {
            esp_log('W', "control", "stored steering calibration rejected by sanity checks: uncalibrated");
        }
    }
    if (O.have_limit) {
        cp_sup_load_throttle_limit(&D.sup, O.limit);
    }
    esp_log('I', "control", "throttle limit %u (ceiling %u) permille", cp_sup_throttle_limit(&D.sup),
            (unsigned)CONFIG_CP_THROTTLE_LIMIT_CEILING_PERMILLE);
    send_info(); /* docs/protocol.md section 3: INFO unprompted once after start-up */
    esp_log('I', "app", "CyberPet S3 fw %d.%d.%d git %08lx, reset reason %d", CP_FW_MAJOR, CP_FW_MINOR,
            CP_FW_PATCH, (unsigned long)CP_GIT_SHA, O.reset_reason);

    D.prev_start_ns = mono_ns();
    D.last_step_ns = D.prev_start_ns;
    D.last_esc_ms = now - ESC_PERIOD_MS;
    D.last_telemetry_ms = now;
    D.last_stats_ms = now;
    D.esc_out = 1500;
    D.out.esc_pulse_us = 1500;
    D.out.steer_drive_permille = 0;
}

static void log_stats(void)
{
    esp_log('I', "control", "link0 rx %lu B %lu fr crc %lu drop %lu ovf %lu flush %lu tx %lu err %lu",
            (unsigned long)D.rx_bytes, (unsigned long)D.rx_frames, (unsigned long)D.parser.crc_errors,
            (unsigned long)D.rx_dropped, 0ul, (unsigned long)D.flushes, (unsigned long)D.tx_frames,
            (unsigned long)D.tx_err);
    esp_log('I', "control", "esc skipped 0, tx queue drops %lu, log drops %lu, event drops %lu",
            (unsigned long)D.tx_drops, (unsigned long)D.log_drops, (unsigned long)cp_sup_events_dropped(&D.sup));
}

/* One iteration of the control_task for(;;) body after the delay. */
static void control_tick(void)
{
    int64_t start_ns = mono_ns();
    uint32_t now = now_ms();
    int64_t period_ns = start_ns - D.prev_start_ns;
    D.prev_start_ns = start_ns;
    D.ticks++;
    if (period_ns > D.max_period_ns) {
        D.max_period_ns = period_ns;
    }
    if (period_ns > 6000000) D.tick_gt_6ms++;
    if (period_ns > 10000000) D.tick_gt_10ms++;
    if (period_ns > 25000000) D.tick_gt_25ms++;

    /* 1. period supervision (no flash writes here, so nothing is excused) */
    if (period_ns > (int64_t)O.overrun_ms * 1000000) {
        D.overruns++;
        cp_sup_raise_fault(&D.sup, CP_FAULT_LOOP_OVERRUN, now);
        esp_log('W', "control", "control period %lld us > %d ms: LOOP_OVERRUN", (long long)(period_ns / 1000),
                O.overrun_ms);
        diag("virtual_s3: LOOP_OVERRUN, control period %lld us (host scheduling, not a firmware figure)",
             (long long)(period_ns / 1000));
    }

    /* 2. link overflow */
    if (D.overflow) {
        D.overflow = false;
        cp_sup_raise_fault(&D.sup, CP_FAULT_LINK_RX_OVERFLOW, now);
        esp_log('W', "control", "link0 RX overflow: LINK_RX_OVERFLOW");
    }

    /* 3. received frames */
    for (int k = 0; k < MAX_FRAMES_PER_TICK && D.rx_count > 0; k++) {
        rx_item_t item = D.rxq[D.rx_head];
        D.rx_head = (D.rx_head + 1) % RX_QUEUE_LEN;
        D.rx_count--;
        cp_reply_t r = cp_sup_handle_frame(&D.sup, &item.frame, now);
        if (item.frame.type == CP_MSG_HEARTBEAT) {
            trace("hb", (long)item.frame.seq);
        }
        send_reply(&r);
        if (r.send_info) {
            send_info();
        }
    }

    /* 4. sensors -> supervisor -> actuators */
    cp_sup_inputs_t in = {0};
    in.steer_adc_raw = sim_plant_adc(&D.plant);
    in.drive_pin_mv = pin_mv_for(D.drive_mv, &D.cfg.drive_batt);
    in.logic_pin_mv = pin_mv_for(D.logic_mv, &D.cfg.logic_batt);
    cp_sup_tick(&D.sup, now, &in, &D.out);

    /* the plant integrates real elapsed time under the drive the firmware just commanded */
    {
        int64_t dt = start_ns - D.last_step_ns;
        D.last_step_ns = start_ns;
        if (dt > 50000000) {
            dt = 50000000;
        }
        sim_plant_step(&D.plant, (float)dt / 1e9f, D.out.steer_drive_permille);
    }
    if (cp_elapsed(now, D.last_esc_ms) >= ESC_PERIOD_MS) {
        D.last_esc_ms = now;
        if (D.out.esc_pulse_us != D.esc_out) {
            D.esc_out = D.out.esc_pulse_us;
            trace("esc", D.esc_out); /* ground truth: when the pulse width on the ESC pin would change */
        }
    }

    /* 5. events, telemetry, persistence (route: all links) */
    cp_event_t ev;
    while (cp_sup_pop_event(&D.sup, &ev)) {
        uint8_t p[CP_LEN_EVENT];
        cp_event_encode(&ev, p);
        link_send(0xFF, CP_MSG_EVENT, p, CP_LEN_EVENT);
    }
    if (cp_elapsed(now, D.last_telemetry_ms) >= cp_sup_telemetry_period(&D.sup)) {
        D.last_telemetry_ms = now;
        cp_telemetry_t t;
        uint8_t p[CP_LEN_TELEMETRY];
        cp_sup_fill_telemetry(&D.sup, now, &t);
        cp_telemetry_encode(&t, p);
        link_send(0xFF, CP_MSG_TELEMETRY, p, CP_LEN_TELEMETRY);
    }
    cp_steer_cal_t cal;
    if (cp_sup_take_cal_save(&D.sup, &cal)) {
        diag("virtual_s3: calibration would be saved to NVS: %u..%u pol %d", cal.adc_lo, cal.adc_hi, cal.polarity);
    }
    uint16_t limit;
    if (cp_sup_take_limit_save(&D.sup, &limit)) {
        diag("virtual_s3: throttle limit would be saved to NVS: %u", limit);
    }
    if (cp_elapsed(now, D.last_stats_ms) >= STATS_LOG_PERIOD_MS) {
        D.last_stats_ms = now;
        esp_log('I', "control", "overruns (incl. excused) %lu", (unsigned long)D.overruns);
        log_stats();
    }
    tx_step();
}

/* ---- stdin commands ---- */
static void print_stats(void)
{
    fprintf(stderr,
            "virtual_s3 stats: ticks=%llu max_period_us=%lld >6ms=%llu >10ms=%llu >25ms=%llu overruns=%llu "
            "rx_bytes=%u rx_frames=%u crc=%u rx_queue_drops=%u idle_flushes=%u tx_frames=%u tx_err=%u "
            "tx_queue_drops=%u\n",
            (unsigned long long)D.ticks, (long long)(D.max_period_ns / 1000), (unsigned long long)D.tick_gt_6ms,
            (unsigned long long)D.tick_gt_10ms, (unsigned long long)D.tick_gt_25ms, (unsigned long long)D.overruns,
            D.rx_bytes, D.rx_frames, D.parser.crc_errors, D.rx_dropped, D.flushes, D.tx_frames, D.tx_err,
            D.tx_drops);
}

static void handle_cmd(char *line)
{
    char *cmd = strtok(line, " \t\r\n");
    char *arg = strtok(NULL, " \t\r\n");
    if (cmd == NULL) {
        return;
    }
    if (strcmp(cmd, "drive-mv") == 0 && arg) {
        D.drive_mv = (uint32_t)atol(arg);
    } else if (strcmp(cmd, "logic-mv") == 0 && arg) {
        D.logic_mv = (uint32_t)atol(arg);
    } else if (strcmp(cmd, "jam") == 0 && arg) {
        O.jam = atoi(arg) != 0;
        plant_apply_flags();
    } else if (strcmp(cmd, "wire-broken") == 0 && arg) {
        O.wire_broken = atoi(arg) != 0;
        plant_apply_flags();
    } else if (strcmp(cmd, "reboot") == 0) {
        float pos = D.plant.pos; /* the mechanics survive a reset */
        power_up();
        D.plant.pos = pos;
    } else if (strcmp(cmd, "stats") == 0) {
        print_stats();
    } else if (strcmp(cmd, "quit") == 0) {
        g_quit = 1;
    } else {
        diag("virtual_s3: unknown command '%s'", cmd);
    }
}

static void stdin_read(void)
{
    char tmp[128];
    ssize_t n = read(STDIN_FILENO, tmp, sizeof(tmp));
    if (n <= 0) {
        return; /* EOF/EAGAIN: keep running, SIGTERM stops us */
    }
    for (ssize_t i = 0; i < n; i++) {
        if (tmp[i] == '\n') {
            D.inbuf[D.inlen] = 0;
            handle_cmd(D.inbuf);
            D.inlen = 0;
        } else if (D.inlen + 1 < sizeof(D.inbuf)) {
            D.inbuf[D.inlen++] = tmp[i];
        }
    }
}

/* ---- pty ---- */
static void make_raw(int fd)
{
    struct termios t;
    if (tcgetattr(fd, &t) == 0) {
        cfmakeraw(&t);
        t.c_cc[VMIN] = 1;
        t.c_cc[VTIME] = 0;
        tcsetattr(fd, TCSANOW, &t);
    }
}

static int open_pty(char *slave_path, size_t cap)
{
    int m = posix_openpt(O_RDWR | O_NOCTTY);
    if (m < 0 || grantpt(m) < 0 || unlockpt(m) < 0) {
        perror("posix_openpt/grantpt/unlockpt");
        exit(1);
    }
    const char *name = ptsname(m);
    if (name == NULL) {
        perror("ptsname");
        exit(1);
    }
    snprintf(slave_path, cap, "%s", name);
    /* Hold the slave open ourselves: the pty never reports a hang-up between client sessions and the raw
     * line settings stay in force. Data written while no client reads is simply dropped (full buffer) or
     * flushed by the client's open (pyserial resets the input buffer). */
    int s = open(name, O_RDWR | O_NOCTTY);
    if (s < 0) {
        perror("open slave");
        exit(1);
    }
    D.slave = s;
    make_raw(m);
    make_raw(s);
    fcntl(m, F_SETFL, fcntl(m, F_GETFL) | O_NONBLOCK);
    return m;
}

int main(int argc, char **argv)
{
    parse_opts(argc, argv);
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_signal;
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGINT, &sa, NULL);
    signal(SIGPIPE, SIG_IGN);

    char path[256];
    D.master = open_pty(path, sizeof(path));
    D.drive_mv = O.drive_mv;
    D.logic_mv = O.logic_mv;
    if (O.trace_path) {
        D.trace = fopen(O.trace_path, "w");
        if (D.trace == NULL) {
            perror("trace");
            return 1;
        }
        setvbuf(D.trace, NULL, _IOLBF, 0);
    }
    fcntl(STDIN_FILENO, F_SETFL, fcntl(STDIN_FILENO, F_GETFL) | O_NONBLOCK);
    printf("%s\n", path);
    fflush(stdout);
    diag("virtual_s3: fw %d.%d.%d, pty %s, tick %d ms", CP_FW_MAJOR, CP_FW_MINOR, CP_FW_PATCH, path,
         CONFIG_CP_CONTROL_PERIOD_MS);

    if (O.boot_delay_ms > 0) {
        struct timespec ts = {O.boot_delay_ms / 1000, (long)(O.boot_delay_ms % 1000) * 1000000L};
        nanosleep(&ts, NULL);
    }
    power_up();

    int64_t last_wake = mono_ns();
    uint8_t buf[256];
    while (!g_quit) {
        int64_t deadline = last_wake + PERIOD_NS;
        /* the rx_task: wake at least every RX_READ_TIMEOUT_NS, parse, flush on idle */
        for (;;) {
            int64_t now = mono_ns();
            if (now >= deadline || g_quit) {
                break;
            }
            int64_t wait = deadline - now;
            if (wait > RX_READ_TIMEOUT_NS) {
                wait = RX_READ_TIMEOUT_NS;
            }
            struct pollfd pfd[2] = {{D.master, POLLIN, 0}, {STDIN_FILENO, POLLIN, 0}};
            struct timespec ts = {0, (long)wait};
            int pr = ppoll(pfd, 2, &ts, NULL);
            int64_t t = mono_ns();
            ssize_t n = 0;
            if (pr > 0 && (pfd[0].revents & POLLIN)) {
                n = read(D.master, buf, sizeof(buf));
                if (n < 0) {
                    n = 0;
                }
            }
            if (pr > 0 && (pfd[1].revents & (POLLIN | POLLHUP))) {
                stdin_read();
                if (pfd[1].revents & POLLHUP) {
                    /* stdin closed: do not spin on it */
                    int nul = open("/dev/null", O_RDONLY);
                    if (nul >= 0) {
                        dup2(nul, STDIN_FILENO);
                        close(nul);
                    }
                }
            }
            rx_process(buf, n, t);
        }
        if (g_quit) {
            break;
        }
        int64_t t = mono_ns();
        /* xTaskDelayUntil: when we were late by more than a period, do not try to catch up in a burst */
        last_wake = (t - deadline > PERIOD_NS) ? t : deadline;
        control_tick();
    }
    print_stats();
    return 0;
}
