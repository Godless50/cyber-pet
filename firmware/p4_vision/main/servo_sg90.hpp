#pragma once

#include "esp_err.h"

namespace cp::vision {

/* LEDC 50 Hz PWM driver for camera pan micro-servo SG90 (-60..+60 deg). */
class ServoSg90 {
public:
    esp_err_t init(int gpio_num) noexcept;
    void set_angle_deg(float angle_deg) noexcept;

private:
    bool ready_ = false;
};

} // namespace cp::vision
