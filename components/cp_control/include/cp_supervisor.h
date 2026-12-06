/*
 * Safety supervisor of the S3 spine (spec 3.4, 4, 5.4, 8.2; docs/protocol.md). Pure C99.
 *
 * Owns the throttle, steering and both battery channels and is the only place that decides what the
 * actuators get. Single-threaded by design: the firmware calls cp_sup_handle_frame() and cp_sup_tick()
 * from the control task only.
 *
 * Reported state (telemetry 'state'), highest priority first:
 *   FAULT  - any latched fault (steering stall / ADC range / calibration failed, loop overrun,
 *            link RX overflow): throttle neutral, steering drive off, motion refused (INHIBITED).
 *   ARMING - ESC neutral hold running or ESC disarmed because the drive pack is absent.
 *   ESTOP  - no valid HEARTBEAT for > hb_timeout_ms, or none received yet since boot.
 *            Throttle neutral at once, steering target -> centre (loop keeps running).
 *   MOVING - a MOTION_CMD is active, or the throttle is still ramping down.
 *   IDLE   - otherwise.
 *   BOOT   - only between cp_sup_init() and the first tick.
 *
 * Heartbeat: only HEARTBEAT frames of the correct length feed the watchdog. Loss cancels the active
 * motion; restoring the heartbeat returns to IDLE and never resumes it.
 *
 * Inhibits of the throttle (neutral immediately, active motion cancelled): ESTOP, FAULT, drive or
 * logic battery cutoff, calibration running, ESC not armed, flash hold. The steering is NOT inhibited
 * by a battery cutoff; it is only disabled by FAULT and by the flash hold.
 *
 * Heartbeat timestamps: cp_sup_handle_frame_at() takes the RECEPTION time of the frame. A heartbeat
 * feeds the watchdog with that time (not the processing time), is ignored when older than the last
 * accepted one or older than hb_timeout_ms, so a backlog of stale frames after a stall cannot keep the
 * motor alive. cp_sup_handle_frame() = reception time equal to processing time.
 *
 * Flash window (NVS write stalls both cores): the firmware passes "a write is requested" with
 * cp_sup_set_flash_request(). The supervisor enters the FLASH HOLD only once nothing moves (no active
 * motion, throttle neutral, steering drive 0, no calibration); during the hold the throttle is
 * inhibited, the steering loop is disabled (so it never believes it drives while the hardware is at 0:
 * no false stall), MOTION_CMD and STEER_CALIBRATE get NACK(BUSY). cp_sup_flash_granted() is true while
 * held and the outputs of the last tick are at rest; the firmware only writes while it is true.
 *
 * NACK rules per message: see cp_supervisor.c (handle_motion etc.) and firmware/s3/README.md.
 */
#ifndef CP_SUPERVISOR_H
#define CP_SUPERVISOR_H

#include <stdbool.h>
#include <stdint.h>

#include "cp_battery.h"
#include "cp_ctl_common.h"
#include "cp_proto.h"
#include "cp_steering.h"
#include "cp_throttle.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    cp_throttle_config_t throttle;
    cp_steering_config_t steering;
    cp_batt_config_t drive_batt;
    cp_batt_config_t logic_batt;
    uint32_t hb_timeout_ms;          /* default CP_HEARTBEAT_TIMEOUT_MS (250), ESTOP when exceeded */
    uint16_t telemetry_period_ms;    /* default 50 */
} cp_sup_config_t;

typedef enum {
    CP_REPLY_NONE = 0,
    CP_REPLY_ACK = 1,
    CP_REPLY_NACK = 2
} cp_reply_kind_t;

typedef struct {
    cp_reply_kind_t kind;
    uint8_t type;          /* type of the frame being answered */
    uint8_t seq;           /* seq of the frame being answered */
    uint8_t nack_reason;   /* cp_nack_reason_t when kind == CP_REPLY_NACK */
    bool send_info;        /* REQUEST_INFO: send an INFO frame after the ACK */
} cp_reply_t;

typedef struct {
    uint16_t steer_adc_raw;
    uint32_t drive_pin_mv;   /* ADC pin voltage of the drive battery divider */
    uint32_t logic_pin_mv;   /* ADC pin voltage of the logic battery divider */
} cp_sup_inputs_t;

typedef struct {
    uint16_t esc_pulse_us;
    int16_t steer_drive_permille;
} cp_sup_outputs_t;

typedef struct {
    cp_sup_config_t cfg;
    cp_throttle_t throttle;
    cp_steering_t steering;
    cp_batt_t drive_batt;
    cp_batt_t logic_batt;
    cp_evq_t evq;
    uint8_t state;
    bool ticked;
    /* heartbeat */
    bool hb_ok;
    bool hb_ever;
    uint32_t last_hb_ms;
    /* motion */
    bool motion_active;
    uint32_t motion_start_ms;
    uint16_t motion_duration_ms;
    /* faults owned by the supervisor (steering faults live in the steering module) */
    uint16_t sys_faults;
    /* misc */
    bool was_armed;
    bool drive_absent_seen;
    uint16_t telemetry_period_ms;
    bool limit_save_pending;
    uint8_t reset_reason;
    /* flash window */
    bool flash_req;
    bool flash_hold;
    bool flash_granted;
} cp_sup_t;

void cp_sup_config_default(cp_sup_config_t *cfg);

/* Initialises everything, starts the ESC neutral hold and queues the BOOT event. */
void cp_sup_init(cp_sup_t *s, const cp_sup_config_t *cfg, uint32_t now_ms, uint8_t reset_reason);

/* Handles one received frame (any link) and returns what to answer on that link. */
cp_reply_t cp_sup_handle_frame(cp_sup_t *s, const cp_frame_t *f, uint32_t now_ms);
/* Same, with the time the frame was received (heartbeat watchdog uses it, see above). */
cp_reply_t cp_sup_handle_frame_at(cp_sup_t *s, const cp_frame_t *f, uint32_t now_ms, uint32_t rx_ms);

/* Flash window handshake (see above). */
void cp_sup_set_flash_request(cp_sup_t *s, bool requested);
bool cp_sup_flash_granted(const cp_sup_t *s);
bool cp_sup_flash_hold(const cp_sup_t *s);

/* One control step: heartbeat watchdog, expiry, batteries, steering loop, throttle. */
void cp_sup_tick(cp_sup_t *s, uint32_t now_ms, const cp_sup_inputs_t *in, cp_sup_outputs_t *out);

/* Latches a supervisor-level fault (CP_FAULT_LOOP_OVERRUN, CP_FAULT_LINK_RX_OVERFLOW). */
void cp_sup_raise_fault(cp_sup_t *s, uint16_t fault_bits, uint32_t now_ms);

bool cp_sup_pop_event(cp_sup_t *s, cp_event_t *out);
void cp_sup_fill_telemetry(const cp_sup_t *s, uint32_t now_ms, cp_telemetry_t *t);

uint8_t cp_sup_state(const cp_sup_t *s);
uint8_t cp_sup_flags(const cp_sup_t *s);
uint16_t cp_sup_faults(const cp_sup_t *s);
uint16_t cp_sup_telemetry_period(const cp_sup_t *s);
uint16_t cp_sup_throttle_limit(const cp_sup_t *s);
uint8_t cp_sup_reset_reason(const cp_sup_t *s);
uint32_t cp_sup_events_dropped(const cp_sup_t *s);

/* Persistence hooks: load at boot, take pending saves after each tick. */
bool cp_sup_load_calibration(cp_sup_t *s, const cp_steer_cal_t *cal);
void cp_sup_load_throttle_limit(cp_sup_t *s, uint16_t permille);
bool cp_sup_take_cal_save(cp_sup_t *s, cp_steer_cal_t *out);
bool cp_sup_take_limit_save(cp_sup_t *s, uint16_t *out);

/* True when actuators are at rest (throttle neutral, steering drive 0): safe for a flash write. */
bool cp_sup_actuators_idle(const cp_sup_t *s);

#ifdef __cplusplus
}
#endif

#endif /* CP_SUPERVISOR_H */
