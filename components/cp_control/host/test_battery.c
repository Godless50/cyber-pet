#include "cp_battery.h"
#include "test_util.h"

static cp_batt_t B;
static cp_evq_t Q;
static uint32_t now;

static uint32_t pin_for(uint32_t batt_mv)
{
    return batt_mv * 33000u / 133000u;
}

static void setup_drive(uint32_t t0)
{
    cp_batt_config_t c;
    cp_batt_config_default_drive(&c);
    c.filter_tau_ms = 20; /* fast filter: these tests are about the trip logic */
    now = t0;
    cp_batt_init(&B, &c, now);
    cp_evq_init(&Q);
}

/* Runs ms milliseconds in 5 ms steps at a constant voltage and throttle. */
static void run(uint32_t ms, uint32_t batt_mv, int16_t throttle, bool neutral)
{
    for (uint32_t t = 0; t < ms; t += 5) {
        now += 5;
        cp_batt_update(&B, now, pin_for(batt_mv), throttle, neutral, &Q);
    }
}

static int count_events(uint8_t id, int32_t *last_arg)
{
    cp_event_t e;
    int n = 0;
    while (cp_evq_pop(&Q, &e)) {
        if (e.event_id == id) {
            n++;
            if (last_arg != NULL) {
                *last_arg = e.arg;
            }
        }
    }
    return n;
}

static void test_conversion(void)
{
    cp_batt_config_t c;
    cp_batt_config_default_drive(&c);
    /* spec 5.4: 8.4 V -> 2.08 V at the pin with 100k/33k */
    CHECK_EQ(pin_for(8400), 2084);
    uint32_t v = cp_batt_pin_to_batt_mv(&c, 2084);
    CHECK(v >= 8395 && v <= 8405);
    c.gain_permille = 1010;
    c.offset_mv = -50;
    v = cp_batt_pin_to_batt_mv(&c, 2084);
    CHECK(v >= 8430 && v <= 8440); /* 8399 * 1.01 - 50 */
    c.offset_mv = -30000;
    CHECK_EQ(cp_batt_pin_to_batt_mv(&c, 10), 0);
    c.r_bottom_ohm = 0; /* defensive: no division by zero */
    (void)cp_batt_pin_to_batt_mv(&c, 1000);
}

static void test_first_sample_initialises_filter(void)
{
    cp_batt_config_t c;
    cp_batt_config_default_drive(&c); /* default tau 500 ms */
    now = 0;
    cp_batt_init(&B, &c, now);
    cp_evq_init(&Q);
    now += 5;
    cp_batt_update(&B, now, pin_for(8000), 0, true, &Q);
    CHECK(cp_batt_mv(&B) >= 7990 && cp_batt_mv(&B) <= 8000);
    /* step response: tau 500 ms -> ~63 % after 500 ms */
    run(500, 7000, 0, true);
    uint16_t mv = cp_batt_mv(&B);
    CHECK(mv > 7330 && mv < 7400);
    CHECK(!cp_batt_absent(&B));
}

static void test_warn_threshold_persistence_hysteresis(void)
{
    setup_drive(100);
    run(1000, 7400, 0, true);
    CHECK(!cp_batt_warn(&B));
    run(1990, 6950, 0, true);
    CHECK(!cp_batt_warn(&B)); /* < persist 2000 ms (plus quiet settle) */
    run(600, 6950, 0, true);
    CHECK(cp_batt_warn(&B));
    int32_t arg = 0;
    CHECK_EQ(count_events(CP_EVT_DRIVE_BATT_WARN, &arg), 1);
    CHECK(arg >= 6940 && arg <= 6960);
    CHECK(!cp_batt_cutoff(&B));
    run(5000, 7050, 0, true); /* inside hysteresis */
    CHECK(cp_batt_warn(&B));
    run(1500, 7200, 0, true);
    CHECK(cp_batt_warn(&B));
    run(600, 7200, 0, true);
    CHECK(!cp_batt_warn(&B));
    CHECK_EQ(count_events(CP_EVT_DRIVE_BATT_WARN, NULL), 0);
    /* a short dip does not trip */
    run(1500, 6900, 0, true);
    run(100, 7400, 0, true);
    run(1500, 6900, 0, true);
    CHECK(!cp_batt_warn(&B));
}

static void test_cutoff_latch_and_recovery(void)
{
    setup_drive(0);
    run(1000, 7400, 0, true);
    run(2100, 6500, 0, true);
    CHECK(cp_batt_cutoff(&B));
    int32_t arg = 0;
    CHECK_EQ(count_events(CP_EVT_DRIVE_BATT_CUTOFF, &arg), 1);
    CHECK(arg >= 6490 && arg <= 6510);
    run(5000, 7100, 0, true); /* above cutoff, below recovery: stays latched */
    CHECK(cp_batt_cutoff(&B));
    run(5000, 7600, 0, false); /* recovered but throttle not neutral: stays latched */
    CHECK(cp_batt_cutoff(&B));
    run(1990, 7600, 0, true);
    CHECK(cp_batt_cutoff(&B));
    run(20, 7600, 0, true);
    CHECK(!cp_batt_cutoff(&B));
    CHECK_EQ(count_events(CP_EVT_DRIVE_BATT_CUTOFF, NULL), 0);
}

static void test_load_gating(void)
{
    setup_drive(0);
    run(1000, 8000, 0, true);
    /* Heavy sag while driving: no warn/cutoff (above the under-load floor). */
    run(20000, 6300, 600, false);
    CHECK(!cp_batt_warn(&B));
    CHECK(!cp_batt_cutoff(&B));
    /* Throttle released and the pack recovers: still nothing. */
    run(5000, 7600, 0, true);
    CHECK(!cp_batt_warn(&B));
    CHECK(!cp_batt_cutoff(&B));
    /* A genuinely low pack: trips settle (500) + persist (2000) after the throttle is quiet. */
    run(5000, 6400, 600, false);
    CHECK(!cp_batt_cutoff(&B));
    run(2400, 6400, 20, false); /* |throttle| 20 < quiet threshold 50 */
    CHECK(!cp_batt_cutoff(&B));
    run(200, 6400, 20, false);
    CHECK(cp_batt_cutoff(&B));
    CHECK(cp_batt_warn(&B));
    /* the logic battery is not gated */
    cp_batt_config_t c;
    cp_batt_config_default_logic(&c);
    c.filter_tau_ms = 20;
    cp_batt_init(&B, &c, now);
    run(2100, 6900, 900, false);
    CHECK(cp_batt_warn(&B));
    CHECK_EQ(count_events(CP_EVT_LOGIC_BATT_WARN, NULL), 1);
}

static void test_load_floor(void)
{
    setup_drive(0);
    run(1000, 8000, 0, true);
    run(1950, 5800, 800, false);
    CHECK(!cp_batt_cutoff(&B));
    run(150, 5800, 800, false); /* persistence + ~40 ms filter delay */
    CHECK(cp_batt_cutoff(&B)); /* below the under-load floor even while driving */
    cp_batt_config_t c;
    cp_batt_config_default_drive(&c);
    c.filter_tau_ms = 20;
    c.load_cutoff_mv = 0; /* floor disabled */
    cp_batt_init(&B, &c, now);
    run(10000, 5000, 800, false);
    CHECK(!cp_batt_cutoff(&B));
}

static void test_absent_drive_policy_cutoff(void)
{
    setup_drive(0);
    run(1000, 8000, 0, true);
    run(40, 0, 0, true);
    CHECK(!cp_batt_absent(&B));
    run(20, 0, 0, true); /* default drive persistence 50 ms on the unfiltered value */
    CHECK(cp_batt_absent(&B));
    CHECK(cp_batt_cutoff(&B));
    int32_t arg = -1;
    CHECK_EQ(count_events(CP_EVT_DRIVE_BATT_CUTOFF, &arg), 1);
    CHECK(arg < 2000); /* distinguishable from a low pack: mV below the absent threshold */
    CHECK(!cp_batt_warn(&B));
    run(10000, 0, 0, true);
    CHECK_EQ(count_events(CP_EVT_DRIVE_BATT_WARN, NULL), 0);
    /* reconnect a full pack */
    run(60, 8200, 0, true);
    CHECK(!cp_batt_absent(&B));
    CHECK(cp_batt_cutoff(&B)); /* latched until recovery persistence */
    run(2100, 8200, 0, true);
    CHECK(!cp_batt_cutoff(&B));
    /* Boot without a pack: absent after the persistence, no false "present" glitch. */
    setup_drive(0);
    run(400, 0, 0, true);
    CHECK(cp_batt_absent(&B));
    /* Item 6 defaults: an ESC brown-out level dip (4.0 V) counts as "absent", a 6 V sag does not. */
    cp_batt_config_t c;
    cp_batt_config_default_drive(&c);
    CHECK_EQ(c.absent_mv, 4500);
    CHECK_EQ(c.absent_persist_ms, 50);
    setup_drive(0);
    run(1000, 8000, 0, true);
    run(60, 4000, 0, true);
    CHECK(cp_batt_absent(&B));
    run(60, 8000, 0, true);
    CHECK(!cp_batt_absent(&B));
    run(5000, 6000, 900, false);
    CHECK(!cp_batt_absent(&B));
}

static void test_absent_logic_policy_ignore(void)
{
    cp_batt_config_t c;
    cp_batt_config_default_logic(&c);
    c.filter_tau_ms = 20;
    now = 0;
    cp_batt_init(&B, &c, now);
    cp_evq_init(&Q);
    run(10000, 300, 0, true); /* USB powered bench: divider reads ~0 */
    CHECK(cp_batt_absent(&B));
    CHECK(!cp_batt_cutoff(&B));
    CHECK(!cp_batt_warn(&B));
    cp_event_t e;
    CHECK(!cp_evq_pop(&Q, &e));
}

static void test_time_wrap(void)
{
    setup_drive(0xFFFFFFFFu - 1500u);
    run(1000, 7400, 0, true);
    run(2600, 6500, 0, true); /* the persistence window crosses 2^32 */
    CHECK(cp_batt_cutoff(&B));
    CHECK(now < 10000u);
}

int main(void)
{
    RUN(test_conversion);
    RUN(test_first_sample_initialises_filter);
    RUN(test_warn_threshold_persistence_hysteresis);
    RUN(test_cutoff_latch_and_recovery);
    RUN(test_load_gating);
    RUN(test_load_floor);
    RUN(test_absent_drive_policy_cutoff);
    RUN(test_absent_logic_policy_ignore);
    RUN(test_time_wrap);
    return test_summary("test_battery");
}
