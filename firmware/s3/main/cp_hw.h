/*
 * Hardware drivers of the S3 spine. Every actuator function here is called ONLY from the control
 * task (cp_control_task.c), except cp_hw_safe_*() which only ever forces pins to their safe level.
 *
 * ESC output: RMT, one 1 MHz-resolution pulse per call ("dead-man" design)
 *   The control task queues one pulse every 20 ms. If the firmware hangs, panics or reboots, no further
 *   pulse is generated and the line stays LOW (RMT end-of-transmission level 0), so the ESC sees signal
 *   loss and goes to its failsafe. Alternatives rejected:
 *     - LEDC 14 bit at 50 Hz: 20000 us / 16384 = 1.22 us steps, and the timer keeps pulsing on its own
 *       (also through a panic and a CPU reset, LEDC is not reset by esp_restart on the S3).
 *     - MCPWM: 1 us steps are easy, but it is also free-running; its one-shot (START_STOP_FULL) mode
 *       works but its stop/compare-shadow semantics are harder to reason about than one RMT symbol.
 *
 * DRV8833 (steering motor): LEDC, two channels at CONFIG_CP_STEER_PWM_FREQ_HZ (20 kHz, 10 bit).
 *   duty > 0: IN1 = PWM, IN2 = LOW   (drive / coast = fast decay)
 *   duty < 0: IN1 = LOW, IN2 = PWM
 *   duty = 0: both LOW (coast, default) or both HIGH (brake, CONFIG_CP_STEER_STOP_BRAKE)
 *   On reset/panic both inputs go LOW (cp_hw_safe.c; DRV8833 inputs also have internal pull-downs).
 */
#ifndef CP_HW_H
#define CP_HW_H

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ---- safe state (callable from anywhere, also from the panic handler; IRAM) ---- */
/* Configures ESC and DRV8833 pins as plain GPIO outputs driven LOW. First thing in app_main. */
esp_err_t cp_hw_safe_early_init(void);
/* Detaches the pins from LEDC/RMT and drives them LOW. Panic/shutdown path, IRAM, no locks. */
void cp_hw_safe_outputs_now(void);
/* Registers the shutdown handler (esp_restart) that calls cp_hw_safe_outputs_now(). */
esp_err_t cp_hw_safe_register(void);

/* ---- ESC ---- */
esp_err_t cp_esc_init(int gpio);
/* Queues one pulse of pulse_us (clamped to 1000..2000). Non-blocking; returns ESP_ERR_TIMEOUT when the
 * previous pulses are still in flight (the pulse is skipped and counted). */
esp_err_t cp_esc_pulse(uint16_t pulse_us);
uint32_t cp_esc_skipped(void);

/* ---- DRV8833 ---- */
esp_err_t cp_drv8833_init(int gpio_in1, int gpio_in2, uint32_t freq_hz, bool stop_brake);
/* Signed duty in permille, -1000..1000 (clamped). */
esp_err_t cp_drv8833_set(int16_t duty_permille);

/* ---- ADC ---- */
typedef enum {
    CP_ADC_STEER = 0,
    CP_ADC_VBAT_DRIVE = 1,
    CP_ADC_VBAT_LOGIC = 2,
    CP_ADC_COUNT = 3
} cp_adc_ch_t;

esp_err_t cp_adc_init(int gpio_steer, int gpio_drive, int gpio_logic);
/* Averaged raw reading (oversampled). */
esp_err_t cp_adc_read_raw(cp_adc_ch_t ch, uint16_t *raw);
/* Averaged reading converted to pin millivolts (curve fitting calibration when available). */
esp_err_t cp_adc_read_mv(cp_adc_ch_t ch, uint32_t *mv);
bool cp_adc_calibrated(cp_adc_ch_t ch);

#ifdef __cplusplus
}
#endif

#endif /* CP_HW_H */
