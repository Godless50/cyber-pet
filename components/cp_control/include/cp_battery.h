/*
 * Battery monitor channel (spec 5.4). One instance per battery (drive, logic). Pure C99.
 *
 * Measurement: ADC pin millivolts (already calibrated by the firmware's ADC driver) ->
 *   battery mV = pin_mV * (r_top + r_bottom) / r_bottom * gain_permille / 1000 + offset_mv,
 *   then a first-order IIR low-pass with time constant filter_tau_ms.
 * Default divider 100k / 33k (ratio 4.03): 8.4 V at the battery is 2.08 V at the pin.
 *
 * Trip logic (all conditions must hold continuously for persist_ms):
 *   - warn:    filtered < warn_mv          -> warn; cleared when > warn_mv + warn_hyst_mv
 *   - cutoff:  filtered < cutoff_mv        -> cutoff, LATCHED; cleared only when
 *                                             filtered > recover_mv AND the throttle is neutral
 *   - load_cutoff_mv (0 = disabled): filtered < load_cutoff_mv trips the cutoff even under load
 *     (protects against a pack that is empty but never sees a quiet period).
 *   - load gating (load_gated = true for the drive battery): warn/cutoff/recover conditions are only
 *     evaluated while |applied throttle| < quiet_throttle_permille has lasted settle_ms. Voltage sag
 *     under load therefore cannot trip the thresholds (spec 5.4).
 *   - absent: UNFILTERED value < absent_mv for absent_persist_ms (fast reaction). Policy CP_BATT_ABSENT_CUTOFF also sets the
 *     cutoff (latched like a normal cutoff, with the event); CP_BATT_ABSENT_IGNORE only reports it
 *     (e.g. the divider is not wired yet, or the board runs from USB on the bench).
 *     Present again when the unfiltered value > absent_mv + absent_hyst_mv for absent_persist_ms.
 */
#ifndef CP_BATTERY_H
#define CP_BATTERY_H

#include <stdbool.h>
#include <stdint.h>

#include "cp_ctl_common.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    CP_BATT_ABSENT_IGNORE = 0,
    CP_BATT_ABSENT_CUTOFF = 1
} cp_batt_absent_policy_t;

typedef struct {
    uint32_t r_top_ohm;               /* default 100000 */
    uint32_t r_bottom_ohm;            /* default 33000 */
    uint16_t gain_permille;           /* calibration trim, default 1000 (= x1.000) */
    int16_t offset_mv;                /* calibration trim, default 0 */
    uint16_t filter_tau_ms;           /* default 500 */
    uint16_t warn_mv;                 /* default 7000 (2S, 3.5 V/cell) */
    uint16_t warn_hyst_mv;            /* default 100 */
    uint16_t cutoff_mv;               /* default 6600 (2S, 3.3 V/cell) */
    uint16_t recover_mv;              /* default 7200 */
    uint16_t load_cutoff_mv;          /* default 6000 for drive, 0 = off */
    uint16_t persist_ms;              /* default 2000 */
    uint16_t absent_mv;               /* default drive 4500 (ESC brown-out level [NOT MEASURED]), logic 2000 */
    uint16_t absent_hyst_mv;          /* default 500 */
    uint16_t absent_persist_ms;       /* default drive 50, logic 300 */
    bool load_gated;                  /* drive: true, logic: false */
    uint16_t quiet_throttle_permille; /* default 50 */
    uint16_t settle_ms;               /* default 500 */
    cp_batt_absent_policy_t absent_policy;
    uint8_t evt_warn;                 /* CP_EVT_DRIVE_BATT_WARN or CP_EVT_LOGIC_BATT_WARN */
    uint8_t evt_cutoff;               /* CP_EVT_DRIVE_BATT_CUTOFF or CP_EVT_LOGIC_BATT_CUTOFF */
} cp_batt_config_t;

typedef struct {
    bool active;
    uint32_t since_ms;
} cp_persist_t;

typedef struct {
    cp_batt_config_t cfg;
    bool have;
    float filt_mv;
    uint32_t last_ms;
    bool quiet_cond;
    uint32_t quiet_since_ms;
    bool quiet;
    bool warn;
    bool cutoff;
    bool absent;
    cp_persist_t p_warn, p_warn_clr, p_cut, p_load_cut, p_recover, p_absent, p_present;
} cp_batt_t;

/* Defaults for the drive (load gated, absent -> cutoff) or the logic battery (absent ignored). */
void cp_batt_config_default_drive(cp_batt_config_t *cfg);
void cp_batt_config_default_logic(cp_batt_config_t *cfg);

void cp_batt_init(cp_batt_t *b, const cp_batt_config_t *cfg, uint32_t now_ms);

/* Converts a pin voltage to the battery voltage with the divider and trims (no filtering). */
uint32_t cp_batt_pin_to_batt_mv(const cp_batt_config_t *cfg, uint32_t pin_mv);

/*
 * One step. applied_throttle_permille: what the ESC currently gets (for load gating);
 * throttle_neutral: output exactly neutral (required to release a latched cutoff).
 */
void cp_batt_update(cp_batt_t *b, uint32_t now_ms, uint32_t pin_mv, int16_t applied_throttle_permille,
                    bool throttle_neutral, cp_evq_t *evq);

uint16_t cp_batt_mv(const cp_batt_t *b);
bool cp_batt_warn(const cp_batt_t *b);
bool cp_batt_cutoff(const cp_batt_t *b);
bool cp_batt_absent(const cp_batt_t *b);

#ifdef __cplusplus
}
#endif

#endif /* CP_BATTERY_H */
