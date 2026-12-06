#include "servo_sg90.hpp"

#include <algorithm>

#include "driver/ledc.h"
#include "esp_log.h"

namespace cp::vision {

namespace {
constexpr const char *kTag = "cp_sg90";
constexpr uint32_t kPeriodUs = 20000u; // 50 Hz
constexpr uint32_t kMaxDuty = (1u << 14u) - 1u;
} // namespace

esp_err_t ServoSg90::init(int gpio_num) noexcept {
    if (gpio_num < 0) {
        return ESP_OK;
    }
    ledc_timer_config_t tcfg{};
    tcfg.speed_mode = LEDC_LOW_SPEED_MODE;
    tcfg.duty_resolution = LEDC_TIMER_14_BIT;
    tcfg.timer_num = LEDC_TIMER_0;
    tcfg.freq_hz = 50;
    tcfg.clk_cfg = LEDC_AUTO_CLK;
    esp_err_t err = ledc_timer_config(&tcfg);
    if (err != ESP_OK) {
        return err;
    }

    ledc_channel_config_t ccfg{};
    ccfg.gpio_num = gpio_num;
    ccfg.speed_mode = LEDC_LOW_SPEED_MODE;
    ccfg.channel = LEDC_CHANNEL_0;
    ccfg.timer_sel = LEDC_TIMER_0;
    ccfg.duty = (1500u * kMaxDuty) / kPeriodUs;
    err = ledc_channel_config(&ccfg);
    if (err == ESP_OK) {
        ready_ = true;
        ESP_LOGI(kTag, "SG90 camera servo ready on GPIO%d", gpio_num);
    }
    return err;
}

void ServoSg90::set_angle_deg(float angle_deg) noexcept {
    if (!ready_) {
        return;
    }
    const float clamped = std::clamp(angle_deg, -60.0f, 60.0f);
    // Map -60..+60 deg -> 900..2100 us (center 1500 us)
    const uint32_t pulse_us = static_cast<uint32_t>(1500.0f + clamped * 10.0f);
    const uint32_t duty = (pulse_us * kMaxDuty) / kPeriodUs;
    ledc_set_duty(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_0, duty);
    ledc_update_duty(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_0);
}

} // namespace cp::vision
