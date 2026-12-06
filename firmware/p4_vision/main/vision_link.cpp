#include "vision_link.hpp"

#include <array>

#include "esp_log.h"

namespace cp::vision {

namespace {
constexpr const char *kTag = "cp_vislink";
} // namespace

esp_err_t VisionLink::init(int tx_gpio, int rx_gpio) noexcept {
    cp_parser_init(&parser_);
    uart_config_t ucfg{};
    ucfg.baud_rate = kBaudRate;
    ucfg.data_bits = UART_DATA_8_BITS;
    ucfg.parity = UART_PARITY_DISABLE;
    ucfg.stop_bits = UART_STOP_BITS_1;
    ucfg.flow_ctrl = UART_HW_FLOWCTRL_DISABLE;
    ucfg.source_clk = UART_SCLK_DEFAULT;

    esp_err_t err = uart_driver_install(kUart, 512, 512, 0, nullptr, 0);
    if (err != ESP_OK) {
        return err;
    }
    err = uart_param_config(kUart, &ucfg);
    if (err != ESP_OK) {
        return err;
    }
    err = uart_set_pin(kUart, tx_gpio, rx_gpio, UART_PIN_NO_CHANGE, UART_PIN_NO_CHANGE);
    if (err == ESP_OK) {
        ready_ = true;
        ESP_LOGI(kTag, "UART1 Vision<->Voice ready (TX=%d RX=%d @ %d)", tx_gpio, rx_gpio, kBaudRate);
    }
    return err;
}

void VisionLink::poll_rx(VisionCoordinator &coord, SemaphoreHandle_t mutex) noexcept {
    if (!ready_) {
        return;
    }
    std::array<uint8_t, 64> rx{};
    const int n = uart_read_bytes(kUart, rx.data(), rx.size(), 0);
    if (n <= 0) {
        return;
    }
    std::size_t off = 0u;
    const auto total = static_cast<std::size_t>(n);
    while (off < total) {
        std::size_t consumed = 0u;
        cp_frame_t frame{};
        if (cp_parser_feed(&parser_, rx.data() + off, total - off, &consumed, &frame)) {
            if (frame.type == CP_MSG_MOOD) {
                xSemaphoreTake(mutex, portMAX_DELAY);
                coord.on_mood_payload({frame.payload, frame.len});
                xSemaphoreGive(mutex);
            }
        }
        off += consumed;
    }
}

void VisionLink::send_face(VisionCoordinator &coord, uint8_t face_count, const FaceDetection &primary,
                           SemaphoreHandle_t mutex) noexcept {
    if (!ready_) {
        return;
    }
    std::array<uint8_t, CP_MAX_FRAME> frame{};
    xSemaphoreTake(mutex, portMAX_DELAY);
    const std::size_t n = coord.encode_face(face_count, primary, frame);
    xSemaphoreGive(mutex);
    if (n > 0u) {
        uart_write_bytes(kUart, frame.data(), n);
    }
}

} // namespace cp::vision
