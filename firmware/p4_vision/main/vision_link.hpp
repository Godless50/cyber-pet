#pragma once

#include <cstdint>

#include "driver/uart.h"
#include "esp_err.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

#include "core/vision_coordinator.hpp"

namespace cp::vision {

/* UART1 921600 baud link to P4 #2 (Voice): receives CP_MSG_MOOD, sends CP_MSG_FACE @ 20 Hz. */
class VisionLink {
public:
    static constexpr uart_port_t kUart = UART_NUM_1;
    static constexpr int kBaudRate = 921600;

    esp_err_t init(int tx_gpio, int rx_gpio) noexcept;
    void poll_rx(VisionCoordinator &coord, SemaphoreHandle_t mutex) noexcept;
    void send_face(VisionCoordinator &coord, uint8_t face_count, const FaceDetection &primary,
                   SemaphoreHandle_t mutex) noexcept;

private:
    cp_parser_t parser_{};
    bool ready_ = false;
};

} // namespace cp::vision
