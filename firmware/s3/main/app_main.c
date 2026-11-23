/*
 * CyberPet ESP32-S3 "spinal cord", stage 1: ESC drive, steering servo loop, heartbeat e-stop,
 * battery monitor, link protocol (docs/protocol.md), telemetry.
 *
 * Start-up order (safety first):
 *   1. ESC and DRV8833 pins -> GPIO LOW (nothing moves, ESC sees no pulses = its failsafe)
 *   2. ESC RMT channel + first neutral pulse, DRV8833 LEDC at duty 0
 *   3. NVS (calibration, throttle limit), ADC
 *   4. links (RX/TX tasks, ESP_LOG -> LOG frames), storage task
 *   5. control task: neutral pulses every 20 ms from here, ESC arming hold counted from its start
 */
#include "cp_control_task.h"
#include "cp_hw.h"
#include "cp_link.h"
#include "cp_storage.h"
#include "esp_log.h"
#include "esp_system.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "sdkconfig.h"

#define RX_QUEUE_LEN 16

static const char *TAG = "app";

void app_main(void)
{
    esp_err_t safe_err = cp_hw_safe_early_init();
    esp_err_t esc_err = cp_esc_init(CONFIG_CP_PIN_ESC);
    if (esc_err == ESP_OK) {
        esc_err = cp_esc_pulse(1500);
    }
    esp_err_t drv_err = cp_drv8833_init(CONFIG_CP_PIN_DRV_IN1, CONFIG_CP_PIN_DRV_IN2, CONFIG_CP_STEER_PWM_FREQ_HZ,
#if CONFIG_CP_STEER_STOP_BRAKE
                                        true
#else
                                        false
#endif
    );
    esp_err_t shut_err = cp_hw_safe_register();

    /* Logging is redirected into LOG frames by cp_link_start(); start the links early so the errors
     * below reach the PC. */
    QueueHandle_t rxq = xQueueCreate(RX_QUEUE_LEN, sizeof(cp_rx_item_t));
    if (rxq == NULL) {
        esp_system_abort("rx queue alloc");
    }
    esp_err_t link_err = cp_link_start(rxq);

    if (safe_err != ESP_OK) {
        ESP_LOGE(TAG, "safe GPIO init: %s", esp_err_to_name(safe_err));
    }
    if (shut_err != ESP_OK) {
        ESP_LOGE(TAG, "shutdown handler: %s", esp_err_to_name(shut_err));
    }
    if (link_err != ESP_OK) {
        ESP_LOGE(TAG, "links: %s", esp_err_to_name(link_err));
    }
    if (esc_err != ESP_OK || drv_err != ESP_OK) {
        /* Without working actuator drivers the pins stay LOW (safe). Keep running so the links report
         * the error; the control task's writes fail and are logged. */
        ESP_LOGE(TAG, "actuator init failed: esc %s, drv8833 %s", esp_err_to_name(esc_err), esp_err_to_name(drv_err));
    }

    cp_control_args_t args = {.rx_queue = rxq, .reset_reason = (uint8_t)esp_reset_reason()};
    esp_err_t err = cp_storage_init();
    if (err == ESP_OK) {
        args.have_cal = cp_storage_load_cal(&args.cal);
        args.have_limit = cp_storage_load_limit(&args.limit);
    } else {
        ESP_LOGE(TAG, "NVS unavailable: running uncalibrated, nothing will be saved");
    }
    err = cp_adc_init(CONFIG_CP_PIN_ADC_STEER, CONFIG_CP_PIN_ADC_VBAT_DRIVE, CONFIG_CP_PIN_ADC_VBAT_LOGIC);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "ADC init: %s (control task reads will fail -> pot fault, batteries absent)",
                 esp_err_to_name(err));
    }
    err = cp_storage_start_task();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "storage task: %s", esp_err_to_name(err));
    }
    err = cp_control_task_start(&args);
    if (err != ESP_OK) {
        /* No control task = no ESC pulses, steering LOW: safe, but useless. Reboot and try again. */
        esp_system_abort("control task not started");
    }
    ESP_LOGI(TAG, "CyberPet S3 fw %d.%d.%d git %08lx, reset reason %d", CP_FW_MAJOR, CP_FW_MINOR, CP_FW_PATCH,
             (unsigned long)CP_GIT_SHA, (int)args.reset_reason);
}
