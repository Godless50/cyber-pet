/* DRV8833 steering motor driver on LEDC (behaviour documented in cp_hw.h). Control task only. */
#include "cp_hw.h"
#include "driver/ledc.h"
#include "esp_log.h"

#define DRV_MODE LEDC_LOW_SPEED_MODE
#define DRV_TIMER LEDC_TIMER_0
#define DRV_CH1 LEDC_CHANNEL_0
#define DRV_CH2 LEDC_CHANNEL_1
#define DRV_BITS LEDC_TIMER_10_BIT
#define DRV_FULL 1024u /* 2^10 = 100 % */

static const char *TAG = "drv8833";
static bool s_ready;
static bool s_brake;

static esp_err_t set_ch(ledc_channel_t ch, uint32_t duty)
{
    esp_err_t err = ledc_set_duty(DRV_MODE, ch, duty);
    if (err == ESP_OK) {
        err = ledc_update_duty(DRV_MODE, ch);
    }
    return err;
}

esp_err_t cp_drv8833_init(int gpio_in1, int gpio_in2, uint32_t freq_hz, bool stop_brake)
{
    ledc_timer_config_t t = {
        .speed_mode = DRV_MODE,
        .duty_resolution = DRV_BITS,
        .timer_num = DRV_TIMER,
        .freq_hz = freq_hz,
        .clk_cfg = LEDC_AUTO_CLK,
    };
    esp_err_t err = ledc_timer_config(&t);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "ledc_timer_config: %s", esp_err_to_name(err));
        return err;
    }
    const int pins[2] = {gpio_in1, gpio_in2};
    const ledc_channel_t chs[2] = {DRV_CH1, DRV_CH2};
    for (int i = 0; i < 2; i++) {
        ledc_channel_config_t c = {
            .gpio_num = pins[i],
            .speed_mode = DRV_MODE,
            .channel = chs[i],
            .intr_type = LEDC_INTR_DISABLE,
            .timer_sel = DRV_TIMER,
            .duty = 0,
            .hpoint = 0,
        };
        err = ledc_channel_config(&c);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "ledc_channel_config(%d): %s", pins[i], esp_err_to_name(err));
            return err;
        }
    }
    s_brake = stop_brake;
    s_ready = true;
    return cp_drv8833_set(0);
}

esp_err_t cp_drv8833_set(int16_t duty_permille)
{
    if (!s_ready) {
        return ESP_ERR_INVALID_STATE;
    }
    int32_t d = duty_permille;
    if (d > 1000) {
        d = 1000;
    } else if (d < -1000) {
        d = -1000;
    }
    uint32_t mag = (uint32_t)(d < 0 ? -d : d) * DRV_FULL / 1000u;
    uint32_t in1, in2;
    if (d > 0) {
        in1 = mag;
        in2 = 0;
    } else if (d < 0) {
        in1 = 0;
        in2 = mag;
    } else if (s_brake) {
        in1 = DRV_FULL;
        in2 = DRV_FULL;
    } else {
        in1 = 0;
        in2 = 0;
    }
    /* Lower the channel that goes down first so both inputs are never driven at once by accident. */
    esp_err_t err;
    if (in1 == 0) {
        err = set_ch(DRV_CH1, in1);
        if (err == ESP_OK) {
            err = set_ch(DRV_CH2, in2);
        }
    } else {
        err = set_ch(DRV_CH2, in2);
        if (err == ESP_OK) {
            err = set_ch(DRV_CH1, in1);
        }
    }
    return err;
}
