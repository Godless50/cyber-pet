#pragma once

#include <cstdint>

#include "driver/uart.h"
#include "esp_err.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#include "core/robot_bridge.hpp"

namespace cp::voice {

/*
 * UART1 (921600 baud) link to ESP32-S3 ("spinal cord") and UART2 (921600 baud) link to P4 #1 (Vision).
 * Sends CP_MSG_HEARTBEAT every 100 ms (ADR-015) and parses incoming TELEMETRY/EVENT frames into RobotBridge.
 */
class S3Link {
public:
    static constexpr uart_port_t kS3Uart = UART_NUM_1;
    static constexpr uart_port_t kVisionUart = UART_NUM_2;
    static constexpr int kBaudRate = 921600;

    esp_err_t init(int s3_tx_gpio, int s3_rx_gpio, int vis_tx_gpio, int vis_rx_gpio) noexcept;

    [[nodiscard]] cph_context_t snapshot_context(int8_t hour, int8_t minute) const noexcept;

    void send_gesture(const cph_motion_step_t &step) noexcept;
    void send_stop(cp_stop_reason_t reason) noexcept;
    void send_mood(cph_mood_t mood, uint8_t r, uint8_t g, uint8_t b) noexcept;

private:
    static void link_task(void *arg) noexcept;
    void run_loop() noexcept;

    mutable SemaphoreHandle_t mutex_ = nullptr;
    RobotBridge bridge_{};
    cp_parser_t parser_{};
    cp_parser_t vis_parser_{};
    bool vision_enabled_ = false;
    TaskHandle_t task_ = nullptr;
};

} // namespace cp::voice
