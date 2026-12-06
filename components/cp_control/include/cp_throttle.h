/*
 * Throttle / ESC pulse generator logic (spec 4.2, ADR-003). Pure C99, time passed in.
 *
 * Units
 *   - target / applied throttle: permille of the CURRENT throttle limit, -1000..1000, + = forward.
 *   - throttle limit: permille of the full ESC span (neutral +- span_us), clamped to limit_ceiling.
 *   - output: ESC servo pulse width in microseconds.
 *
 * Pipeline per update (in this order, the last steps cannot be bypassed by any upstream state):
 *   1. not armed           -> neutral (boot neutral hold >= arming_ms, ESC needs it to arm)
 *   2. inhibit             -> neutral immediately, no ramp, pending reverse sequence cancelled
 *   3. direction logic     -> slew-rate ramp (accel / faster decel), neutral dwell on sign flip,
 *                             reverse policy (direct / double tap / disabled). Runtime limit 0 is
 *                             treated like an inhibit (nothing evolves while it is 0).
 *   4. permille -> us      -> neutral + sign * (deadband_us + |applied| * (limit_span - deadband_us))
 *   5. dwell guard         -> a pulse whose sign differs from the last non-neutral (non-brake) pulse is
 *                             only emitted after dir_change_neutral_ms of EXACT neutral pulses
 *                             (measured on the emitted pulse, so no internal path can bypass it)
 *   6. hard clamp          -> |pulse - neutral| <= ceiling span AND <= current limit span,
 *                             pulse within [pulse_min_us, pulse_max_us] and within [1000, 2000].
 *      Exception: the double-tap BRAKE pulse is neutral - min(dt_brake_us, ceiling span). It is NOT
 *      scaled by (or limited to) the runtime limit, so a small limit cannot push it into the ESC
 *      deadband; it is bounded only by its own us option, the ceiling and the [1000, 2000] clamp.
 *
 * Ramp-down bound: from any applied value, a 0 target reaches exact neutral within max_ramp_down_ms
 * of real time (decel uses the real elapsed time, accel steps are capped at 50 ms per update; the
 * decel rate is raised if needed so that 1000 permille / decel <= max_ramp_down_ms).
 *
 * Motor direction: "+" is ESC forward (pulse above neutral). If the car drives backwards for a
 * positive command, swap the two motor wires at the ESC output (brushed motor) - there is
 * deliberately no software inversion so that ESC "reverse" logic (double tap) always matches.
 */
#ifndef CP_THROTTLE_H
#define CP_THROTTLE_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define CP_ESC_PULSE_ABS_MIN_US 1000u
#define CP_ESC_PULSE_ABS_MAX_US 2000u

typedef enum {
    CP_REVERSE_DIRECT = 0,     /* crawler mode: reverse pulse = reverse drive */
    CP_REVERSE_DOUBLE_TAP = 1, /* fwd/brake/rev ESC: brake pulse, neutral, then reverse */
    CP_REVERSE_DISABLED = 2    /* negative targets are treated as 0 */
} cp_reverse_mode_t;

typedef struct {
    uint16_t neutral_us;              /* default 1500 */
    uint16_t span_us;                 /* full ESC span from neutral, default 500 (1000..2000) */
    uint16_t pulse_min_us;            /* default 1000, never below CP_ESC_PULSE_ABS_MIN_US */
    uint16_t pulse_max_us;            /* default 2000, never above CP_ESC_PULSE_ABS_MAX_US */
    uint16_t limit_ceiling_permille;  /* compile-time ceiling, default 300 (30 % of full span) */
    uint16_t limit_default_permille;  /* limit at boot, default 200, clamped to the ceiling */
    uint16_t deadband_us;             /* jump over the ESC neutral deadband, default 0 [NOT MEASURED] */
    uint16_t accel_permille_per_s;    /* |applied| increase rate, default 1000 (0 -> limit in 1 s) */
    uint16_t decel_permille_per_s;    /* |applied| decrease rate, default 4000 (limit -> 0 in 250 ms) */
    uint32_t arming_ms;               /* neutral hold before first non-neutral pulse, default 3000 */
    cp_reverse_mode_t reverse_mode;   /* default CP_REVERSE_DIRECT */
    uint16_t dir_change_neutral_ms;   /* min neutral dwell when the sign flips, default 250 */
    uint16_t dt_brake_permille;       /* DEPRECATED, ignored (kept for source compatibility); use dt_brake_us */
    uint16_t dt_brake_ms;             /* double tap: brake pulse duration, default 150 */
    uint16_t dt_neutral_ms;           /* double tap: neutral after the brake pulse, default 150 */
    uint16_t dt_brake_us;             /* double tap: brake pulse offset below neutral, us, default 150
                                         [NOT MEASURED]; clamped to the ceiling span */
    uint16_t max_ramp_down_ms;        /* upper bound of a ramp to neutral (expiry), default 250 */
} cp_throttle_config_t;

typedef enum {
    CP_TH_PHASE_RUN = 0,
    CP_TH_PHASE_DT_BRAKE = 1,
    CP_TH_PHASE_DT_NEUTRAL = 2
} cp_throttle_phase_t;

typedef struct {
    cp_throttle_config_t cfg;     /* sanitised copy */
    uint16_t limit_permille;
    bool armed;
    bool arming_active;           /* neutral hold timer is running */
    uint32_t arm_start_ms;
    int16_t target_permille;
    int32_t applied_u;            /* applied throttle in 1/1000 permille (fixed point) */
    int8_t last_dir;              /* sign of the last non-neutral emitted pulse (brake pulse excluded) */
    bool reverse_engaged;         /* double tap: ESC believed to be in reverse mode */
    uint32_t neutral_since_ms;    /* when the emitted pulse last became exactly neutral */
    cp_throttle_phase_t phase;
    uint32_t phase_start_ms;
    bool have_last;
    uint32_t last_ms;
    uint16_t pulse_us;
    bool pulse_nonneutral;        /* last emitted pulse was not neutral (brake included) */
} cp_throttle_t;

/* Fills *cfg with the documented defaults. */
void cp_throttle_config_default(cp_throttle_config_t *cfg);

/* Initialises and starts the boot neutral hold at now_ms. The config is sanitised (see .c). */
void cp_throttle_init(cp_throttle_t *t, const cp_throttle_config_t *cfg, uint32_t now_ms);

/* ESC lost power (drive battery absent): output neutral and require a new arming hold. */
void cp_throttle_disarm(cp_throttle_t *t, uint32_t now_ms);
/* (Re)start the neutral arming hold, e.g. when the drive battery is connected again. */
void cp_throttle_start_arming(cp_throttle_t *t, uint32_t now_ms);

bool cp_throttle_is_armed(const cp_throttle_t *t);
bool cp_throttle_is_arming(const cp_throttle_t *t);

/* Sets the target (clamped to +-1000; negative -> 0 when reverse is disabled). Ignored while
 * not armed (target forced to 0). The ramp moves the applied value towards it on update. */
void cp_throttle_set_target(cp_throttle_t *t, int16_t permille);

/* Immediate neutral: target 0, applied 0, no ramp, any reverse sequence cancelled. */
void cp_throttle_stop(cp_throttle_t *t, uint32_t now_ms);

/* Sets the runtime limit (clamped to the ceiling) and returns the effective value. The applied
 * value is rescaled so the pulse width does not jump when the limit changes. */
uint16_t cp_throttle_set_limit(cp_throttle_t *t, uint16_t permille);
uint16_t cp_throttle_get_limit(const cp_throttle_t *t);
uint16_t cp_throttle_get_ceiling(const cp_throttle_t *t);

/* Advances the state machine and returns the ESC pulse width to output now. */
uint16_t cp_throttle_update(cp_throttle_t *t, uint32_t now_ms, bool inhibit);

int16_t cp_throttle_target(const cp_throttle_t *t);
int16_t cp_throttle_applied(const cp_throttle_t *t);
/* True when the output is exactly neutral (no ramp residue, no brake pulse in progress). */
bool cp_throttle_is_neutral(const cp_throttle_t *t);
uint16_t cp_throttle_pulse(const cp_throttle_t *t);
/* Largest allowed |pulse - neutral| for the ceiling (independent of the runtime limit). */
uint16_t cp_throttle_ceiling_span_us(const cp_throttle_t *t);
/* Effective worst-case ramp-down time to exact neutral (ms), see the header comment. */
uint16_t cp_throttle_max_ramp_down_ms(const cp_throttle_t *t);
/* Effective brake pulse offset below neutral (us) used by the double-tap sequence. */
uint16_t cp_throttle_brake_us(const cp_throttle_t *t);

#ifdef __cplusplus
}
#endif

#endif /* CP_THROTTLE_H */
