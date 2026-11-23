/*
 * Steering position loop for the stock 5-wire servo (spec 4.3, ADR-004): DC motor through a
 * DRV8833 H-bridge, position from the servo potentiometer on an ADC, loop closed here.
 * Pure C99, time passed in, no globals.
 *
 * Units
 *   - adc: raw ADC counts of the potentiometer (ratiometric, 12 bit on the S3).
 *   - position / target: permille, -1000..1000 between the SOFT limits, + = right, 0 = centre.
 *     Soft limits = measured end stops pulled inwards by soft_margin_permille of the span each side.
 *   - drive: signed H-bridge duty in permille (+ = IN1 driven, see firmware drv8833 driver).
 *
 * Sign conventions
 *   - polarity (measured by calibration, stored in cp_steer_cal_t): +1 when positive drive
 *     increases the ADC reading. Motor wiring therefore does not matter.
 *   - right_is_adc_high (config): which ADC direction is "right". This cannot be detected
 *     automatically; it is a Kconfig option checked on first power-up with wheels in the air.
 *
 * Controller: PID on position error (P by default), derivative on measurement, conditional
 * integration anti-windup, a settle latch with deadband (no hum at target), minimum effective duty,
 * duty limit, and an "outward" guard that never drives further out beyond the soft limits.
 *
 * Protections (latched in fault flags, using the CP_FAULT_* bits of cp_proto.h):
 *   - CP_FAULT_STEER_STALL: |drive| >= stall_duty while the ADC moves less than stall_delta_adc
 *     for stall_ms -> drive cut.
 *   - CP_FAULT_STEER_ADC_RANGE: (calibrated only) filtered ADC near a rail or far outside the
 *     calibrated end stops for range_persist_ms -> drive cut (broken potentiometer wire).
 *   - CP_FAULT_STEER_CALIB_FAILED: calibration failed (not set for an aborted calibration).
 *
 * Calibration state machine (cp_steering_start_calibration):
 *   SETTLE -> leg POS (+cal_duty until still) -> PAUSE -> leg NEG (-cal_duty until still) -> PAUSE
 *   -> leg POS again -> checks -> CENTRE (closed loop to 0) -> done.
 *   "Still" = filtered ADC changed less than cal_still_delta_adc for cal_still_ms. Each leg has
 *   cal_timeout_ms. The end stops are taken from the last two legs, so a direction that is dead
 *   cannot produce a half-travel calibration. Failure codes: cp_steer_cal_result_t.
 */
#ifndef CP_STEERING_H
#define CP_STEERING_H

#include <stdbool.h>
#include <stdint.h>

#include "cp_ctl_common.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    CP_STEER_CAL_OK = 0,
    CP_STEER_CAL_ABORTED = 1,          /* STOP / heartbeat loss / fault during calibration */
    CP_STEER_CAL_TIMEOUT_POS = 2,      /* positive-duty leg never came to rest */
    CP_STEER_CAL_TIMEOUT_NEG = 3,      /* negative-duty leg never came to rest */
    CP_STEER_CAL_NO_MOVEMENT = 4,      /* a direction never moved the ADC (motor/pot not connected) */
    CP_STEER_CAL_SPAN_TOO_SMALL = 5,   /* end stops closer than min_span_adc */
    CP_STEER_CAL_ADC_RAIL = 6,         /* ADC pegged near 0 or full scale during calibration */
    CP_STEER_CAL_INCONSISTENT = 7,     /* both directions moved the ADC the same way */
    CP_STEER_CAL_CENTER_TIMEOUT = 8    /* could not settle at the centre after measuring */
} cp_steer_cal_result_t;

/* Persistable calibration (the firmware stores it in NVS). */
typedef struct {
    uint16_t adc_lo;   /* ADC reading at the end stop with the lower value */
    uint16_t adc_hi;   /* ADC reading at the end stop with the higher value */
    int8_t polarity;   /* +1: positive drive increases ADC; -1: decreases */
} cp_steer_cal_t;

typedef struct {
    /* ADC */
    uint16_t adc_full_scale;           /* 4095 */
    uint16_t adc_rail_low;             /* below = pegged/broken, default 40 */
    uint16_t adc_rail_high;            /* above = pegged/broken, default 4055 */
    uint16_t filter_alpha_permille;    /* IIR after a 3-sample median, default 400 */
    /* geometry */
    bool right_is_adc_high;            /* default true [NOT MEASURED] */
    uint16_t soft_margin_permille;     /* each side, of the measured span, default 50 */
    uint16_t min_span_adc;             /* default 300 */
    /* controller */
    float kp;                          /* duty permille per permille error, default 3.0 */
    float ki;                          /* per second, default 0 */
    float kd;                          /* duty permille per (permille/s), default 0 */
    uint16_t duty_limit_permille;      /* default 500 (servo motor voltage not measured) */
    uint16_t min_duty_permille;        /* minimum effective duty, default 120 [NOT MEASURED] */
    uint16_t deadband_permille;        /* settle when |error| <= this, default 15 */
    uint16_t resettle_permille;        /* leave settle when pushed this far away, default 30 */
    uint16_t give_up_band_permille;    /* settle anyway when this close and not moving, default 40 */
    uint16_t give_up_ms;               /* default 250 */
    /* stall */
    uint16_t stall_duty_permille;      /* default 250 */
    uint16_t stall_delta_adc;          /* default 10 */
    uint16_t stall_ms;                 /* default 500 */
    /* broken wire */
    uint16_t range_excursion_adc;      /* beyond calibrated stops by this = fault, default 200 */
    uint16_t range_persist_ms;         /* default 50 */
    /* calibration */
    uint16_t cal_duty_permille;        /* default 250 [NOT MEASURED] */
    uint16_t cal_still_delta_adc;      /* default 6 */
    uint16_t cal_still_ms;             /* default 300 */
    uint16_t cal_timeout_ms;           /* per leg, default 4000 */
    uint16_t cal_min_move_adc;         /* a leg "moved" when it changed more than this, default 30 */
    uint16_t cal_pause_ms;             /* between legs, default 150 */
    uint16_t cal_center_timeout_ms;    /* default 2000 */
} cp_steering_config_t;

typedef enum {
    CP_CAL_IDLE = 0,
    CP_CAL_SETTLE,
    CP_CAL_LEG_A,      /* + duty */
    CP_CAL_PAUSE_1,
    CP_CAL_LEG_B,      /* - duty */
    CP_CAL_PAUSE_2,
    CP_CAL_LEG_C,      /* + duty again */
    CP_CAL_CENTER
} cp_cal_phase_t;

typedef struct {
    cp_steering_config_t cfg;
    /* filter */
    uint16_t raw_hist[3];
    uint8_t raw_count;
    uint16_t adc_raw;          /* last raw sample */
    float adc_f;               /* filtered */
    bool have_sample;
    /* calibration data */
    bool calibrated;
    cp_steer_cal_t cal;
    bool prev_calibrated;      /* restored when a calibration is aborted */
    cp_steer_cal_t prev_cal;
    bool cal_save_pending;
    /* derived from cal */
    float soft_c;              /* ADC at position 0 */
    float soft_half;           /* ADC counts per 1000 permille */
    /* loop */
    int16_t target;
    float pos;                 /* permille, valid when calibrated */
    float prev_pos;
    bool have_prev_pos;
    float integ;
    bool settled;
    int16_t settle_target;
    float settle_pos;
    float progress_ref;
    uint32_t progress_ms;
    int16_t drive;
    /* stall */
    float stall_ref_adc;
    uint32_t stall_ms;
    /* range */
    bool range_bad;
    uint32_t range_since_ms;
    /* faults */
    uint16_t faults;
    /* calibration run */
    cp_cal_phase_t cal_phase;
    uint32_t cal_phase_ms;
    float cal_still_ref;
    uint32_t cal_still_ms;
    float cal_leg_start;
    float cal_end_a, cal_end_b, cal_end_c;
    uint8_t last_cal_result;
    /* time */
    bool have_last;
    uint32_t last_ms;
} cp_steering_t;

void cp_steering_config_default(cp_steering_config_t *cfg);
void cp_steering_init(cp_steering_t *s, const cp_steering_config_t *cfg, uint32_t now_ms);

/* Loads a stored calibration. Returns false (and leaves the steering uncalibrated) when it fails
 * the sanity checks (order, span, rails, polarity). */
bool cp_steering_set_calibration(cp_steering_t *s, const cp_steer_cal_t *cal);
/* Copies the active calibration. Returns false when not calibrated. */
bool cp_steering_get_calibration(const cp_steering_t *s, cp_steer_cal_t *out);
/* True once after a successful calibration run (the firmware should persist it). */
bool cp_steering_take_cal_save(cp_steering_t *s, cp_steer_cal_t *out);
bool cp_steering_is_calibrated(const cp_steering_t *s);
bool cp_steering_is_calibrating(const cp_steering_t *s);

/* Starts the auto-calibration. Returns false when already calibrating or a fault is latched. */
bool cp_steering_start_calibration(cp_steering_t *s, uint32_t now_ms);
/* Aborts a running calibration (restores the previous calibration, emits CALIB_FAILED ABORTED). */
void cp_steering_abort_calibration(cp_steering_t *s, uint32_t now_ms, cp_evq_t *evq);
uint8_t cp_steering_last_cal_result(const cp_steering_t *s);

/* Target in permille (clamped to +-1000). Ignored while not calibrated or calibrating. */
void cp_steering_set_target(cp_steering_t *s, int16_t permille);
/* Target := current measured position (hold). No-op when not calibrated. */
void cp_steering_hold(cp_steering_t *s);

/*
 * One control step. adc_raw: potentiometer sample. drive_enable=false forces drive 0 (the filter,
 * fault monitoring and state keep running; a running calibration must be aborted by the caller).
 * Returns the signed H-bridge duty in permille to output now.
 */
int16_t cp_steering_update(cp_steering_t *s, uint32_t now_ms, uint16_t adc_raw, bool drive_enable,
                           cp_evq_t *evq);

uint16_t cp_steering_faults(const cp_steering_t *s);
/* Clears latched steering faults, resets the protection timers and holds the current position. */
void cp_steering_clear_faults(cp_steering_t *s, uint32_t now_ms);

int16_t cp_steering_target(const cp_steering_t *s);
/* Position in permille, or CP_STEER_POS_UNKNOWN when not calibrated. Clamped to +-2000. */
int16_t cp_steering_pos(const cp_steering_t *s);
uint16_t cp_steering_adc_raw(const cp_steering_t *s);
uint16_t cp_steering_adc_filtered(const cp_steering_t *s);
int16_t cp_steering_drive(const cp_steering_t *s);
bool cp_steering_is_settled(const cp_steering_t *s);
/* ADC value that corresponds to a position in permille (needs calibration; else returns 0). */
float cp_steering_pos_to_adc(const cp_steering_t *s, float pos_permille);

#ifdef __cplusplus
}
#endif

#endif /* CP_STEERING_H */
