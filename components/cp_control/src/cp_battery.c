#include "cp_battery.h"

#include <stddef.h>

#define CP_BATT_MAX_DT_MS 200u

static void common_defaults(cp_batt_config_t *c)
{
    c->r_top_ohm = 100000u;
    c->r_bottom_ohm = 33000u;
    c->gain_permille = 1000u;
    c->offset_mv = 0;
    c->filter_tau_ms = 500u;
    c->warn_mv = 7000u;
    c->warn_hyst_mv = 100u;
    c->cutoff_mv = 6600u;
    c->recover_mv = 7200u;
    c->persist_ms = 2000u;
    c->absent_mv = 2000u;
    c->absent_hyst_mv = 500u;
    c->absent_persist_ms = 300u;
    c->quiet_throttle_permille = 50u;
    c->settle_ms = 500u;
}

void cp_batt_config_default_drive(cp_batt_config_t *c)
{
    common_defaults(c);
    c->load_cutoff_mv = 6000u;
    /* "ESC unpowered": near where an ESC would brown out [NOT MEASURED]; short persistence so a
     * power dip that restarts the ESC also restarts the neutral hold. */
    c->absent_mv = 4500u;
    c->absent_persist_ms = 50u;
    c->load_gated = true;
    c->absent_policy = CP_BATT_ABSENT_CUTOFF;
    c->evt_warn = CP_EVT_DRIVE_BATT_WARN;
    c->evt_cutoff = CP_EVT_DRIVE_BATT_CUTOFF;
}

void cp_batt_config_default_logic(cp_batt_config_t *c)
{
    common_defaults(c);
    c->load_cutoff_mv = 0u;
    c->load_gated = false;
    c->absent_policy = CP_BATT_ABSENT_IGNORE;
    c->evt_warn = CP_EVT_LOGIC_BATT_WARN;
    c->evt_cutoff = CP_EVT_LOGIC_BATT_CUTOFF;
}

static void persist_reset(cp_persist_t *p)
{
    p->active = false;
    p->since_ms = 0;
}

/* True once cond has held continuously for at least ms. */
static bool persist(cp_persist_t *p, bool cond, uint32_t now_ms, uint32_t ms)
{
    if (!cond) {
        p->active = false;
        return false;
    }
    if (!p->active) {
        p->active = true;
        p->since_ms = now_ms;
    }
    return cp_elapsed(now_ms, p->since_ms) >= ms;
}

void cp_batt_init(cp_batt_t *b, const cp_batt_config_t *cfg, uint32_t now_ms)
{
    b->cfg = *cfg;
    if (b->cfg.r_bottom_ohm == 0u) {
        b->cfg.r_bottom_ohm = 1u;
    }
    if (b->cfg.recover_mv < b->cfg.cutoff_mv) {
        b->cfg.recover_mv = b->cfg.cutoff_mv;
    }
    b->have = false;
    b->filt_mv = 0.0f;
    b->last_ms = now_ms;
    b->quiet_cond = false;
    b->quiet_since_ms = now_ms;
    b->quiet = !b->cfg.load_gated;
    b->warn = false;
    b->cutoff = false;
    b->absent = false;
    persist_reset(&b->p_warn);
    persist_reset(&b->p_warn_clr);
    persist_reset(&b->p_cut);
    persist_reset(&b->p_load_cut);
    persist_reset(&b->p_recover);
    persist_reset(&b->p_absent);
    persist_reset(&b->p_present);
}

uint32_t cp_batt_pin_to_batt_mv(const cp_batt_config_t *cfg, uint32_t pin_mv)
{
    uint32_t rb = cfg->r_bottom_ohm == 0u ? 1u : cfg->r_bottom_ohm;
    uint64_t v = (uint64_t)pin_mv * ((uint64_t)cfg->r_top_ohm + rb) / rb;
    v = v * cfg->gain_permille / 1000u;
    int64_t s = (int64_t)v + cfg->offset_mv;
    if (s < 0) {
        s = 0;
    }
    if (s > 65535) {
        s = 65535;
    }
    return (uint32_t)s;
}

static void trip_cutoff(cp_batt_t *b, uint32_t now_ms, cp_evq_t *evq, uint32_t report_mv)
{
    if (!b->cutoff) {
        b->cutoff = true;
        persist_reset(&b->p_recover);
        cp_evq_push(evq, now_ms, b->cfg.evt_cutoff, (int32_t)report_mv);
    }
}

void cp_batt_update(cp_batt_t *b, uint32_t now_ms, uint32_t pin_mv, int16_t applied_throttle_permille,
                    bool throttle_neutral, cp_evq_t *evq)
{
    const cp_batt_config_t *c = &b->cfg;
    float mv = (float)cp_batt_pin_to_batt_mv(c, pin_mv);

    if (!b->have) {
        b->filt_mv = mv;
        b->have = true;
    } else {
        uint32_t dt = cp_elapsed(now_ms, b->last_ms);
        if (dt > CP_BATT_MAX_DT_MS) {
            dt = CP_BATT_MAX_DT_MS;
        }
        float alpha = (float)dt / ((float)c->filter_tau_ms + (float)dt);
        b->filt_mv += (mv - b->filt_mv) * alpha;
    }
    b->last_ms = now_ms;

    /* Load gating: evaluate thresholds only after a quiet (low throttle) settle period. */
    if (!c->load_gated) {
        b->quiet = true;
    } else if (cp_abs_i32(applied_throttle_permille) < (int32_t)c->quiet_throttle_permille) {
        if (!b->quiet_cond) {
            b->quiet_cond = true;
            b->quiet_since_ms = now_ms;
        }
        b->quiet = cp_elapsed(now_ms, b->quiet_since_ms) >= c->settle_ms;
    } else {
        b->quiet_cond = false;
        b->quiet = false;
    }

    float f = b->filt_mv;

    /* Absent detection on the unfiltered value (fast: the ESC loses power with the pack), the
     * persistence time is the glitch filter. Not load gated: no pack means no load. */
    if (!b->absent) {
        if (persist(&b->p_absent, mv < (float)c->absent_mv, now_ms, c->absent_persist_ms)) {
            b->absent = true;
            persist_reset(&b->p_present);
            if (c->absent_policy == CP_BATT_ABSENT_CUTOFF) {
                trip_cutoff(b, now_ms, evq, (uint32_t)mv); /* instantaneous: shows "absent" */
            }
        }
    } else if (persist(&b->p_present, mv > (float)c->absent_mv + (float)c->absent_hyst_mv, now_ms,
                       c->absent_persist_ms)) {
        b->absent = false;
        persist_reset(&b->p_absent);
        persist_reset(&b->p_warn);
        persist_reset(&b->p_cut);
        persist_reset(&b->p_load_cut);
    }
    if (b->absent) {
        persist_reset(&b->p_warn);
        persist_reset(&b->p_warn_clr);
        persist_reset(&b->p_cut);
        persist_reset(&b->p_load_cut);
        persist_reset(&b->p_recover);
        return;
    }

    if (!b->warn) {
        if (persist(&b->p_warn, b->quiet && f < (float)c->warn_mv, now_ms, c->persist_ms)) {
            b->warn = true;
            persist_reset(&b->p_warn_clr);
            cp_evq_push(evq, now_ms, c->evt_warn, (int32_t)cp_batt_mv(b));
        }
    } else if (persist(&b->p_warn_clr, b->quiet && f > (float)c->warn_mv + (float)c->warn_hyst_mv, now_ms,
                       c->persist_ms)) {
        b->warn = false;
        persist_reset(&b->p_warn);
    }

    if (!b->cutoff) {
        bool quiet_trip = persist(&b->p_cut, b->quiet && f < (float)c->cutoff_mv, now_ms, c->persist_ms);
        bool load_trip = c->load_cutoff_mv > 0u &&
                         persist(&b->p_load_cut, f < (float)c->load_cutoff_mv, now_ms, c->persist_ms);
        if (quiet_trip || load_trip) {
            trip_cutoff(b, now_ms, evq, cp_batt_mv(b));
        }
    } else if (persist(&b->p_recover, throttle_neutral && f > (float)c->recover_mv, now_ms, c->persist_ms)) {
        b->cutoff = false;
        persist_reset(&b->p_cut);
        persist_reset(&b->p_load_cut);
    }
}

uint16_t cp_batt_mv(const cp_batt_t *b)
{
    float f = b->filt_mv;
    if (f < 0.0f) {
        return 0;
    }
    if (f > 65535.0f) {
        return 65535;
    }
    return (uint16_t)(f + 0.5f);
}

bool cp_batt_warn(const cp_batt_t *b)
{
    return b->warn;
}

bool cp_batt_cutoff(const cp_batt_t *b)
{
    return b->cutoff;
}

bool cp_batt_absent(const cp_batt_t *b)
{
    return b->absent;
}
