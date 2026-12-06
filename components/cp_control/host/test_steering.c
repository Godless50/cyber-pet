#include <stdlib.h>

#include "cp_steering.h"
#include "sim_plant.h"
#include "test_util.h"

typedef struct {
    cp_steering_t st;
    sim_plant_t plant;
    cp_evq_t evq;
    uint32_t now;
    int16_t drive;
    /* optional hook: called every tick before the plant step */
    void (*hook)(void);
} rig_t;

static rig_t R;

static void rig_init(float start, float lo, float hi, int polarity, bool right_is_high, uint32_t t0)
{
    cp_steering_config_t c;
    cp_steering_config_default(&c);
    c.right_is_adc_high = right_is_high;
    R.now = t0;
    cp_steering_init(&R.st, &c, R.now);
    sim_plant_init(&R.plant, start, lo, hi, polarity);
    cp_evq_init(&R.evq);
    R.drive = 0;
    R.hook = NULL;
}

static void rig_tick(bool enable)
{
    R.now += 5;
    uint16_t adc = sim_plant_adc(&R.plant);
    R.drive = cp_steering_update(&R.st, R.now, adc, enable, &R.evq);
    if (R.hook != NULL) {
        R.hook();
    }
    sim_plant_step(&R.plant, 0.005f, R.drive);
}

static void rig_run(uint32_t ms)
{
    for (uint32_t t = 0; t < ms; t += 5) {
        rig_tick(true);
    }
}

/* Runs until the calibration finishes (or the time budget ends). */
static void rig_calibrate(void)
{
    REQUIRE(cp_steering_start_calibration(&R.st, R.now));
    for (int i = 0; i < 6000 && cp_steering_is_calibrating(&R.st); i++) {
        rig_tick(true);
    }
}

/* Returns the last event with the given id (and pops the whole queue). */
static bool find_event(uint8_t id, int32_t *arg)
{
    cp_event_t e;
    bool found = false;
    while (cp_evq_pop(&R.evq, &e)) {
        if (e.event_id == id) {
            found = true;
            if (arg != NULL) {
                *arg = e.arg;
            }
        }
    }
    return found;
}

static float travel(void)
{
    cp_steer_cal_t cal;
    if (!cp_steering_get_calibration(&R.st, &cal)) {
        return 0.0f;
    }
    return (float)(cal.adc_hi - cal.adc_lo);
}

/* ---------------- calibration ---------------- */

static void check_cal_success(float lo, float hi, int polarity)
{
    int32_t arg = 0;
    CHECK(!cp_steering_is_calibrating(&R.st));
    CHECK(cp_steering_is_calibrated(&R.st));
    CHECK_EQ(cp_steering_last_cal_result(&R.st), CP_STEER_CAL_OK);
    CHECK_EQ(cp_steering_faults(&R.st), 0);
    CHECK(find_event(CP_EVT_STEER_CALIB_DONE, &arg));
    cp_steer_cal_t cal;
    REQUIRE(cp_steering_get_calibration(&R.st, &cal));
    CHECK(abs((int)cal.adc_lo - (int)lo) <= 12);
    CHECK(abs((int)cal.adc_hi - (int)hi) <= 12);
    CHECK_EQ(cal.polarity, polarity);
    CHECK_EQ(((uint32_t)arg >> 16), cal.adc_lo);
    CHECK_EQ(((uint32_t)arg & 0xFFFFu), cal.adc_hi);
    /* Wheels centred after calibration. */
    float centre = (lo + hi) / 2.0f;
    CHECK(fabsf_local(R.plant.pos - centre) <= 0.03f * (hi - lo));
    CHECK_EQ(cp_steering_drive(&R.st), 0);
    cp_steer_cal_t saved;
    CHECK(cp_steering_take_cal_save(&R.st, &saved));
    CHECK_EQ(saved.adc_lo, cal.adc_lo);
    CHECK(!cp_steering_take_cal_save(&R.st, &saved)); /* only once */
}

static void test_calibration_success_matrix(void)
{
    const float starts[] = {2000.0f, 800.0f, 3200.0f, 1100.0f};
    for (int pol = -1; pol <= 1; pol += 2) {
        for (int rih = 0; rih <= 1; rih++) {
            for (unsigned si = 0; si < sizeof(starts) / sizeof(starts[0]); si++) {
                rig_init(starts[si], 800.0f, 3200.0f, pol, rih != 0, 1000);
                rig_run(50);
                rig_calibrate();
                check_cal_success(800.0f, 3200.0f, pol);
            }
        }
    }
}

static void test_calibration_dead_direction_is_not_half_travel(void)
{
    /* Leg A gets stuck half way (jam released afterwards): the 3-leg sequence still finds both stops. */
    rig_init(2000.0f, 800.0f, 3200.0f, 1, true, 0);
    rig_run(50);
    REQUIRE(cp_steering_start_calibration(&R.st, R.now));
    for (int i = 0; i < 6000 && cp_steering_is_calibrating(&R.st); i++) {
        R.plant.jammed = R.st.cal_phase == CP_CAL_LEG_A && R.plant.pos > 2500.0f;
        rig_tick(true);
    }
    check_cal_success(800.0f, 3200.0f, 1);
}

static void expect_cal_failure(uint8_t code)
{
    int32_t arg = -1;
    CHECK(!cp_steering_is_calibrating(&R.st));
    CHECK(!cp_steering_is_calibrated(&R.st));
    CHECK_EQ(cp_steering_last_cal_result(&R.st), code);
    CHECK(find_event(CP_EVT_STEER_CALIB_FAILED, &arg));
    CHECK_EQ(arg, code);
    CHECK((cp_steering_faults(&R.st) & CP_FAULT_STEER_CALIB_FAILED) != 0);
    CHECK_EQ(cp_steering_pos(&R.st), CP_STEER_POS_UNKNOWN);
    for (int i = 0; i < 100; i++) {
        rig_tick(true);
        CHECK_EQ(R.drive, 0);
    }
    CHECK(!cp_steering_start_calibration(&R.st, R.now)); /* fault must be cleared first */
    cp_steering_clear_faults(&R.st, R.now);
    CHECK_EQ(cp_steering_faults(&R.st), 0);
}

static void test_calibration_timeout_pos(void)
{
    rig_init(2000.0f, 800.0f, 3200.0f, 1, true, 0);
    R.plant.no_stops = true;
    rig_calibrate();
    expect_cal_failure(CP_STEER_CAL_TIMEOUT_POS);
}

static void test_calibration_timeout_neg(void)
{
    rig_init(2000.0f, 800.0f, 3200.0f, 1, true, 0);
    R.plant.no_lo_stop = true;
    rig_calibrate();
    expect_cal_failure(CP_STEER_CAL_TIMEOUT_NEG);
}

static void test_calibration_no_movement(void)
{
    rig_init(2000.0f, 800.0f, 3200.0f, 1, true, 0);
    R.plant.motor_disconnected = true;
    rig_calibrate();
    expect_cal_failure(CP_STEER_CAL_NO_MOVEMENT);
    /* Too low calibration duty (below static friction) looks the same. */
    rig_init(2000.0f, 800.0f, 3200.0f, 1, true, 0);
    R.plant.friction_duty = 400.0f;
    rig_calibrate();
    expect_cal_failure(CP_STEER_CAL_NO_MOVEMENT);
}

static void test_calibration_span_too_small(void)
{
    rig_init(2000.0f, 1900.0f, 2150.0f, -1, true, 0);
    rig_calibrate();
    expect_cal_failure(CP_STEER_CAL_SPAN_TOO_SMALL);
}

static void test_calibration_adc_rail(void)
{
    rig_init(1500.0f, 0.0f, 3000.0f, 1, true, 0);
    rig_calibrate();
    expect_cal_failure(CP_STEER_CAL_ADC_RAIL);
    rig_init(1500.0f, 1000.0f, 4095.0f, 1, true, 0);
    rig_calibrate();
    expect_cal_failure(CP_STEER_CAL_ADC_RAIL);
    rig_init(1500.0f, 1000.0f, 3000.0f, 1, true, 0);
    R.plant.wire_broken = true;
    R.plant.broken_value = 4095;
    rig_calibrate();
    expect_cal_failure(CP_STEER_CAL_ADC_RAIL);
}

static void test_calibration_inconsistent(void)
{
    /* Direction reverses between legs (intermittent wiring): leg A moved the wrong way. */
    rig_init(2000.0f, 800.0f, 3200.0f, -1, true, 0);
    REQUIRE(cp_steering_start_calibration(&R.st, R.now));
    for (int i = 0; i < 6000 && cp_steering_is_calibrating(&R.st); i++) {
        if (R.st.cal_phase == CP_CAL_LEG_A) {
            R.plant.jammed = R.plant.pos < 1500.0f;
        } else if (R.st.cal_phase == CP_CAL_PAUSE_1) {
            R.plant.jammed = false;
            R.plant.polarity = 1;
        }
        rig_tick(true);
    }
    expect_cal_failure(CP_STEER_CAL_INCONSISTENT);
}

static void test_calibration_center_timeout(void)
{
    rig_init(2000.0f, 800.0f, 3200.0f, 1, true, 0);
    REQUIRE(cp_steering_start_calibration(&R.st, R.now));
    for (int i = 0; i < 6000 && cp_steering_is_calibrating(&R.st); i++) {
        R.plant.jammed = R.st.cal_phase == CP_CAL_CENTER;
        rig_tick(true);
    }
    expect_cal_failure(CP_STEER_CAL_CENTER_TIMEOUT);
}

static void test_calibration_abort_restores_previous(void)
{
    rig_init(2000.0f, 800.0f, 3200.0f, 1, true, 0);
    rig_calibrate();
    check_cal_success(800.0f, 3200.0f, 1);
    cp_steer_cal_t before;
    REQUIRE(cp_steering_get_calibration(&R.st, &before));
    REQUIRE(cp_steering_start_calibration(&R.st, R.now));
    CHECK(cp_steering_is_calibrating(&R.st));
    CHECK(!cp_steering_start_calibration(&R.st, R.now)); /* already running */
    CHECK_EQ(cp_steering_pos(&R.st), CP_STEER_POS_UNKNOWN);
    rig_run(700);
    cp_steering_abort_calibration(&R.st, R.now, &R.evq);
    int32_t arg = -1;
    CHECK(find_event(CP_EVT_STEER_CALIB_FAILED, &arg));
    CHECK_EQ(arg, CP_STEER_CAL_ABORTED);
    CHECK_EQ(cp_steering_faults(&R.st), 0); /* an abort is not a fault */
    cp_steer_cal_t after;
    REQUIRE(cp_steering_get_calibration(&R.st, &after));
    CHECK_EQ(after.adc_lo, before.adc_lo);
    CHECK_EQ(after.adc_hi, before.adc_hi);
    CHECK(!cp_steering_take_cal_save(&R.st, &after));
    /* Abort without previous calibration -> uncalibrated. */
    rig_init(2000.0f, 800.0f, 3200.0f, 1, true, 0);
    REQUIRE(cp_steering_start_calibration(&R.st, R.now));
    rig_run(300);
    cp_steering_abort_calibration(&R.st, R.now, &R.evq);
    CHECK(!cp_steering_is_calibrated(&R.st));
    rig_run(100);
    CHECK_EQ(R.drive, 0);
}

/* ---------------- closed loop ---------------- */

static void load_cal(float lo, float hi, int polarity)
{
    cp_steer_cal_t cal = {(uint16_t)lo, (uint16_t)hi, (int8_t)polarity};
    REQUIRE(cp_steering_set_calibration(&R.st, &cal));
}

static void test_convergence_no_oscillation(void)
{
    const int16_t targets[] = {0, 500, -500, 1000, -1000, 250, -730, 30, -20, 0, 999, 600};
    for (int pol = -1; pol <= 1; pol += 2) {
        for (int rih = 0; rih <= 1; rih++) {
            rig_init(1700.0f, 800.0f, 3200.0f, pol, rih != 0, 0xFFFFFFFFu - 4000u);
            load_cal(800.0f, 3200.0f, pol);
            rig_run(20);
            for (unsigned k = 0; k < sizeof(targets) / sizeof(targets[0]); k++) {
                cp_steering_set_target(&R.st, targets[k]);
                int sign_changes = 0;
                int last_sign = 0;
                float want_adc = cp_steering_pos_to_adc(&R.st, (float)targets[k]);
                bool reached = false;
                for (int t = 0; t < 300; t++) { /* 1500 ms (full travel takes ~1 s at the duty limit) */
                    rig_tick(true);
                    if (!reached && fabsf_local(R.plant.pos - want_adc) <= 0.03f * travel()) {
                        reached = true; /* from here on: count drive sign reversals (oscillation) */
                    }
                    if (reached) {
                        int sg = (R.drive > 0) - (R.drive < 0);
                        if (sg != 0 && last_sign != 0 && sg != last_sign) {
                            sign_changes++;
                        }
                        if (sg != 0) {
                            last_sign = sg;
                        }
                    }
                }
                float want = cp_steering_pos_to_adc(&R.st, (float)targets[k]);
                float err = fabsf_local(R.plant.pos - want);
                if (err > 0.03f * travel() || sign_changes > 1 || R.drive != 0) {
                    fprintf(stderr, "pol %d rih %d target %d err %.1f sc %d drive %d faults %u pos %d\n", pol, rih,
                            targets[k], (double)err, sign_changes, R.drive, cp_steering_faults(&R.st),
                            cp_steering_pos(&R.st));
                }
                CHECK(err <= 0.03f * travel());
                CHECK(sign_changes <= 1);
                CHECK_EQ(R.drive, 0);            /* settled: no hum */
                CHECK(cp_steering_is_settled(&R.st));
                int16_t pos = cp_steering_pos(&R.st);
                CHECK(abs(pos - targets[k]) <= 60); /* 3 % of the 2000 permille travel */
                if (g_failures > 10) {
                    return;
                }
            }
        }
    }
}

static void test_direction_mapping(void)
{
    /* right_is_adc_high: +target means higher ADC; otherwise lower. */
    rig_init(2000.0f, 800.0f, 3200.0f, -1, true, 0);
    load_cal(800.0f, 3200.0f, -1);
    cp_steering_set_target(&R.st, 800);
    rig_run(1000);
    CHECK(R.plant.pos > 2700.0f);
    rig_init(2000.0f, 800.0f, 3200.0f, -1, false, 0);
    load_cal(800.0f, 3200.0f, -1);
    cp_steering_set_target(&R.st, 800);
    rig_run(1000);
    CHECK(R.plant.pos < 1300.0f);
    CHECK(cp_steering_pos(&R.st) > 700);
}

static void test_soft_limits_respected(void)
{
    rig_init(2000.0f, 800.0f, 3200.0f, 1, true, 0);
    load_cal(800.0f, 3200.0f, 1);
    cp_steering_set_target(&R.st, 3000); /* clamped to 1000 = soft limit */
    CHECK_EQ(cp_steering_target(&R.st), 1000);
    rig_run(1500);
    float soft_hi = 3200.0f - 0.05f * 2400.0f;
    CHECK(R.plant.pos <= soft_hi + 0.03f * 2400.0f);
    CHECK(R.plant.pos < 3200.0f - 20.0f); /* never driven into the end stop */
    /* Pushed beyond the soft limit from outside: the loop pulls it back but never pushes outward. */
    R.plant.pos = 3190.0f;
    for (int i = 0; i < 100; i++) {
        rig_tick(true);
        if (cp_steering_pos(&R.st) > 1000) {
            CHECK(R.drive <= 0);
        }
    }
}

static void test_stall_fault(void)
{
    rig_init(2000.0f, 800.0f, 3200.0f, 1, true, 0);
    load_cal(800.0f, 3200.0f, 1);
    rig_run(200);
    R.plant.jammed = true;
    cp_steering_set_target(&R.st, 900);
    uint32_t t0 = R.now;
    uint32_t tripped = 0;
    for (int i = 0; i < 400; i++) {
        rig_tick(true);
        if (tripped == 0 && (cp_steering_faults(&R.st) & CP_FAULT_STEER_STALL)) {
            tripped = R.now;
            CHECK_EQ(R.drive, 0); /* cut on the same tick */
        }
        if (tripped != 0) {
            CHECK_EQ(R.drive, 0);
        }
    }
    CHECK(tripped != 0);
    CHECK(tripped - t0 >= 500 && tripped - t0 <= 520);
    int32_t arg = 0;
    CHECK(find_event(CP_EVT_STEER_STALL, &arg));
    CHECK(abs(arg - 2000) < 20);
    /* Clearing holds the current position: no sudden move. */
    R.plant.jammed = false;
    cp_steering_clear_faults(&R.st, R.now);
    CHECK_EQ(cp_steering_faults(&R.st), 0);
    rig_run(300);
    CHECK(fabsf_local(R.plant.pos - 2000.0f) < 0.03f * 2400.0f);
    cp_steering_set_target(&R.st, 900);
    rig_run(1000);
    CHECK(abs(cp_steering_pos(&R.st) - 900) <= 60);
    /* Small drive (below stall duty) on a jammed shaft never latches a stall. */
    R.plant.jammed = true;
    cp_steering_set_target(&R.st, 900 + 30);
    rig_run(2000);
    CHECK_EQ(cp_steering_faults(&R.st), 0);
    CHECK_EQ(R.drive, 0); /* gave up within the give-up band: no hum */
}

static void test_broken_wire_fault(void)
{
    const uint16_t values[] = {0, 4095, 500, 3500};
    for (unsigned k = 0; k < 4; k++) {
        rig_init(2000.0f, 800.0f, 3200.0f, 1, true, 0);
        load_cal(800.0f, 3200.0f, 1);
        cp_steering_set_target(&R.st, 500);
        rig_run(100);
        R.plant.wire_broken = true;
        R.plant.broken_value = values[k];
        uint32_t t0 = R.now;
        uint32_t tripped = 0;
        for (int i = 0; i < 100; i++) {
            rig_tick(true);
            if (tripped == 0 && (cp_steering_faults(&R.st) & CP_FAULT_STEER_ADC_RANGE)) {
                tripped = R.now;
            }
            if (tripped != 0) {
                CHECK_EQ(R.drive, 0);
            }
        }
        CHECK(tripped != 0);
        CHECK(tripped - t0 <= 120);
    }
    /* A short glitch (< persistence) does not trip. */
    rig_init(2000.0f, 800.0f, 3200.0f, 1, true, 0);
    load_cal(800.0f, 3200.0f, 1);
    rig_run(100);
    R.plant.wire_broken = true;
    R.plant.broken_value = 0;
    rig_tick(true);
    R.plant.wire_broken = false;
    rig_run(500);
    CHECK_EQ(cp_steering_faults(&R.st), 0);
}

static void test_uncalibrated_never_drives(void)
{
    rig_init(2000.0f, 800.0f, 3200.0f, 1, true, 0);
    cp_steering_set_target(&R.st, 800);
    CHECK_EQ(cp_steering_target(&R.st), 0);
    for (int i = 0; i < 400; i++) {
        rig_tick(true);
        CHECK_EQ(R.drive, 0);
    }
    CHECK_EQ(cp_steering_pos(&R.st), CP_STEER_POS_UNKNOWN);
    CHECK(fabsf_local(R.plant.pos - 2000.0f) < 1.0f);
    /* drive_enable=false also keeps it off even when calibrated */
    load_cal(800.0f, 3200.0f, 1);
    cp_steering_set_target(&R.st, 800);
    for (int i = 0; i < 100; i++) {
        rig_tick(false);
        CHECK_EQ(R.drive, 0);
    }
}

static void test_set_calibration_validation(void)
{
    rig_init(2000.0f, 800.0f, 3200.0f, 1, true, 0);
    cp_steer_cal_t bad[] = {
        {3000, 1000, 1},  /* order */
        {1000, 1200, 1},  /* span < 300 */
        {1000, 3000, 0},  /* polarity */
        {1000, 3000, 2},
        {10, 3000, 1},    /* below rail */
        {1000, 4090, -1}, /* above rail */
    };
    for (unsigned k = 0; k < sizeof(bad) / sizeof(bad[0]); k++) {
        CHECK(!cp_steering_set_calibration(&R.st, &bad[k]));
        CHECK(!cp_steering_is_calibrated(&R.st));
    }
    CHECK(!cp_steering_set_calibration(&R.st, NULL));
    cp_steer_cal_t good = {1000, 3000, -1};
    CHECK(cp_steering_set_calibration(&R.st, &good));
    cp_steer_cal_t out;
    CHECK(cp_steering_get_calibration(&R.st, &out));
    CHECK_EQ(out.polarity, -1);
    CHECK(!cp_steering_take_cal_save(&R.st, &out)); /* loaded, not measured: nothing to save */
}

static void test_calibration_across_time_wrap(void)
{
    rig_init(2000.0f, 800.0f, 3200.0f, 1, true, 0xFFFFFFFFu - 2000u);
    rig_calibrate();
    check_cal_success(800.0f, 3200.0f, 1);
    CHECK(R.now < 100000u); /* really wrapped */
}

/* ---------------- review regressions ---------------- */

/* Tracks, from the TRUE plant position, how long the motor has been driven without net progress
 * towards the commanded target (progress = |error| improved by >= 30 counts below its best). */
typedef struct {
    float best;
    uint32_t driven_ms;
    uint32_t worst_ms;
    int16_t target;
} truth_t;

static void truth_reset(truth_t *t)
{
    t->best = 1e9f;
    t->driven_ms = 0;
    t->target = 32767;
}

static void truth_step(truth_t *t, int16_t drive)
{
    float want = cp_steering_pos_to_adc(&R.st, (float)cp_steering_target(&R.st));
    float e = fabsf_local(R.plant.pos - want);
    if (cp_steering_target(&R.st) != t->target) {
        t->target = cp_steering_target(&R.st);
        t->best = e;
        t->driven_ms = 0;
    }
    if (e <= t->best - 30.0f) {
        t->best = e;
        t->driven_ms = 0;
    }
    if (drive != 0) {
        t->driven_ms += 5;
        if (t->driven_ms > t->worst_ms) {
            t->worst_ms = t->driven_ms;
        }
    }
}

/* Item 1: errors between the give-up band and stall_duty/kp used to drive a jammed motor forever. */
static void test_review_stall_no_dead_band(void)
{
    const struct {
        int16_t target;
        bool jam;
        float friction;
    } cases[] = {{60, true, 80}, {80, true, 80}, {80, false, 260}, {45, true, 80}, {200, false, 400}};
    for (unsigned k = 0; k < sizeof(cases) / sizeof(cases[0]); k++) {
        rig_init(2000.0f, 800.0f, 3200.0f, 1, true, 1000);
        load_cal(800.0f, 3200.0f, 1);
        rig_run(500);
        R.plant.jammed = cases[k].jam;
        R.plant.friction_duty = cases[k].friction;
        cp_steering_set_target(&R.st, cases[k].target);
        truth_t tr;
        truth_reset(&tr);
        tr.worst_ms = 0;
        uint32_t driven_total = 0;
        for (int i = 0; i < 60000 / 5; i++) {
            rig_tick(true);
            truth_step(&tr, R.drive);
            if (R.drive != 0) {
                driven_total += 5;
            }
        }
        if (tr.worst_ms > 2000) {
            fprintf(stderr, "case %u: driven %u ms without progress (total %u ms), faults 0x%x\n", k, tr.worst_ms,
                    driven_total, cp_steering_faults(&R.st));
        }
        CHECK(tr.worst_ms <= 2000);
        CHECK(driven_total <= 3500);
    }
}

/* Item 1 property: random targets, jams, friction and noise: never driven long without progress. */
static void test_review_property_no_drive_without_progress(void)
{
    uint32_t rng = 0x5EED5u;
    for (int run = 0; run < 60; run++) {
        int pol = test_rand_range(&rng, 0, 1) ? 1 : -1;
        rig_init((float)test_rand_range(&rng, 900, 3100), 800.0f, 3200.0f, pol, test_rand_range(&rng, 0, 1) != 0,
                 test_rand(&rng));
        sim_plant_set_noise(&R.plant, (float)test_rand_range(&rng, 0, 32), test_rand(&rng) | 1u);
        R.plant.friction_duty = (float)test_rand_range(&rng, 40, 450);
        load_cal(800.0f, 3200.0f, pol);
        truth_t tr;
        truth_reset(&tr);
        tr.worst_ms = 0;
        for (int step = 0; step < 4000; step++) { /* 20 s */
            int op = test_rand_range(&rng, 0, 999);
            if (op < 6) {
                cp_steering_set_target(&R.st, (int16_t)test_rand_range(&rng, -1000, 1000));
            } else if (op < 8) {
                R.plant.jammed = !R.plant.jammed;
            } else if (op < 9 && cp_steering_faults(&R.st) != 0u) {
                cp_steering_clear_faults(&R.st, R.now);
            }
            rig_tick(true);
            truth_step(&tr, R.drive);
        }
        if (tr.worst_ms > 3600) {
            fprintf(stderr, "run %d: driven %u ms without progress\n", run, tr.worst_ms);
        }
        CHECK(tr.worst_ms <= 3600);
        if (g_failures > 10) {
            return;
        }
    }
}

/* Item 2: stall detection under ADC noise. */
static void test_review_stall_trips_under_noise(void)
{
    const float noise[] = {2.0f, 16.0f, 32.0f};
    for (unsigned k = 0; k < 3; k++) {
        rig_init(2000.0f, 800.0f, 3200.0f, 1, true, 1000);
        sim_plant_set_noise(&R.plant, noise[k], 0xABCDu + k);
        load_cal(800.0f, 3200.0f, 1);
        rig_run(500);
        R.plant.jammed = true;
        cp_steering_set_target(&R.st, 900);
        uint32_t t0 = R.now, trip = 0;
        for (int i = 0; i < 20000 / 5 && trip == 0; i++) {
            rig_tick(true);
            if (cp_steering_faults(&R.st) & CP_FAULT_STEER_STALL) {
                trip = R.now - t0;
            }
        }
        if (trip == 0 || trip > 1000) {
            fprintf(stderr, "noise +-%.0f: stall after %u ms (0 = never)\n", (double)noise[k], trip);
        }
        CHECK(trip != 0 && trip <= 1000);
    }
}

/* Item 2: calibration under ADC noise succeeds, pressing an end stop only briefly. */
static void test_review_calibration_under_noise(void)
{
    const float noise[] = {2.0f, 16.0f, 32.0f};
    for (unsigned k = 0; k < 3; k++) {
        for (int pol = -1; pol <= 1; pol += 2) {
            rig_init(2000.0f, 800.0f, 3200.0f, pol, true, 1000);
            sim_plant_set_noise(&R.plant, noise[k], 0x1234u + k);
            REQUIRE(cp_steering_start_calibration(&R.st, R.now));
            uint32_t at_stop = 0;
            for (int i = 0; i < 6000 && cp_steering_is_calibrating(&R.st); i++) {
                rig_tick(true);
                if (R.drive != 0 && (R.plant.pos >= R.plant.hi_stop || R.plant.pos <= R.plant.lo_stop)) {
                    at_stop += 5;
                }
            }
            if (!cp_steering_is_calibrated(&R.st) || at_stop > 1500) {
                fprintf(stderr, "noise +-%.0f pol %d: result %u, at end stop %u ms\n", (double)noise[k], pol,
                        cp_steering_last_cal_result(&R.st), at_stop);
            }
            CHECK(cp_steering_is_calibrated(&R.st));
            CHECK(at_stop <= 1500); /* three legs, each pressing <= 500 ms */
            cp_steer_cal_t cal;
            if (cp_steering_get_calibration(&R.st, &cal)) {
                CHECK(abs((int)cal.adc_lo - 800) <= 40 && abs((int)cal.adc_hi - 3200) <= 40);
                CHECK_EQ(cal.polarity, pol);
            }
        }
    }
}

/* Item 10: a failed re-calibration keeps the previous good calibration (fault + event still latched). */
static void test_review_failed_recal_keeps_previous(void)
{
    rig_init(2000.0f, 800.0f, 3200.0f, 1, true, 0);
    rig_calibrate();
    check_cal_success(800.0f, 3200.0f, 1);
    cp_steer_cal_t before;
    REQUIRE(cp_steering_get_calibration(&R.st, &before));
    R.plant.motor_disconnected = true;
    rig_calibrate();
    int32_t arg = -1;
    CHECK(find_event(CP_EVT_STEER_CALIB_FAILED, &arg));
    CHECK_EQ(arg, CP_STEER_CAL_NO_MOVEMENT);
    CHECK((cp_steering_faults(&R.st) & CP_FAULT_STEER_CALIB_FAILED) != 0);
    CHECK(cp_steering_is_calibrated(&R.st));
    cp_steer_cal_t after;
    CHECK(cp_steering_get_calibration(&R.st, &after));
    CHECK_EQ(after.adc_lo, before.adc_lo);
    CHECK_EQ(after.adc_hi, before.adc_hi);
    CHECK_EQ(after.polarity, before.polarity);
    CHECK(!cp_steering_take_cal_save(&R.st, &after));
    rig_run(200);
    CHECK_EQ(R.drive, 0); /* the fault still blocks the drive */
}

int main(void)
{
    RUN(test_calibration_success_matrix);
    RUN(test_calibration_dead_direction_is_not_half_travel);
    RUN(test_calibration_timeout_pos);
    RUN(test_calibration_timeout_neg);
    RUN(test_calibration_no_movement);
    RUN(test_calibration_span_too_small);
    RUN(test_calibration_adc_rail);
    RUN(test_calibration_inconsistent);
    RUN(test_calibration_center_timeout);
    RUN(test_calibration_abort_restores_previous);
    RUN(test_convergence_no_oscillation);
    RUN(test_direction_mapping);
    RUN(test_soft_limits_respected);
    RUN(test_stall_fault);
    RUN(test_broken_wire_fault);
    RUN(test_uncalibrated_never_drives);
    RUN(test_set_calibration_validation);
    RUN(test_calibration_across_time_wrap);
    RUN(test_review_stall_no_dead_band);
    RUN(test_review_property_no_drive_without_progress);
    RUN(test_review_stall_trips_under_noise);
    RUN(test_review_calibration_under_noise);
    RUN(test_review_failed_recal_keeps_previous);
    return test_summary("test_steering");
}
