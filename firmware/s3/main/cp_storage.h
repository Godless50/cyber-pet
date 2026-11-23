/*
 * NVS persistence (steering calibration, throttle limit) and the flash-write handshake.
 *
 * A flash write stalls both cores (cache off) for up to tens of ms. To keep that harmless the storage
 * task only writes inside a "flash window" granted by the control task:
 *   storage task: cp_storage requests the window and waits for the grant
 *   control task: forwards the request to the supervisor (cp_sup_set_flash_request); the supervisor
 *                 enters its FLASH HOLD only at rest (throttle inhibited, steering loop disabled,
 *                 MOTION_CMD NACK BUSY) and grants while its outputs are at rest (host-tested in
 *                 cp_control). The control task excuses a loop overrun / link overflow in the window.
 * The flags are C11 atomics; nothing else is shared.
 */
#ifndef CP_STORAGE_H
#define CP_STORAGE_H

#include <stdbool.h>
#include <stdint.h>

#include "cp_steering.h"
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/* nvs_flash_init with recovery (erase on NO_FREE_PAGES / NEW_VERSION_FOUND). */
esp_err_t cp_storage_init(void);
/* Loads the stored calibration. false: missing or corrupted (-> uncalibrated). */
bool cp_storage_load_cal(cp_steer_cal_t *out);
bool cp_storage_load_limit(uint16_t *out);
esp_err_t cp_storage_start_task(void);
/* Non-blocking requests from the control task. false: request queue full (logged). */
bool cp_storage_request_cal_save(const cp_steer_cal_t *cal);
bool cp_storage_request_limit_save(uint16_t limit_permille);

/* Flash window handshake (control task side). */
bool cp_storage_window_requested(void);
void cp_storage_window_grant(bool granted);
bool cp_storage_window_granted(void);
/* Incremented after every finished flash write: lets the control task excuse a stalled period. */
uint32_t cp_storage_write_generation(void);

#ifdef __cplusplus
}
#endif

#endif
