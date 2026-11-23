/*
 * Safe actuator state on boot, esp_restart and panic.
 *
 * Why a panic hook: on the ESP32-S3, esp_restart_noos() resets UART/timers/MCPWM but NOT the LEDC or
 * RMT peripherals, and the GPIO matrix keeps routing them until the new application reconfigures the
 * pins. Without this hook the DRV8833 would keep receiving the last PWM duty during the panic handler
 * and the whole boot (bootloader + app start). The hook re-routes the pins to plain GPIO LOW.
 * The ESC needs no hook for correctness (RMT stops after the pulse in flight), it is forced LOW too.
 */
#include <stdint.h>

#include "cp_hw.h"
#include "driver/gpio.h"
#include "esp_attr.h"
#include "esp_private/panic_internal.h"
#include "esp_rom_gpio.h"
#include "esp_system.h"
#include "hal/gpio_ll.h"
#include "sdkconfig.h"
#include "soc/gpio_sig_map.h"

static IRAM_ATTR void pin_low(uint32_t pin)
{
    gpio_ll_set_level(&GPIO, pin, 0);
    esp_rom_gpio_connect_out_signal(pin, SIG_GPIO_OUT_IDX, false, false);
    gpio_ll_output_enable(&GPIO, pin);
}

IRAM_ATTR void cp_hw_safe_outputs_now(void)
{
    pin_low((uint32_t)CONFIG_CP_PIN_DRV_IN1);
    pin_low((uint32_t)CONFIG_CP_PIN_DRV_IN2);
    pin_low((uint32_t)CONFIG_CP_PIN_ESC);
}

esp_err_t cp_hw_safe_early_init(void)
{
    /* Register-level first (no error path), then the driver call for the pad configuration. */
    cp_hw_safe_outputs_now();
    gpio_config_t io = {
        .pin_bit_mask = (1ULL << CONFIG_CP_PIN_DRV_IN1) | (1ULL << CONFIG_CP_PIN_DRV_IN2) | (1ULL << CONFIG_CP_PIN_ESC),
        .mode = GPIO_MODE_OUTPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    /* If this fails the pins are still LOW from cp_hw_safe_outputs_now(); the caller logs it. */
    esp_err_t err = gpio_config(&io);
    if (err == ESP_OK) {
        err = gpio_set_level(CONFIG_CP_PIN_DRV_IN1, 0);
    }
    if (err == ESP_OK) {
        err = gpio_set_level(CONFIG_CP_PIN_DRV_IN2, 0);
    }
    if (err == ESP_OK) {
        err = gpio_set_level(CONFIG_CP_PIN_ESC, 0);
    }
    return err;
}

static void shutdown_handler(void)
{
    cp_hw_safe_outputs_now();
}

esp_err_t cp_hw_safe_register(void)
{
    return esp_register_shutdown_handler(shutdown_handler);
}

/* Linked with -Wl,--wrap=esp_panic_handler (main/CMakeLists.txt). */
extern void __real_esp_panic_handler(panic_info_t *info);
void __wrap_esp_panic_handler(panic_info_t *info);

IRAM_ATTR void __wrap_esp_panic_handler(panic_info_t *info)
{
    cp_hw_safe_outputs_now();
    __real_esp_panic_handler(info);
}
