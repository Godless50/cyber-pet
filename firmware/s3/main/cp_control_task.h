/*
 * The control task: the only task that touches the actuators and the only user of the supervisor.
 *
 * Every CONFIG_CP_CONTROL_PERIOD_MS (5 ms, vTaskDelayUntil, pinned to CONFIG_CP_CONTROL_CORE, priority
 * above the link tasks):
 *   1. measure the real period; > CONFIG_CP_CONTROL_OVERRUN_MS latches CP_FAULT_LOOP_OVERRUN (excused
 *      only while a flash write window is open, see cp_storage.h)
 *   2. link RX overflow flags -> CP_FAULT_LINK_RX_OVERFLOW
 *   3. drain received frames (queue from the RX tasks; heartbeat watchdog uses their RECEPTION time),
 *      answer ACK/NACK to the source link
 *   4. read the ADC, flash request -> supervisor, cp_sup_tick(), write DRV8833 duty; ESC pulse on a
 *      fixed 20 ms grid (cp_period_due)
 *   5. events / telemetry / INFO -> TX queue; persistence requests -> storage task
 *   6. flash window grant (from the supervisor), feed the task watchdog
 */
#ifndef CP_CONTROL_TASK_H
#define CP_CONTROL_TASK_H

#include <stdbool.h>
#include <stdint.h>

#include "cp_steering.h"
#include "esp_err.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    QueueHandle_t rx_queue;
    uint8_t reset_reason;
    bool have_cal;
    cp_steer_cal_t cal;
    bool have_limit;
    uint16_t limit;
} cp_control_args_t;

esp_err_t cp_control_task_start(const cp_control_args_t *args);

#ifdef __cplusplus
}
#endif

#endif
