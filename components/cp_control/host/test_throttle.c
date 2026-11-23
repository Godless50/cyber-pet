#include <stdlib.h>

#include "cp_throttle.h"
#include "test_util.h"

static cp_throttle_t th;
static uint32_t now;

static void setup(const cp_throttle_config_t *cfg, uint32_t t0)
{
    cp_throttle_config_t c;
    if (cfg == NULL) {
        cp_throttle_config_default(&c);
        cfg = &c;
    }
    now = t0;
    cp_throttle_init(&th, cfg, now);
}

/* Advances in 5 ms ticks for ms milliseconds, returns the last pulse. */
static uint16_t run_ms(uint32_t ms, bool inhibit)
{
    uint16_t p = cp_throttle_pulse(&th);
    for (uint32_t t = 0; t < ms; t += 5) {
        now += 5;
        p = cp_throttle_update(&th, now, inhibit);
    }
    return p;
}

static void arm(void)
{
    cp_throttle_update(&th, now, false);
    run_ms(3000, false);
}

static void test_arming_holds_neutral(void)
{
    setup(NULL, 1000);
    CHECK(!cp_throttle_is_armed(&th));
    CHECK(cp_throttle_is_arming(&th));
    cp_throttle_set_target(&th, 1000);
    CHECK_EQ(cp_throttle_target(&th), 0);
    for (uint32_t t = 0; t < 2999; t++) {
        now++;
        cp_throttle_set_target(&th, 1000);
        CHECK_EQ(cp_throttle_update(&th, now, false), 1500);
    }
    CHECK(!cp_throttle_is_armed(&th));
    now++; /* exactly 3000 ms after init */
    CHECK_EQ(cp_throttle_update(&th, now, false), 1500);
    CHECK(cp_throttle_is_armed(&th));
    cp_throttle_set_target(&th, 1000);
    CHECK(run_ms(50, false) > 1500);
}

static void test_arming_minimum_enforced(void)
{
    cp_throttle_config_t c;
    cp_throttle_config_default(&c);
    c.arming_ms = 100; /* below the spec minimum: raised to 3000 */
    setup(&c, 0);
    run_ms(2995, false);
    CHECK(!cp_throttle_is_armed(&th));
    run_ms(5, false);
    CHECK(cp_throttle_is_armed(&th));
}

static void test_ramp_rates(void)
{
    setup(NULL, 0);
    arm();
    cp_throttle_set_target(&th, 1000);
    run_ms(500, false);
    CHECK_EQ(cp_throttle_applied(&th), 500);
    run_ms(500, false);
    CHECK_EQ(cp_throttle_applied(&th), 1000);
    CHECK_EQ(cp_throttle_pulse(&th), 1600); /* limit 200 -> 100 us */
    run_ms(100, false);
    CHECK_EQ(cp_throttle_pulse(&th), 1600);
    cp_throttle_set_target(&th, 0);
    run_ms(125, false);
    CHECK_EQ(cp_throttle_applied(&th), 500); /* decel 4000/s */
    run_ms(125, false);
    CHECK_EQ(cp_throttle_applied(&th), 0);
    CHECK_EQ(cp_throttle_pulse(&th), 1500);
    CHECK(cp_throttle_is_neutral(&th));
}

static void test_stop_and_inhibit_immediate(void)
{
    setup(NULL, 0);
    arm();
    cp_throttle_set_target(&th, 800);
    run_ms(1000, false);
    CHECK(cp_throttle_pulse(&th) > 1500);
    cp_throttle_stop(&th, now);
    CHECK_EQ(cp_throttle_pulse(&th), 1500);
    now += 5;
    CHECK_EQ(cp_throttle_update(&th, now, false), 1500);
    CHECK_EQ(cp_throttle_target(&th), 0);

    cp_throttle_set_target(&th, 800);
    run_ms(1000, false);
    CHECK(cp_throttle_pulse(&th) > 1500);
    now += 5;
    CHECK_EQ(cp_throttle_update(&th, now, true), 1500); /* inhibit: no ramp */
    CHECK_EQ(cp_throttle_applied(&th), 0);
    now += 5;
    CHECK_EQ(cp_throttle_update(&th, now, false), 1500); /* target was cleared */
}

static void test_limit_ceiling_and_rescale(void)
{
    setup(NULL, 0);
    arm();
    CHECK_EQ(cp_throttle_get_limit(&th), 200);
    CHECK_EQ(cp_throttle_set_limit(&th, 1000), 300);
    CHECK_EQ(cp_throttle_set_limit(&th, 200), 200);
    cp_throttle_set_target(&th, 1000);
    run_ms(1200, false);
    CHECK_EQ(cp_throttle_pulse(&th), 1600);
    /* Raise the limit while moving: no jump in the pulse, then the ramp continues. */
    cp_throttle_set_limit(&th, 300);
    now += 1;
    uint16_t p = cp_throttle_update(&th, now, false);
    CHECK(p >= 1599 && p <= 1601);
    run_ms(1000, false);
    CHECK_EQ(cp_throttle_pulse(&th), 1650);
    /* Lower the limit: output drops at once (safer direction). */
    cp_throttle_set_limit(&th, 100);
    now += 5;
    CHECK_EQ(cp_throttle_update(&th, now, false), 1550);
    cp_throttle_set_limit(&th, 0);
    now += 5;
    CHECK_EQ(cp_throttle_update(&th, now, false), 1500);
}

static void test_deadband_jump(void)
{
    cp_throttle_config_t c;
    cp_throttle_config_default(&c);
    c.deadband_us = 30;
    setup(&c, 0);
    arm();
    cp_throttle_set_target(&th, 10);
    now += 5;
    uint16_t p = cp_throttle_update(&th, now, false);
    CHECK(p >= 1530 && p <= 1531); /* first step (5 permille) already jumps over the deadband */
    run_ms(10, false);
    p = cp_throttle_pulse(&th);
    CHECK(p >= 1530 && p <= 1532);
    cp_throttle_set_target(&th, 1000);
    run_ms(1500, false);
    CHECK_EQ(cp_throttle_pulse(&th), 1600); /* deadband does not raise the maximum */
    c.deadband_us = 200; /* deadband larger than the limit span: clamped to the limit */
    setup(&c, 0);
    arm();
    cp_throttle_set_target(&th, 1);
    run_ms(20, false);
    CHECK_EQ(cp_throttle_pulse(&th), 1600);
}

static void test_reverse_direct_dwell(void)
{
    setup(NULL, 0);
    arm();
    cp_throttle_set_target(&th, 1000);
    run_ms(1500, false);
    cp_throttle_set_target(&th, -1000);
    uint32_t zero_at = 0, first_neg_at = 0;
    for (int i = 0; i < 400; i++) {
        now += 5;
        uint16_t p = cp_throttle_update(&th, now, false);
        CHECK(p >= 1400 && p <= 1600);
        if (p == 1500 && zero_at == 0) {
            zero_at = now;
        }
        if (p < 1500 && first_neg_at == 0) {
            first_neg_at = now;
            CHECK(zero_at != 0);
        }
    }
    CHECK(zero_at != 0 && first_neg_at != 0);
    CHECK(first_neg_at - zero_at >= 250);
    CHECK(first_neg_at - zero_at <= 260);
    CHECK_EQ(cp_throttle_pulse(&th), 1400);
    /* Same direction after a neutral: no dwell needed. */
    cp_throttle_set_target(&th, 0);
    run_ms(300, false);
    cp_throttle_set_target(&th, -500);
    CHECK(run_ms(50, false) < 1500);
}

static void test_reverse_double_tap(void)
{
    cp_throttle_config_t c;
    cp_throttle_config_default(&c);
    c.reverse_mode = CP_REVERSE_DOUBLE_TAP;
    setup(&c, 0);
    arm();
    /* From standstill after boot: brake pulse, neutral, reverse. */
    cp_throttle_set_target(&th, -500);
    uint16_t trace[100];
    for (int i = 0; i < 100; i++) {
        now += 5;
        trace[i] = cp_throttle_update(&th, now, false);
    }
    /* brake: -300 permille of limit 200 -> -30 us for 150 ms (30 ticks) */
    for (int i = 0; i < 30; i++) {
        CHECK_EQ(trace[i], 1470);
    }
    for (int i = 30; i < 60; i++) {
        CHECK_EQ(trace[i], 1500); /* 150 ms neutral */
    }
    for (int i = 61; i < 100; i++) {
        CHECK(trace[i] <= trace[i - 1]); /* reverse ramp starts right after the neutral phase */
    }
    CHECK(trace[99] < 1500);
    CHECK_EQ(run_ms(1000, false), 1450); /* -500 of 100 us */

    /* Reverse -> neutral -> reverse: ESC stays in reverse mode, no new tap. */
    cp_throttle_set_target(&th, 0);
    run_ms(200, false);
    cp_throttle_set_target(&th, -500);
    for (int i = 0; i < 20; i++) {
        now += 5;
        uint16_t p = cp_throttle_update(&th, now, false);
        CHECK(p <= 1500 && p >= 1488); /* ramping reverse at once, not a brake pulse */
    }
    CHECK(cp_throttle_pulse(&th) < 1500);

    /* Forward, then reverse again: decel, brake, neutral >= dwell, reverse. */
    cp_throttle_set_target(&th, 0);
    run_ms(300, false);
    cp_throttle_set_target(&th, 1000);
    run_ms(1500, false);
    CHECK_EQ(cp_throttle_pulse(&th), 1600);
    cp_throttle_set_target(&th, -1000);
    int phase = 0; /* 0 decel, 1 brake, 2 neutral, 3 reverse */
    uint32_t brake_start = 0, neutral_start = 0, rev_start = 0;
    for (int i = 0; i < 500; i++) {
        now += 5;
        uint16_t p = cp_throttle_update(&th, now, false);
        if (phase == 0 && p == 1470) {
            phase = 1;
            brake_start = now;
        } else if (phase == 1 && p == 1500) {
            phase = 2;
            neutral_start = now;
        } else if (phase == 2 && p < 1500) {
            phase = 3;
            rev_start = now;
        }
        if (phase == 1) {
            CHECK_EQ(p, 1470);
        }
        if (phase == 2) {
            CHECK_EQ(p, 1500);
        }
    }
    CHECK_EQ(phase, 3);
    CHECK(neutral_start - brake_start >= 150);
    CHECK(rev_start - neutral_start >= 250); /* max(dt_neutral 150, dwell 250) */
    CHECK_EQ(cp_throttle_pulse(&th), 1400);

    /* Cancel a reverse during the brake pulse: back to neutral at once. */
    cp_throttle_set_target(&th, 1000);
    run_ms(2000, false);
    cp_throttle_set_target(&th, -1000);
    for (int i = 0; i < 200 && cp_throttle_pulse(&th) != 1470; i++) {
        now += 5;
        cp_throttle_update(&th, now, false);
    }
    CHECK_EQ(cp_throttle_pulse(&th), 1470);
    CHECK(!cp_throttle_is_neutral(&th));
    cp_throttle_set_target(&th, 0);
    now += 5;
    CHECK_EQ(cp_throttle_update(&th, now, false), 1500);
    CHECK(cp_throttle_is_neutral(&th));
}

static void test_reverse_disabled(void)
{
    cp_throttle_config_t c;
    cp_throttle_config_default(&c);
    c.reverse_mode = CP_REVERSE_DISABLED;
    setup(&c, 0);
    arm();
    cp_throttle_set_target(&th, -1000);
    CHECK_EQ(cp_throttle_target(&th), 0);
    CHECK_EQ(run_ms(1000, false), 1500);
    cp_throttle_set_target(&th, 500);
    CHECK(run_ms(1000, false) == 1550);
}

static void test_disarm_rearm(void)
{
    setup(NULL, 0);
    arm();
    cp_throttle_set_target(&th, 1000);
    run_ms(500, false);
    cp_throttle_disarm(&th, now);
    CHECK(!cp_throttle_is_armed(&th));
    CHECK(!cp_throttle_is_arming(&th));
    CHECK_EQ(run_ms(10000, false), 1500);
    CHECK(!cp_throttle_is_armed(&th)); /* stays disarmed until arming is restarted */
    cp_throttle_start_arming(&th, now);
    cp_throttle_set_target(&th, 1000);
    CHECK_EQ(run_ms(2995, false), 1500);
    CHECK(!cp_throttle_is_armed(&th));
    run_ms(5, false);
    CHECK(cp_throttle_is_armed(&th));
}

static void test_time_wrap(void)
{
    setup(NULL, 0xFFFFFFFFu - 1000u);
    cp_throttle_update(&th, now, false);
    run_ms(2995, false); /* crosses 2^32 */
    CHECK(!cp_throttle_is_armed(&th));
    run_ms(5, false);
    CHECK(cp_throttle_is_armed(&th));
    setup(NULL, 0);
    arm();
    now = 0xFFFFFFFFu - 200u;
    cp_throttle_update(&th, now, false);
    cp_throttle_set_target(&th, 1000);
    run_ms(500, false); /* ramp across the wrap: dt stays 5 ms */
    CHECK_EQ(cp_throttle_applied(&th), 500);
}

/* Property test: no command sequence can exceed the ceiling or [1000, 2000]. */
static void test_property_ceiling_never_exceeded(void)
{
    uint32_t rng = 0xC0FFEEu;
    for (int run = 0; run < 400; run++) {
        cp_throttle_config_t c;
        cp_throttle_config_default(&c);
        c.neutral_us = (uint16_t)test_rand_range(&rng, 900, 2100);
        c.span_us = (uint16_t)test_rand_range(&rng, 0, 1200);
        c.pulse_min_us = (uint16_t)test_rand_range(&rng, 500, 1600);
        c.pulse_max_us = (uint16_t)test_rand_range(&rng, 1400, 2500);
        c.limit_ceiling_permille = (uint16_t)test_rand_range(&rng, 0, 1500);
        c.limit_default_permille = (uint16_t)test_rand_range(&rng, 0, 1500);
        c.deadband_us = (uint16_t)test_rand_range(&rng, 0, 400);
        c.accel_permille_per_s = (uint16_t)test_rand_range(&rng, 0, 60000);
        c.decel_permille_per_s = (uint16_t)test_rand_range(&rng, 0, 60000);
        c.reverse_mode = (cp_reverse_mode_t)test_rand_range(&rng, 0, 3);
        c.dt_brake_permille = (uint16_t)test_rand_range(&rng, 0, 2000);
        c.dir_change_neutral_ms = (uint16_t)test_rand_range(&rng, 0, 500);
        uint32_t t0 = test_rand(&rng);
        setup(&c, t0);
        uint16_t neutral = th.cfg.neutral_us; /* sanitised */
        int32_t ceil_span = (int32_t)cp_throttle_ceiling_span_us(&th);
        CHECK(ceil_span <= (int32_t)th.cfg.span_us * (int32_t)th.cfg.limit_ceiling_permille / 1000);
        for (int step = 0; step < 3000; step++) {
            int op = test_rand_range(&rng, 0, 99);
            if (op < 30) {
                cp_throttle_set_target(&th, (int16_t)test_rand_range(&rng, -1500, 1500));
            } else if (op < 33) {
                cp_throttle_stop(&th, now);
            } else if (op < 38) {
                cp_throttle_set_limit(&th, (uint16_t)test_rand_range(&rng, 0, 2000));
            } else if (op < 39) {
                cp_throttle_disarm(&th, now);
            } else if (op < 41) {
                cp_throttle_start_arming(&th, now);
            }
            now += (uint32_t)test_rand_range(&rng, 0, 120);
            bool inhibit = test_rand_range(&rng, 0, 20) == 0;
            int32_t p = cp_throttle_update(&th, now, inhibit);
            int32_t lim_span = (int32_t)th.cfg.span_us * cp_throttle_get_limit(&th) / 1000;
            CHECK(p >= 1000 && p <= 2000);
            CHECK(abs(p - (int32_t)neutral) <= ceil_span);
            CHECK(abs(p - (int32_t)neutral) <= lim_span);
            CHECK(cp_throttle_get_limit(&th) <= cp_throttle_get_ceiling(&th));
            CHECK(cp_throttle_get_ceiling(&th) <= 1000);
            if (!cp_throttle_is_armed(&th) || inhibit) {
                CHECK_EQ(p, neutral);
            }
            if (g_failures > 20) {
                return;
            }
        }
    }
}

int main(void)
{
    RUN(test_arming_holds_neutral);
    RUN(test_arming_minimum_enforced);
    RUN(test_ramp_rates);
    RUN(test_stop_and_inhibit_immediate);
    RUN(test_limit_ceiling_and_rescale);
    RUN(test_deadband_jump);
    RUN(test_reverse_direct_dwell);
    RUN(test_reverse_double_tap);
    RUN(test_reverse_disabled);
    RUN(test_disarm_rearm);
    RUN(test_time_wrap);
    RUN(test_property_ceiling_never_exceeded);
    return test_summary("test_throttle");
}
