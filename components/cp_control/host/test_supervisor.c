#include <stdlib.h>
#include <string.h>

#include "cp_supervisor.h"
#include "sim_plant.h"
#include "test_util.h"

static cp_sup_t S;
static sim_plant_t P;
static uint32_t now;
static uint8_t seq;
static uint32_t drive_mv = 8000, logic_mv = 7800;
static cp_sup_outputs_t OUT;

static uint32_t pin_for(uint32_t batt_mv)
{
    return batt_mv * 33000u / 133000u;
}

static void setup_cfg(const cp_sup_config_t *cfg, uint32_t t0)
{
    cp_sup_config_t c;
    if (cfg == NULL) {
        cp_sup_config_default(&c);
        cfg = &c;
    }
    now = t0;
    seq = 0;
    drive_mv = 8000;
    logic_mv = 7800;
    cp_sup_init(&S, cfg, now, 3);
    sim_plant_init(&P, 2000.0f, 800.0f, 3200.0f, 1);
    memset(&OUT, 0, sizeof(OUT));
}

static void setup(uint32_t t0)
{
    setup_cfg(NULL, t0);
}

static void tick_dt(uint32_t dt)
{
    now += dt;
    cp_sup_inputs_t in = {sim_plant_adc(&P), pin_for(drive_mv), pin_for(logic_mv)};
    cp_sup_tick(&S, now, &in, &OUT);
    sim_plant_step(&P, (float)dt / 1000.0f, OUT.steer_drive_permille);
}

static cp_reply_t send(uint8_t type, const uint8_t *payload, uint8_t len)
{
    cp_frame_t f;
    memset(&f, 0, sizeof(f));
    f.type = type;
    f.seq = seq++;
    f.len = len;
    if (len > 0) {
        memcpy(f.payload, payload, len);
    }
    return cp_sup_handle_frame(&S, &f, now);
}

static cp_reply_t hb(void)
{
    uint8_t p[CP_LEN_HEARTBEAT];
    cp_heartbeat_t m = {now};
    cp_heartbeat_encode(&m, p);
    return send(CP_MSG_HEARTBEAT, p, CP_LEN_HEARTBEAT);
}

static cp_reply_t motion(int16_t th, int16_t st, uint16_t dur)
{
    uint8_t p[CP_LEN_MOTION_CMD];
    cp_motion_cmd_t m = {th, st, dur};
    cp_motion_cmd_encode(&m, p);
    return send(CP_MSG_MOTION_CMD, p, CP_LEN_MOTION_CMD);
}

static cp_reply_t service(uint8_t op, int32_t arg)
{
    uint8_t p[CP_LEN_SERVICE];
    cp_service_t m = {op, arg};
    cp_service_encode(&m, p);
    return send(CP_MSG_SERVICE, p, CP_LEN_SERVICE);
}

static cp_reply_t stop(uint8_t reason)
{
    uint8_t p[1] = {reason};
    return send(CP_MSG_STOP, p, 1);
}

/* Runs ms in 5 ms ticks; heartbeat every 100 ms when with_hb. */
static void run(uint32_t ms, bool with_hb)
{
    for (uint32_t t = 0; t < ms; t += 5) {
        if (with_hb && (t % 100u) == 0u) {
            hb();
        }
        tick_dt(5);
    }
}

static void boot_ready(void)
{
    hb();
    run(3100, true);
}

static void load_cal(void)
{
    cp_steer_cal_t cal = {800, 3200, 1};
    REQUIRE(cp_sup_load_calibration(&S, &cal));
}

static void drain_events(void)
{
    cp_event_t e;
    while (cp_sup_pop_event(&S, &e)) {
    }
}

static int count_events(uint8_t id, int32_t *arg)
{
    cp_event_t e;
    int n = 0;
    while (cp_sup_pop_event(&S, &e)) {
        if (e.event_id == id) {
            n++;
            if (arg != NULL) {
                *arg = e.arg;
            }
        }
    }
    return n;
}

#define CHECK_ACK(r) CHECK_EQ((r).kind, CP_REPLY_ACK)
#define CHECK_NACK(r, why)                \
    do {                                  \
        cp_reply_t r_ = (r);              \
        CHECK_EQ(r_.kind, CP_REPLY_NACK); \
        CHECK_EQ(r_.nack_reason, (why));  \
    } while (0)

/* ---------------- boot / arming / heartbeat ---------------- */

static void test_boot_and_arming(void)
{
    setup(0);
    CHECK_EQ(cp_sup_state(&S), CP_STATE_BOOT);
    int32_t arg = -1;
    CHECK_EQ(count_events(CP_EVT_BOOT, &arg), 1);
    CHECK_EQ(arg, 3);
    for (int i = 0; i < 599; i++) { /* 2995 ms */
        if (i % 20 == 0) {
            hb();
        }
        CHECK_NACK(motion(500, 0, 1000), CP_NACK_NOT_READY);
        CHECK_NACK(motion(0, 0, 1000), CP_NACK_NOT_READY);
        tick_dt(5);
        CHECK_EQ(OUT.esc_pulse_us, 1500);
        CHECK_EQ(cp_sup_state(&S), CP_STATE_ARMING);
        CHECK((cp_sup_flags(&S) & CP_FLAG_ESC_ARMED) == 0);
    }
    tick_dt(5);
    CHECK((cp_sup_flags(&S) & CP_FLAG_ESC_ARMED) != 0);
    CHECK_EQ(count_events(CP_EVT_ESC_ARMED, NULL), 1);
    CHECK_EQ(cp_sup_state(&S), CP_STATE_IDLE);
    CHECK_ACK(motion(500, 0, 1000));
    run(200, true);
    CHECK(OUT.esc_pulse_us > 1500);
    CHECK_EQ(cp_sup_state(&S), CP_STATE_MOVING);
}

static void test_no_heartbeat_ever_is_estop(void)
{
    setup(0);
    run(5000, false);
    CHECK_EQ(cp_sup_state(&S), CP_STATE_ESTOP);
    CHECK_NACK(motion(300, 0, 500), CP_NACK_INHIBITED);
    CHECK_NACK(service(CP_SVC_STEER_CALIBRATE, 0), CP_NACK_INHIBITED);
    CHECK_EQ(OUT.esc_pulse_us, 1500);
    CHECK_EQ(count_events(CP_EVT_HEARTBEAT_LOST, NULL), 0); /* never had one */
    hb();
    tick_dt(5);
    CHECK_EQ(cp_sup_state(&S), CP_STATE_IDLE);
    CHECK_EQ(count_events(CP_EVT_HEARTBEAT_RESTORED, NULL), 1);
}

static void test_heartbeat_boundary_249_250_251(void)
{
    for (uint32_t gap = 249; gap <= 251; gap++) {
        setup(0);
        boot_ready();
        CHECK_ACK(motion(1000, 0, 2000));
        tick_dt(1);
        hb();
        uint32_t t_hb = now;
        for (uint32_t i = 0; i < 300; i++) {
            if ((i % 90u) == 0u) {
                CHECK_ACK(motion(1000, 0, 2000)); /* motion cmds do NOT feed the watchdog */
            }
            tick_dt(1);
            if (now - t_hb == gap) {
                break;
            }
        }
        drain_events();
        if (gap <= 250) {
            CHECK((cp_sup_flags(&S) & CP_FLAG_HEARTBEAT_OK) != 0);
            CHECK(OUT.esc_pulse_us > 1500);
            CHECK_EQ(cp_sup_state(&S), CP_STATE_MOVING);
        } else {
            CHECK((cp_sup_flags(&S) & CP_FLAG_HEARTBEAT_OK) == 0);
            CHECK_EQ(OUT.esc_pulse_us, 1500);
            CHECK_EQ(cp_sup_state(&S), CP_STATE_ESTOP);
        }
    }
    /* The LOST event carries the gap. */
    setup(0);
    boot_ready();
    hb();
    uint32_t t_hb = now;
    while (now - t_hb <= 250) {
        tick_dt(1);
    }
    int32_t arg = 0;
    CHECK_EQ(count_events(CP_EVT_HEARTBEAT_LOST, &arg), 1);
    CHECK_EQ(arg, 251);
}

static void test_malformed_heartbeat_does_not_feed(void)
{
    setup(0);
    boot_ready();
    hb();
    uint8_t p[8] = {0};
    for (int i = 0; i < 60; i++) {
        CHECK_NACK(send(CP_MSG_HEARTBEAT, p, 3), CP_NACK_BAD_LENGTH);
        CHECK_NACK(send(CP_MSG_HEARTBEAT, p, 5), CP_NACK_BAD_LENGTH);
        tick_dt(5);
    }
    CHECK_EQ(cp_sup_state(&S), CP_STATE_ESTOP);
}

/* Drives the system into a given situation, then removes the heartbeat and checks that the pulse
 * is exactly neutral on the first tick past the timeout (1 ms ticks). */
typedef void (*situation_fn)(void);

static void sit_idle(void) {}
static void sit_forward(void)
{
    CHECK_ACK(motion(1000, 300, 2000));
    run(600, true);
}
static void sit_reverse(void)
{
    CHECK_ACK(motion(-1000, -300, 2000));
    run(600, true);
}
static void sit_decel_after_expiry(void)
{
    CHECK_ACK(motion(1000, 0, 700));
    run(700, true);
    tick_dt(5);
}
static void sit_calibrating(void)
{
    CHECK_ACK(service(CP_SVC_STEER_CALIBRATE, 0));
    run(400, true);
}
static void sit_fault(void)
{
    cp_sup_raise_fault(&S, CP_FAULT_LOOP_OVERRUN, now);
    run(50, true);
}
static void sit_cutoff(void)
{
    drive_mv = 6000;
    run(4000, true);
    drive_mv = 8000;
}

static void check_loss_in(situation_fn fn, const char *name, bool reverse_double_tap)
{
    cp_sup_config_t c;
    cp_sup_config_default(&c);
    if (reverse_double_tap) {
        c.throttle.reverse_mode = CP_REVERSE_DOUBLE_TAP;
    }
    setup_cfg(&c, 0xFFFFFFFFu - 3500u);
    load_cal();
    boot_ready();
    fn();
    hb();
    uint32_t t_hb = now;
    while (now - t_hb <= 250) {
        tick_dt(1);
    }
    if (OUT.esc_pulse_us != 1500) {
        fprintf(stderr, "situation %s: pulse %u after heartbeat loss\n", name, OUT.esc_pulse_us);
    }
    CHECK_EQ(OUT.esc_pulse_us, 1500);
    CHECK(cp_sup_state(&S) == CP_STATE_ESTOP || cp_sup_state(&S) == CP_STATE_FAULT);
    for (int i = 0; i < 200; i++) {
        tick_dt(5);
        CHECK_EQ(OUT.esc_pulse_us, 1500);
    }
    CHECK((cp_sup_flags(&S) & CP_FLAG_STEER_CALIBRATING) == 0);
    if (cp_sup_faults(&S) == 0u) {
        cp_telemetry_t t;
        cp_sup_fill_telemetry(&S, now, &t);
        CHECK_EQ(t.steer_target_permille, 0); /* wheels to centre */
        CHECK(abs(t.steer_pos_permille) <= 60);
    }
    /* Restoring the heartbeat never resumes the old motion. */
    hb();
    for (int i = 0; i < 100; i++) {
        if (i % 20 == 0) {
            hb();
        }
        tick_dt(5);
        CHECK_EQ(OUT.esc_pulse_us, 1500);
    }
    if (cp_sup_faults(&S) == 0u) {
        CHECK_EQ(cp_sup_state(&S), CP_STATE_IDLE);
    }
}

static void test_heartbeat_loss_in_every_state(void)
{
    situation_fn fns[] = {sit_idle, sit_forward, sit_reverse, sit_decel_after_expiry, sit_calibrating,
                          sit_fault, sit_cutoff};
    const char *names[] = {"idle", "forward", "reverse", "decel", "calibrating", "fault", "cutoff"};
    for (unsigned k = 0; k < sizeof(fns) / sizeof(fns[0]); k++) {
        check_loss_in(fns[k], names[k], false);
        check_loss_in(fns[k], names[k], true);
    }
    /* Double tap: loss during the brake pulse. */
    cp_sup_config_t c;
    cp_sup_config_default(&c);
    c.throttle.reverse_mode = CP_REVERSE_DOUBLE_TAP;
    setup_cfg(&c, 0);
    boot_ready();
    hb();
    uint32_t t_hb = now;
    while (now - t_hb < 150) {
        tick_dt(1);
    }
    CHECK_ACK(motion(-1000, 0, 2000)); /* brake pulse runs from 150 to 300 ms */
    while (now - t_hb < 250) {
        tick_dt(1);
    }
    CHECK_EQ(OUT.esc_pulse_us, 1350); /* braking at 250 ms */
    tick_dt(1);
    CHECK_EQ(OUT.esc_pulse_us, 1500);
}

static void test_heartbeat_loss_aborts_calibration(void)
{
    setup(0);
    boot_ready();
    drain_events();
    CHECK_ACK(service(CP_SVC_STEER_CALIBRATE, 0));
    run(500, true);
    run(300, false);
    int32_t arg = -1;
    CHECK_EQ(count_events(CP_EVT_STEER_CALIB_FAILED, &arg), 1);
    CHECK_EQ(arg, CP_STEER_CAL_ABORTED);
    CHECK_EQ(cp_sup_faults(&S), 0);
    CHECK(OUT.steer_drive_permille == 0);
}

/* ---------------- motion ---------------- */

static void test_motion_expiry(void)
{
    setup(0);
    load_cal();
    boot_ready();
    drain_events();
    CHECK_ACK(motion(1000, 500, 300));
    uint32_t t0 = now;
    uint32_t expired_at = 0;
    for (int i = 0; i < 200; i++) {
        if (i % 20 == 0) {
            hb();
        }
        tick_dt(5);
        cp_event_t e;
        while (cp_sup_pop_event(&S, &e)) {
            if (e.event_id == CP_EVT_MOTION_EXPIRED) {
                expired_at = e.uptime_ms;
            }
        }
    }
    CHECK(expired_at != 0);
    CHECK(expired_at - t0 >= 300 && expired_at - t0 <= 305);
    CHECK_EQ(OUT.esc_pulse_us, 1500);
    CHECK_EQ(cp_sup_state(&S), CP_STATE_IDLE);
    cp_telemetry_t t;
    cp_sup_fill_telemetry(&S, now, &t);
    CHECK_EQ(t.steer_target_permille, 500); /* steering holds the last target */
    CHECK(abs(t.steer_pos_permille - 500) <= 60);
    /* Expiry ramps (does not cut): right after expiry the pulse is still above neutral. */
    CHECK_ACK(motion(1000, 0, 1000));
    run(995, true);
    uint16_t before = OUT.esc_pulse_us;
    run(10, true);
    CHECK(OUT.esc_pulse_us > 1500 && OUT.esc_pulse_us <= before);
    run(300, true);
    CHECK_EQ(OUT.esc_pulse_us, 1500);
}

static void test_motion_replaced_resets_deadline(void)
{
    setup(0);
    boot_ready();
    CHECK_ACK(motion(500, 0, 200));
    run(150, true);
    CHECK_ACK(motion(500, 0, 200));
    run(150, true);
    CHECK_EQ(cp_throttle_target(&S.throttle), 500);
    run(100, true);
    CHECK_EQ(cp_throttle_target(&S.throttle), 0);
}

static void test_stop_is_immediate(void)
{
    setup(0);
    load_cal();
    boot_ready();
    CHECK_ACK(motion(1000, 600, 2000));
    run(800, true);
    CHECK(OUT.esc_pulse_us > 1500);
    CHECK_ACK(stop(CP_STOP_USER));
    tick_dt(5);
    CHECK_EQ(OUT.esc_pulse_us, 1500);
    cp_telemetry_t t;
    cp_sup_fill_telemetry(&S, now, &t);
    CHECK(abs(t.steer_target_permille - t.steer_pos_permille) <= 1); /* hold where it is */
    run(500, true);
    CHECK_EQ(OUT.esc_pulse_us, 1500);
    CHECK_EQ(cp_sup_state(&S), CP_STATE_IDLE);
    /* STOP with any reason value is executed. */
    CHECK_ACK(stop(2));
    CHECK_ACK(stop(255));
    /* STOP aborts a calibration */
    drain_events();
    CHECK_ACK(service(CP_SVC_STEER_CALIBRATE, 0));
    run(300, true);
    CHECK_ACK(stop(0));
    int32_t arg = -1;
    CHECK_EQ(count_events(CP_EVT_STEER_CALIB_FAILED, &arg), 1);
    CHECK_EQ(arg, CP_STEER_CAL_ABORTED);
    CHECK((cp_sup_flags(&S) & CP_FLAG_STEER_CALIBRATED) != 0); /* previous calibration restored */
}

/* ---------------- NACK matrix ---------------- */

static void test_nack_matrix_lengths_and_types(void)
{
    setup(0);
    boot_ready();
    uint8_t z[255];
    memset(z, 0, sizeof(z));
    const struct {
        uint8_t type;
        uint8_t len;
    } fixed[] = {{CP_MSG_HEARTBEAT, 4}, {CP_MSG_MOTION_CMD, 6}, {CP_MSG_GESTURE, 5}, {CP_MSG_STOP, 1},
                 {CP_MSG_SERVICE, 5}};
    for (unsigned k = 0; k < 5; k++) {
        const uint8_t lens[] = {0, (uint8_t)(fixed[k].len - 1), (uint8_t)(fixed[k].len + 1), 255};
        for (unsigned j = 0; j < 4; j++) {
            cp_reply_t r = send(fixed[k].type, z, lens[j]);
            CHECK_NACK(r, CP_NACK_BAD_LENGTH);
            CHECK_EQ(r.type, fixed[k].type);
            CHECK_EQ(r.seq, (uint8_t)(seq - 1));
        }
    }
    /* Types the S3 sends itself: ignored, never answered (no reply loops). */
    const uint8_t silent[] = {CP_MSG_TELEMETRY, CP_MSG_SECTORS, CP_MSG_EVENT, CP_MSG_INFO, CP_MSG_LOG,
                              CP_MSG_MOOD, CP_MSG_FACE, CP_MSG_ACK, CP_MSG_NACK};
    for (unsigned k = 0; k < sizeof(silent); k++) {
        CHECK_EQ(send(silent[k], z, 3).kind, CP_REPLY_NONE);
        CHECK_EQ(send(silent[k], z, 0).kind, CP_REPLY_NONE);
    }
    const uint8_t unknown[] = {0x00, 0x05, 0x07, 0x0F, 0x15, 0x22, 0x50, 0x7D, 0x80, 0xFF};
    for (unsigned k = 0; k < sizeof(unknown); k++) {
        CHECK_NACK(send(unknown[k], z, 2), CP_NACK_UNKNOWN_TYPE);
    }
    /* HEARTBEAT: no reply. GESTURE: unsupported in stage 1. */
    CHECK_EQ(hb().kind, CP_REPLY_NONE);
    for (uint8_t g = 0; g < 10; g++) {
        uint8_t p[5] = {g, 0, 0, 100, 0};
        CHECK_NACK(send(CP_MSG_GESTURE, p, 5), CP_NACK_UNSUPPORTED);
    }
}

static void test_nack_matrix_motion(void)
{
    cp_sup_config_t c;
    setup(0);
    boot_ready();
    CHECK_NACK(motion(1001, 0, 100), CP_NACK_BAD_VALUE);
    CHECK_NACK(motion(-1001, 0, 100), CP_NACK_BAD_VALUE);
    CHECK_NACK(motion(0, 1001, 100), CP_NACK_BAD_VALUE);
    CHECK_NACK(motion(0, -1001, 100), CP_NACK_BAD_VALUE);
    CHECK_NACK(motion(0, 0, 0), CP_NACK_BAD_VALUE);
    CHECK_NACK(motion(0, 0, 2001), CP_NACK_BAD_VALUE);
    CHECK_NACK(motion(INT16_MIN, 0, 100), CP_NACK_BAD_VALUE);
    CHECK_EQ(cp_throttle_target(&S.throttle), 0); /* nothing executed */
    CHECK_ACK(motion(1000, 0, 2000));
    CHECK_ACK(motion(-1000, 0, 1));
    CHECK_ACK(motion(0, 0, 100)); /* uncalibrated, steer 0: accepted, steer ignored */
    CHECK_NACK(motion(0, 1, 100), CP_NACK_NOT_READY); /* steering not calibrated */
    CHECK_NACK(motion(200, -5, 100), CP_NACK_NOT_READY);
    /* calibrating -> BUSY */
    CHECK_ACK(service(CP_SVC_STEER_CALIBRATE, 0));
    CHECK_NACK(motion(100, 0, 100), CP_NACK_BUSY);
    CHECK_NACK(motion(0, 0, 100), CP_NACK_BUSY);
    CHECK_ACK(stop(0));
    /* fault -> INHIBITED */
    cp_sup_raise_fault(&S, CP_FAULT_LINK_RX_OVERFLOW, now);
    CHECK_NACK(motion(100, 0, 100), CP_NACK_INHIBITED);
    CHECK_NACK(motion(0, 0, 100), CP_NACK_INHIBITED);
    CHECK_ACK(service(CP_SVC_CLEAR_FAULT, 0));
    CHECK_ACK(motion(100, 0, 100));
    /* reverse disabled -> UNSUPPORTED */
    cp_sup_config_default(&c);
    c.throttle.reverse_mode = CP_REVERSE_DISABLED;
    setup_cfg(&c, 0);
    boot_ready();
    CHECK_NACK(motion(-1, 0, 100), CP_NACK_UNSUPPORTED);
    CHECK_ACK(motion(1, 0, 100));
    /* drive battery cutoff -> throttle INHIBITED, steering still allowed */
    setup(0);
    load_cal();
    boot_ready();
    CHECK_ACK(motion(800, 0, 2000));
    run(500, true);
    drive_mv = 6400;
    for (int i = 0; i < 1000 && (cp_sup_flags(&S) & CP_FLAG_DRIVE_BATT_CUTOFF) == 0; i++) {
        if (i % 20 == 0) {
            hb();
            CHECK_ACK(motion(0, 0, 100)); /* keep the throttle quiet so the gated check runs */
        }
        tick_dt(5);
    }
    CHECK((cp_sup_flags(&S) & CP_FLAG_DRIVE_BATT_CUTOFF) != 0);
    CHECK_NACK(motion(100, 0, 100), CP_NACK_INHIBITED);
    CHECK_ACK(motion(0, 700, 1000));
    run(800, true);
    cp_telemetry_t t;
    cp_sup_fill_telemetry(&S, now, &t);
    CHECK(abs(t.steer_pos_permille - 700) <= 60);
    CHECK_EQ(OUT.esc_pulse_us, 1500);
    /* logic battery cutoff also inhibits the throttle */
    setup(0);
    boot_ready();
    logic_mv = 6000;
    run(3000, true);
    CHECK((cp_sup_flags(&S) & CP_FLAG_LOGIC_BATT_CUTOFF) != 0);
    CHECK_NACK(motion(100, 0, 100), CP_NACK_INHIBITED);
}

static void test_nack_matrix_service(void)
{
    setup(0);
    CHECK_NACK(service(CP_SVC_STEER_CALIBRATE, 0), CP_NACK_INHIBITED); /* no heartbeat yet */
    boot_ready();
    CHECK_NACK(service(CP_SVC_STEER_CALIBRATE, 1), CP_NACK_BAD_VALUE);
    CHECK_NACK(service(CP_SVC_CLEAR_FAULT, -1), CP_NACK_BAD_VALUE);
    CHECK_NACK(service(CP_SVC_SET_THROTTLE_LIMIT, -1), CP_NACK_BAD_VALUE);
    CHECK_NACK(service(CP_SVC_SET_THROTTLE_LIMIT, 1001), CP_NACK_BAD_VALUE);
    CHECK_NACK(service(CP_SVC_REQUEST_INFO, 7), CP_NACK_BAD_VALUE);
    CHECK_NACK(service(CP_SVC_SET_TELEMETRY_PERIOD, 19), CP_NACK_BAD_VALUE);
    CHECK_NACK(service(CP_SVC_SET_TELEMETRY_PERIOD, 1001), CP_NACK_BAD_VALUE);
    CHECK_NACK(service(0, 0), CP_NACK_UNSUPPORTED);
    CHECK_NACK(service(6, 0), CP_NACK_UNSUPPORTED);
    CHECK_NACK(service(255, 0), CP_NACK_UNSUPPORTED);

    CHECK_ACK(service(CP_SVC_SET_TELEMETRY_PERIOD, 20));
    CHECK_EQ(cp_sup_telemetry_period(&S), 20);
    CHECK_ACK(service(CP_SVC_SET_TELEMETRY_PERIOD, 1000));
    CHECK_EQ(cp_sup_telemetry_period(&S), 1000);

    cp_reply_t r = service(CP_SVC_REQUEST_INFO, 0);
    CHECK_ACK(r);
    CHECK(r.send_info);

    uint16_t saved = 0;
    CHECK(!cp_sup_take_limit_save(&S, &saved));
    CHECK_ACK(service(CP_SVC_SET_THROTTLE_LIMIT, 1000));
    CHECK_EQ(cp_sup_throttle_limit(&S), 300); /* clamped to the ceiling */
    CHECK(cp_sup_take_limit_save(&S, &saved));
    CHECK_EQ(saved, 300);
    CHECK(!cp_sup_take_limit_save(&S, &saved));
    CHECK_ACK(service(CP_SVC_SET_THROTTLE_LIMIT, 0));
    CHECK_EQ(cp_sup_throttle_limit(&S), 0);
    CHECK_ACK(motion(1000, 0, 500));
    run(300, true);
    CHECK_EQ(OUT.esc_pulse_us, 1500); /* limit 0: nothing moves */
    CHECK_ACK(service(CP_SVC_SET_THROTTLE_LIMIT, 150));

    /* CLEAR_FAULT only while the throttle is neutral */
    CHECK_ACK(motion(1000, 0, 2000));
    run(300, true);
    CHECK_NACK(service(CP_SVC_CLEAR_FAULT, 0), CP_NACK_INHIBITED);
    CHECK_ACK(stop(0));
    CHECK_ACK(service(CP_SVC_CLEAR_FAULT, 0));
    CHECK_EQ(count_events(CP_EVT_FAULT_CLEARED, NULL), 0); /* nothing to clear: no event */

    /* calibration busy / fault */
    CHECK_ACK(service(CP_SVC_STEER_CALIBRATE, 0));
    CHECK_NACK(service(CP_SVC_STEER_CALIBRATE, 0), CP_NACK_BUSY);
    CHECK_ACK(stop(0));
    cp_sup_raise_fault(&S, CP_FAULT_LOOP_OVERRUN, now);
    CHECK_NACK(service(CP_SVC_STEER_CALIBRATE, 0), CP_NACK_INHIBITED);
    drain_events();
    CHECK_ACK(service(CP_SVC_CLEAR_FAULT, 0));
    int32_t arg = 0;
    CHECK_EQ(count_events(CP_EVT_FAULT_CLEARED, &arg), 1);
    CHECK_EQ(arg, CP_FAULT_LOOP_OVERRUN);
}

/* ---------------- faults ---------------- */

static void test_faults_inhibit_and_clear(void)
{
    setup(0);
    load_cal();
    boot_ready();
    CHECK_ACK(motion(1000, 0, 2000));
    run(500, true);
    CHECK(OUT.esc_pulse_us > 1500);
    cp_sup_raise_fault(&S, CP_FAULT_LOOP_OVERRUN, now);
    cp_sup_raise_fault(&S, 0x8000, now); /* unknown bits are ignored */
    tick_dt(5);
    CHECK_EQ(OUT.esc_pulse_us, 1500);
    CHECK_EQ(OUT.steer_drive_permille, 0);
    CHECK_EQ(cp_sup_state(&S), CP_STATE_FAULT);
    CHECK_EQ(cp_sup_faults(&S), CP_FAULT_LOOP_OVERRUN);
    run(500, true);
    CHECK_EQ(cp_sup_state(&S), CP_STATE_FAULT); /* latched */
    CHECK_ACK(service(CP_SVC_CLEAR_FAULT, 0));
    run(20, true);
    CHECK_EQ(cp_sup_state(&S), CP_STATE_IDLE);
    CHECK_EQ(OUT.esc_pulse_us, 1500); /* old motion not resumed */

    /* Steering stall -> FAULT, throttle inhibited too. */
    drain_events();
    CHECK_ACK(motion(600, 0, 2000));
    run(300, true);
    P.jammed = true;
    CHECK_ACK(motion(600, 900, 2000));
    for (int i = 0; i < 200 && cp_sup_faults(&S) == 0u; i++) {
        if (i % 20 == 0) {
            hb();
        }
        tick_dt(5);
    }
    CHECK_EQ(cp_sup_faults(&S), CP_FAULT_STEER_STALL);
    CHECK_EQ(OUT.esc_pulse_us, 1500);
    CHECK_EQ(OUT.steer_drive_permille, 0);
    CHECK_EQ(count_events(CP_EVT_STEER_STALL, NULL), 1);
    CHECK_NACK(motion(100, 0, 100), CP_NACK_INHIBITED);
    run(1000, true);
    CHECK_EQ(OUT.steer_drive_permille, 0);
    P.jammed = false;
    CHECK_ACK(service(CP_SVC_CLEAR_FAULT, 0));
    run(100, true);
    CHECK_EQ(cp_sup_state(&S), CP_STATE_IDLE);
    CHECK_ACK(motion(0, -400, 1000));
    run(900, true);
    cp_telemetry_t t;
    cp_sup_fill_telemetry(&S, now, &t);
    CHECK(abs(t.steer_pos_permille + 400) <= 60);

    /* Broken pot wire -> ADC range fault. */
    P.wire_broken = true;
    P.broken_value = 0;
    run(200, true);
    CHECK((cp_sup_faults(&S) & CP_FAULT_STEER_ADC_RANGE) != 0);
    CHECK_EQ(OUT.steer_drive_permille, 0);
}

static void test_calibration_via_service(void)
{
    setup(0);
    boot_ready();
    drain_events();
    CHECK((cp_sup_flags(&S) & CP_FLAG_STEER_CALIBRATED) == 0);
    CHECK_ACK(motion(500, 0, 2000));
    run(300, true);
    CHECK_ACK(service(CP_SVC_STEER_CALIBRATE, 0));
    tick_dt(5);
    CHECK_EQ(OUT.esc_pulse_us, 1500); /* calibration stops the car */
    CHECK((cp_sup_flags(&S) & CP_FLAG_STEER_CALIBRATING) != 0);
    for (int i = 0; i < 4000 && (cp_sup_flags(&S) & CP_FLAG_STEER_CALIBRATING); i++) {
        if (i % 20 == 0) {
            hb();
        }
        tick_dt(5);
        CHECK_EQ(OUT.esc_pulse_us, 1500);
    }
    CHECK((cp_sup_flags(&S) & CP_FLAG_STEER_CALIBRATED) != 0);
    CHECK_EQ(count_events(CP_EVT_STEER_CALIB_DONE, NULL), 1);
    cp_steer_cal_t cal;
    CHECK(cp_sup_take_cal_save(&S, &cal));
    CHECK(abs((int)cal.adc_lo - 800) <= 12 && abs((int)cal.adc_hi - 3200) <= 12);
    CHECK(!cp_sup_take_cal_save(&S, &cal));
    CHECK(cp_sup_actuators_idle(&S));
    CHECK_ACK(motion(0, 1000, 1500));
    run(1200, true);
    cp_telemetry_t t;
    cp_sup_fill_telemetry(&S, now, &t);
    CHECK(abs(t.steer_pos_permille - 1000) <= 60);
    /* failure -> FAULT with CALIB_FAILED */
    P.motor_disconnected = true;
    drain_events();
    CHECK_ACK(service(CP_SVC_STEER_CALIBRATE, 0));
    run(15000, true);
    CHECK_EQ(cp_sup_faults(&S), CP_FAULT_STEER_CALIB_FAILED);
    CHECK_EQ(cp_sup_state(&S), CP_STATE_FAULT);
    /* item 10: the previous good calibration is kept (as after a reboot), the fault still latches */
    CHECK((cp_sup_flags(&S) & CP_FLAG_STEER_CALIBRATED) != 0);
    int32_t arg = 0;
    CHECK_EQ(count_events(CP_EVT_STEER_CALIB_FAILED, &arg), 1);
    CHECK_EQ(arg, CP_STEER_CAL_NO_MOVEMENT);
    CHECK(!cp_sup_take_cal_save(&S, &cal));
    CHECK_NACK(motion(0, 100, 100), CP_NACK_INHIBITED);
    CHECK_ACK(service(CP_SVC_CLEAR_FAULT, 0));
    run(20, true);
    CHECK_EQ(cp_sup_state(&S), CP_STATE_IDLE);
    P.motor_disconnected = false;
    CHECK_ACK(motion(0, -300, 1000));
    run(900, true);
    cp_sup_fill_telemetry(&S, now, &t);
    CHECK(abs(t.steer_pos_permille + 300) <= 60);
}

static void test_drive_pack_absent_disarms(void)
{
    setup(0);
    load_cal();
    boot_ready();
    drain_events();
    CHECK_ACK(motion(800, 0, 2000));
    run(300, true);
    drive_mv = 0;
    run(400, true);
    CHECK_EQ(OUT.esc_pulse_us, 1500);
    CHECK_EQ(cp_sup_state(&S), CP_STATE_ARMING);
    CHECK((cp_sup_flags(&S) & CP_FLAG_ESC_ARMED) == 0);
    CHECK((cp_sup_flags(&S) & CP_FLAG_DRIVE_BATT_CUTOFF) != 0);
    int32_t arg = -1;
    CHECK_EQ(count_events(CP_EVT_DRIVE_BATT_CUTOFF, &arg), 1);
    CHECK(arg < 2000);
    CHECK_NACK(motion(100, 0, 100), CP_NACK_NOT_READY);
    CHECK_ACK(motion(0, 500, 1000)); /* bench: steering works without the drive pack */
    run(900, true);
    cp_telemetry_t t;
    cp_sup_fill_telemetry(&S, now, &t);
    CHECK(abs(t.steer_pos_permille - 500) <= 60);
    /* Pack connected: new 3 s neutral hold, then armed again. */
    drive_mv = 8100;
    run(500, true);
    CHECK_NACK(motion(100, 0, 100), CP_NACK_NOT_READY);
    CHECK_EQ(cp_sup_state(&S), CP_STATE_ARMING);
    run(3000, true);
    CHECK((cp_sup_flags(&S) & CP_FLAG_ESC_ARMED) != 0);
    CHECK_EQ(count_events(CP_EVT_ESC_ARMED, NULL), 1);
    CHECK((cp_sup_flags(&S) & CP_FLAG_DRIVE_BATT_CUTOFF) == 0);
    CHECK_ACK(motion(100, 0, 500));
    /* Policy IGNORE: an unwired divider never blocks anything. */
    cp_sup_config_t c;
    cp_sup_config_default(&c);
    c.drive_batt.absent_policy = CP_BATT_ABSENT_IGNORE;
    setup_cfg(&c, 0);
    drive_mv = 0;
    boot_ready();
    CHECK((cp_sup_flags(&S) & (CP_FLAG_DRIVE_BATT_CUTOFF | CP_FLAG_DRIVE_BATT_WARN)) == 0);
    CHECK_ACK(motion(500, 0, 1000));
    run(300, true);
    CHECK(OUT.esc_pulse_us > 1500);
}

static void test_telemetry_fields(void)
{
    setup(1234);
    cp_telemetry_t t;
    tick_dt(5);
    cp_sup_fill_telemetry(&S, now, &t);
    CHECK_EQ(t.uptime_ms, now);
    CHECK_EQ(t.state, CP_STATE_ARMING);
    CHECK_EQ(t.steer_pos_permille, CP_STEER_POS_UNKNOWN);
    CHECK_EQ(t.esc_pulse_us, 1500);
    CHECK(abs((int)t.vbat_drive_mv - 8000) <= 10);
    CHECK(abs((int)t.vbat_logic_mv - 7800) <= 10);
    CHECK_EQ(t.speed_mm_s, 0);
    CHECK_EQ(t.fault_flags, 0);
    load_cal();
    boot_ready();
    CHECK_ACK(motion(500, -300, 2000));
    run(600, true);
    cp_sup_fill_telemetry(&S, now, &t);
    CHECK_EQ(t.state, CP_STATE_MOVING);
    CHECK_EQ(t.throttle_target_permille, 500);
    CHECK_EQ(t.throttle_applied_permille, 500);
    CHECK_EQ(t.esc_pulse_us, 1550);
    CHECK_EQ(t.steer_target_permille, -300);
    CHECK(abs(t.steer_pos_permille + 300) <= 60);
    CHECK(t.steer_adc_raw > 800 && t.steer_adc_raw < 3200);
    CHECK_EQ(t.flags, CP_FLAG_HEARTBEAT_OK | CP_FLAG_STEER_CALIBRATED | CP_FLAG_ESC_ARMED);
    CHECK_EQ(cp_sup_reset_reason(&S), 3);
    CHECK_EQ(cp_sup_events_dropped(&S), 0);
}

static void test_event_queue_overflow_counts(void)
{
    setup(0);
    for (int i = 0; i < 40; i++) {
        hb();
        run(300, false); /* lost + restored each time, never drained */
    }
    CHECK(cp_sup_events_dropped(&S) > 0);
    int n = 0;
    cp_event_t e;
    while (cp_sup_pop_event(&S, &e)) {
        n++;
    }
    CHECK_EQ(n, (int)CP_EVQ_CAPACITY);
}

/* ---------------- property test: whole system ---------------- */

static void test_property_random_frames(void)
{
    uint32_t rng = 0xBADC0DEu;
    for (int run_i = 0; run_i < 30; run_i++) {
        cp_sup_config_t c;
        cp_sup_config_default(&c);
        c.throttle.reverse_mode = (cp_reverse_mode_t)(run_i % 3);
        setup_cfg(&c, test_rand(&rng));
        if (run_i % 2 == 0) {
            load_cal();
        }
        uint32_t t_start = now;
        uint32_t last_hb = 0;
        bool hb_seen = false;
        for (int step = 0; step < 20000; step++) {
            int op = test_rand_range(&rng, 0, 99);
            if (op < 25) {
                hb();
                last_hb = now;
                hb_seen = true;
            } else if (op < 45) {
                motion((int16_t)test_rand_range(&rng, -1100, 1100), (int16_t)test_rand_range(&rng, -1100, 1100),
                       (uint16_t)test_rand_range(&rng, 0, 2100));
            } else if (op < 48) {
                stop((uint8_t)test_rand_range(&rng, 0, 255));
            } else if (op < 53) {
                service((uint8_t)test_rand_range(&rng, 0, 7), test_rand_range(&rng, -10, 1100));
            } else if (op < 56) {
                uint8_t junk[16];
                for (int j = 0; j < 16; j++) {
                    junk[j] = (uint8_t)test_rand(&rng);
                }
                send((uint8_t)test_rand(&rng), junk, (uint8_t)test_rand_range(&rng, 0, 16));
            } else if (op < 57) {
                drive_mv = (uint32_t)test_rand_range(&rng, 0, 8600);
            } else if (op < 58) {
                cp_sup_raise_fault(&S, CP_FAULT_LOOP_OVERRUN, now);
            } else if (op < 59) {
                P.jammed = !P.jammed;
            }
            tick_dt((uint32_t)test_rand_range(&rng, 1, 12));
            int32_t p = OUT.esc_pulse_us;
            CHECK(p >= 1000 && p <= 2000);
            CHECK(abs(p - 1500) <= 150); /* ceiling 300 of 500 us */
            if (now - t_start < 3000) {
                CHECK_EQ(p, 1500); /* never before arming */
            }
            if (!hb_seen || now - last_hb > 250) {
                CHECK_EQ(p, 1500);
            }
            if (cp_sup_faults(&S) != 0u) {
                CHECK_EQ(p, 1500);
                CHECK_EQ(OUT.steer_drive_permille, 0);
            }
            CHECK(abs(OUT.steer_drive_permille) <= 500);
            if (!(cp_sup_flags(&S) & (CP_FLAG_STEER_CALIBRATED | CP_FLAG_STEER_CALIBRATING))) {
                CHECK_EQ(OUT.steer_drive_permille, 0);
            }
            if (g_failures > 20) {
                return;
            }
        }
    }
}

static void test_time_wrap_motion_and_loss(void)
{
    setup(0xFFFFFFFFu - 2000u);
    boot_ready(); /* crosses 2^32 during arming */
    CHECK_EQ(cp_sup_state(&S), CP_STATE_IDLE);
    CHECK(now < 2000u);
    setup(0xFFFFFFFFu - 3500u);
    boot_ready();
    CHECK_ACK(motion(1000, 0, 1000)); /* deadline crosses the wrap */
    run(500, true);
    CHECK(OUT.esc_pulse_us > 1500);
    run(600, true);
    CHECK_EQ(cp_throttle_target(&S.throttle), 0);
    setup(0xFFFFFFFFu - 3150u);
    boot_ready();
    hb();
    uint32_t t_hb = now;
    CHECK_ACK(motion(1000, 0, 2000));
    while ((uint32_t)(now - t_hb) <= 250u) {
        CHECK((cp_sup_flags(&S) & CP_FLAG_HEARTBEAT_OK) != 0);
        tick_dt(1);
    }
    CHECK_EQ(OUT.esc_pulse_us, 1500);
    CHECK_EQ(cp_sup_state(&S), CP_STATE_ESTOP);
}

/* ---------------- review regressions ---------------- */

/* Item 6: a short drive-pack dip (ESC browns out, firmware sees 4 V for 60 ms) forces a new neutral hold. */
static void test_review_drive_dip_forces_rearm(void)
{
    setup(0);
    boot_ready();
    CHECK_ACK(motion(800, 0, 2000));
    run(300, true);
    CHECK(OUT.esc_pulse_us > 1500);
    drive_mv = 4000;
    run(60, true);
    drive_mv = 8000;
    run(20, true);
    CHECK_EQ(OUT.esc_pulse_us, 1500);
    CHECK((cp_sup_flags(&S) & CP_FLAG_ESC_ARMED) == 0);
    CHECK_NACK(motion(100, 0, 100), CP_NACK_NOT_READY);
    uint32_t t_back = now;
    while (now - t_back < 2900) {
        run(5, true);
        CHECK_EQ(OUT.esc_pulse_us, 1500);
    }
    run(300, true);
    CHECK((cp_sup_flags(&S) & CP_FLAG_ESC_ARMED) != 0);
    CHECK_ACK(motion(100, 0, 100));
}

/* Item 11: whole-system fuzz with the reviewer's invariants. */
static void fuzz_invariants(cp_reverse_mode_t rm, uint32_t seed)
{
    cp_sup_config_t c;
    cp_sup_config_default(&c);
    c.throttle.reverse_mode = rm;
    setup_cfg(&c, 0xFFFF0000u);
    load_cal();
    uint32_t rng = seed;
    uint32_t last_hb = 0;
    bool hb_seen = false;
    uint32_t motion_end = now;
    bool motion_any = false;
    uint32_t drive_present_since = now;
    bool drive_was_absent = false;
    int last_sign = 0;
    uint32_t neutral_start = now;
    bool in_neutral = true;
    int fails = 0;
#define INV(cond, ...)                                                                   \
    do {                                                                                 \
        if (!(cond)) {                                                                   \
            if (fails++ < 5) {                                                           \
                fprintf(stderr, "rm %d t=%u: ", (int)rm, now);                           \
                fprintf(stderr, __VA_ARGS__);                                            \
                fprintf(stderr, "\n");                                                   \
            }                                                                            \
        }                                                                                \
    } while (0)
    for (int step = 0; step < 150000 && fails < 20; step++) {
        int op = test_rand_range(&rng, 0, 999);
        if (op < 250) {
            hb();
            last_hb = now;
            hb_seen = true;
        } else if (op < 400) {
            int16_t th = (int16_t)test_rand_range(&rng, -1000, 1000);
            int16_t st = (int16_t)test_rand_range(&rng, -1000, 1000);
            uint16_t d = (uint16_t)test_rand_range(&rng, 1, 2000);
            if (test_rand_range(&rng, 0, 3) == 0) {
                st = 0;
            }
            if (motion(th, st, d).kind == CP_REPLY_ACK) {
                motion_end = now + d;
                motion_any = true;
            }
        } else if (op < 410) {
            stop(0);
        } else if (op < 430) {
            service(CP_SVC_SET_THROTTLE_LIMIT, test_rand_range(&rng, 0, 1000));
        } else if (op < 435) {
            service(CP_SVC_CLEAR_FAULT, 0);
        } else if (op < 437) {
            service(CP_SVC_STEER_CALIBRATE, 0);
        } else if (op < 439) {
            drive_mv = (uint32_t)test_rand_range(&rng, 0, 8600);
        } else if (op < 441) {
            drive_mv = 8000;
        }
        uint32_t dt = (uint32_t)test_rand_range(&rng, 1, 12);
        if (test_rand_range(&rng, 0, 2000) == 0) {
            dt = (uint32_t)test_rand_range(&rng, 100, 600); /* control task delayed */
        }
        tick_dt(dt);
        if (cp_batt_absent(&S.drive_batt)) {
            drive_was_absent = true;
            drive_present_since = now;
        } else if (drive_was_absent) {
            drive_was_absent = false;
            drive_present_since = now;
        }
        int p = OUT.esc_pulse_us;
        int off = p - 1500;
        int lim_span = 500 * cp_sup_throttle_limit(&S) / 1000;
        bool brake_pulse = rm == CP_REVERSE_DOUBLE_TAP && off < 0 && -off <= 150;
        INV(p >= 1000 && p <= 2000 && abs(off) <= 150, "pulse %d out of the ceiling", p);
        INV(abs(off) <= lim_span || brake_pulse, "pulse %d exceeds the limit span %d", p, lim_span);
        INV(!(hb_seen && now - last_hb > 250 && off != 0), "pulse %d with heartbeat %u ms old", p, now - last_hb);
        INV(!(cp_sup_faults(&S) && off != 0), "pulse %d in FAULT", p);
        INV(!((cp_sup_flags(&S) & (CP_FLAG_DRIVE_BATT_CUTOFF | CP_FLAG_LOGIC_BATT_CUTOFF)) && off != 0),
            "pulse %d in cutoff", p);
        INV(!((cp_sup_flags(&S) & CP_FLAG_STEER_CALIBRATING) && off != 0), "pulse %d while calibrating", p);
        INV(!(rm == CP_REVERSE_DISABLED && off < 0), "reverse pulse %d with reverse disabled", p);
        INV(!(off != 0 && (!motion_any || (int32_t)(now - motion_end) > 262)), "pulse %d %d ms after expiry", p,
            (int)(now - motion_end));
        INV(!(off != 0 && now - drive_present_since < 3000 && step > 1000), "pulse %d %u ms after pack back", p,
            now - drive_present_since);
        int sg = (off > 0) - (off < 0);
        if (sg == 0) {
            if (!in_neutral) {
                in_neutral = true;
                neutral_start = now;
            }
        } else {
            INV(!(rm == CP_REVERSE_DIRECT && last_sign != 0 && sg != last_sign && now - neutral_start < 250),
                "direction flip after %u ms neutral", now - neutral_start);
            in_neutral = false;
            last_sign = sg;
        }
    }
#undef INV
    CHECK_EQ(fails, 0);
}

static void test_review_property_invariants(void)
{
    fuzz_invariants(CP_REVERSE_DIRECT, 0xC0FFEEu);
    fuzz_invariants(CP_REVERSE_DOUBLE_TAP, 0xBEEF1u);
    fuzz_invariants(CP_REVERSE_DISABLED, 0x1234567u);
    fuzz_invariants(CP_REVERSE_DIRECT, 0x77777u);
}

static cp_reply_t hb_at(uint32_t rx_ms)
{
    uint8_t p[CP_LEN_HEARTBEAT] = {0};
    cp_frame_t f;
    memset(&f, 0, sizeof(f));
    f.type = CP_MSG_HEARTBEAT;
    f.seq = seq++;
    f.len = CP_LEN_HEARTBEAT;
    memcpy(f.payload, p, sizeof(p));
    return cp_sup_handle_frame_at(&S, &f, now, rx_ms);
}

/* Item 4: a heartbeat that waited in a queue during a control-task stall must not look fresh. */
static void test_review_stale_heartbeat_after_stall(void)
{
    const uint32_t starts[] = {1000u, 0xFFFFFFFFu - 4000u}; /* second one wraps during the test */
    for (unsigned k = 0; k < 2; k++) {
        setup(starts[k]);
        boot_ready();
        CHECK_ACK(service(CP_SVC_SET_THROTTLE_LIMIT, 300));
        CHECK_ACK(motion(1000, 0, 2000));
        for (int i = 0; i < 100; i++) {
            if (i % 20 == 0) {
                hb_at(now);
            }
            tick_dt(5);
        }
        CHECK(OUT.esc_pulse_us > 1500);
        uint32_t T = now; /* host dies; its last heartbeat (received at T) sits in the RX queue */
        now += 240;       /* control task stalled */
        hb_at(T);         /* processed late, stamped with its reception time */
        uint32_t neutral_at = 0;
        for (int i = 0; i < 100 && neutral_at == 0; i++) {
            tick_dt(5);
            if (OUT.esc_pulse_us == 1500) {
                neutral_at = now;
            }
        }
        CHECK(neutral_at != 0 && neutral_at - T <= 255);
        /* A heartbeat already older than the timeout never restores; an older one never rewinds. */
        hb_at(now - 300);
        tick_dt(5);
        CHECK((cp_sup_flags(&S) & CP_FLAG_HEARTBEAT_OK) == 0);
        hb_at(now);
        tick_dt(5);
        CHECK((cp_sup_flags(&S) & CP_FLAG_HEARTBEAT_OK) != 0);
        uint32_t fresh = now;
        hb_at(fresh - 100); /* out-of-order older frame: ignored */
        while (now - fresh <= 250) {
            tick_dt(1);
        }
        CHECK((cp_sup_flags(&S) & CP_FLAG_HEARTBEAT_OK) == 0);
        /* reception time "after" processing (task clock skew) is clamped to now */
        hb_at(now + 50);
        tick_dt(5);
        CHECK((cp_sup_flags(&S) & CP_FLAG_HEARTBEAT_OK) != 0);
    }
}

/* Item 3: flash window: hold only at rest, throttle inhibited, MOTION BUSY, no false stall. */
static void test_review_flash_window(void)
{
    setup(0);
    load_cal();
    boot_ready();
    CHECK_ACK(motion(800, 400, 1000));
    run(300, true);
    CHECK(OUT.esc_pulse_us > 1500);
    cp_sup_set_flash_request(&S, true);
    run(200, true); /* moving: request stays pending, nothing is interrupted */
    CHECK(!cp_sup_flash_hold(&S));
    CHECK(!cp_sup_flash_granted(&S));
    CHECK(OUT.esc_pulse_us > 1500);
    CHECK_ACK(motion(800, 400, 300)); /* still accepted while only requested */
    for (int i = 0; i < 400 && !cp_sup_flash_granted(&S); i++) {
        if (i % 20 == 0) {
            hb();
        }
        tick_dt(5);
    }
    CHECK(cp_sup_flash_granted(&S));
    CHECK_EQ(OUT.esc_pulse_us, 1500);
    CHECK_EQ(OUT.steer_drive_permille, 0);
    CHECK_NACK(motion(500, 0, 1000), CP_NACK_BUSY);
    CHECK_NACK(motion(0, 0, 1000), CP_NACK_BUSY);
    CHECK_NACK(service(CP_SVC_STEER_CALIBRATE, 0), CP_NACK_BUSY);
    CHECK_ACK(stop(0)); /* STOP is always ACKed */
    /* Push the wheels away during a long window: the loop is disabled, no drive, no stall. */
    P.pos = 2600.0f;
    for (int i = 0; i < 600; i++) { /* 3 s */
        if (i % 20 == 0) {
            hb();
        }
        tick_dt(5);
        CHECK_EQ(OUT.esc_pulse_us, 1500);
        CHECK_EQ(OUT.steer_drive_permille, 0);
        CHECK(cp_sup_flash_granted(&S));
    }
    CHECK_EQ(cp_sup_faults(&S), 0);
    cp_sup_set_flash_request(&S, false);
    CHECK(!cp_sup_flash_granted(&S));
    run(1000, true);
    CHECK_EQ(cp_sup_faults(&S), 0);
    CHECK_ACK(motion(500, 0, 300));
    run(200, true);
    CHECK(OUT.esc_pulse_us > 1500);
    /* A request during a calibration waits for its end and does not abort it. */
    CHECK_ACK(stop(0));
    run(50, true);
    drain_events();
    CHECK_ACK(service(CP_SVC_STEER_CALIBRATE, 0));
    cp_sup_set_flash_request(&S, true);
    for (int i = 0; i < 4000 && (cp_sup_flags(&S) & CP_FLAG_STEER_CALIBRATING); i++) {
        if (i % 20 == 0) {
            hb();
        }
        tick_dt(5);
        CHECK(!cp_sup_flash_granted(&S));
    }
    CHECK_EQ(count_events(CP_EVT_STEER_CALIB_DONE, NULL), 1);
    run(100, true);
    CHECK(cp_sup_flash_granted(&S));
}

/* Item 7: fixed 20 ms ESC grid (no 20/25 ms alternation), resync after a stall without a burst. */
static void test_review_period_grid(void)
{
    uint32_t rng = 0x6121Du;
    uint32_t t = 0xFFFFFFFFu - 10000u, next = t;
    uint32_t count = 0, last = 0, min_gap = 1000, max_gap = 0;
    for (int i = 0; i < 20000; i++) {
        t += (uint32_t)test_rand_range(&rng, 3, 7); /* 5 ms tick with jitter */
        if (cp_period_due(&next, t, 20, 40)) {
            if (count > 0) {
                uint32_t g = t - last;
                min_gap = g < min_gap ? g : min_gap;
                max_gap = g > max_gap ? g : max_gap;
            }
            last = t;
            count++;
        }
    }
    uint32_t span = 20000u * 5u;
    CHECK(count >= span / 20u - 50u && count <= span / 20u + 50u); /* long-term period 20 ms */
    CHECK(max_gap <= 27);
    t = 1000;
    next = t;
    int due = 0;
    for (int i = 0; i < 40; i++) {
        t += 5;
        due += cp_period_due(&next, t, 20, 40) ? 1 : 0;
    }
    CHECK_EQ(due, 11); /* t=1005 (initial boundary 1000), then every 4th 5 ms tick: 1020..1200 */
    t += 500; /* stall */
    CHECK(cp_period_due(&next, t, 20, 40));
    CHECK(!cp_period_due(&next, t + 5, 20, 40)); /* resynced: no burst of catch-up pulses */
    CHECK(cp_period_due(&next, t + 20, 20, 40));
}

int main(void)
{
    RUN(test_boot_and_arming);
    RUN(test_no_heartbeat_ever_is_estop);
    RUN(test_heartbeat_boundary_249_250_251);
    RUN(test_malformed_heartbeat_does_not_feed);
    RUN(test_heartbeat_loss_in_every_state);
    RUN(test_heartbeat_loss_aborts_calibration);
    RUN(test_motion_expiry);
    RUN(test_motion_replaced_resets_deadline);
    RUN(test_stop_is_immediate);
    RUN(test_nack_matrix_lengths_and_types);
    RUN(test_nack_matrix_motion);
    RUN(test_nack_matrix_service);
    RUN(test_faults_inhibit_and_clear);
    RUN(test_calibration_via_service);
    RUN(test_drive_pack_absent_disarms);
    RUN(test_telemetry_fields);
    RUN(test_event_queue_overflow_counts);
    RUN(test_property_random_frames);
    RUN(test_time_wrap_motion_and_loss);
    RUN(test_review_drive_dip_forces_rearm);
    RUN(test_review_property_invariants);
    RUN(test_review_stale_heartbeat_after_stall);
    RUN(test_review_flash_window);
    RUN(test_review_period_grid);
    return test_summary("test_supervisor");
}
