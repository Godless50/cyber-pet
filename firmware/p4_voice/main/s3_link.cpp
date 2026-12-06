#include "s3_link.hpp"

#include <array>

#include "esp_log.h"
#include "esp_timer.h"

namespace cp::voice {

namespace {
constexpr const char *kTag = "cp_s3link";

uint32_t uptime_ms() noexcept {
    return static_cast<uint32_t>(esp_timer_get_time() / 1000LL);
}

esp_err_t configure_uart(uart_port_t port, int tx_gpio, int rx_gpio) noexcept {
    uart_config_t ucfg{};
    ucfg.baud_rate = S3Link::kBaudRate;
    ucfg.data_bits = UART_DATA_8_BITS;
    ucfg.parity = UART_PARITY_DISABLE;
    ucfg.stop_bits = UART_STOP_BITS_1;
    ucfg.flow_ctrl = UART_HW_FLOWCTRL_DISABLE;
    ucfg.source_clk = UART_SCLK_DEFAULT;

    esp_err_t err = uart_driver_install(port, 1024, 512, 0, nullptr, 0);
    if (err != ESP_OK) {
        return err;
    }
    err = uart_param_config(port, &ucfg);
    if (err != ESP_OK) {
        return err;
    }
    return uart_set_pin(port, tx_gpio, rx_gpio, UART_PIN_NO_CHANGE, UART_PIN_NO_CHANGE);
}
} // namespace

esp_err_t S3Link::init(int s3_tx_gpio, int s3_rx_gpio, int vis_tx_gpio, int vis_rx_gpio) noexcept {
    mutex_ = xSemaphoreCreateMutex();
    if (mutex_ == nullptr) {
        return ESP_ERR_NO_MEM;
    }
    bridge_.reset();
    cp_parser_init(&parser_);
    cp_parser_init(&vis_parser_);

    esp_err_t err = configure_uart(kS3Uart, s3_tx_gpio, s3_rx_gpio);
    if (err != ESP_OK) {
        ESP_LOGE(kTag, "UART1 (S3) init failed: %s", esp_err_to_name(err));
        return err;
    }
    if (vis_tx_gpio >= 0 && vis_rx_gpio >= 0) {
        err = configure_uart(kVisionUart, vis_tx_gpio, vis_rx_gpio);
        if (err == ESP_OK) {
            vision_enabled_ = true;
        } else {
            ESP_LOGW(kTag, "UART2 (P4 #1 Vision) init failed: %s (continuing without vision)", esp_err_to_name(err));
        }
    }

    if (xTaskCreate(&S3Link::link_task, "cp_s3link", 4096, this, 6, &task_) != pdPASS) {
        return ESP_ERR_NO_MEM;
    }
    ESP_LOGI(kTag, "UART links started (S3 TX=%d RX=%d, Vision TX=%d RX=%d @ %d baud)",
             s3_tx_gpio, s3_rx_gpio, vis_tx_gpio, vis_rx_gpio, kBaudRate);
    return ESP_OK;
}

void S3Link::link_task(void *arg) noexcept {
    static_cast<S3Link *>(arg)->run_loop();
}

void S3Link::run_loop() noexcept {
    std::array<uint8_t, 128> rx_buf{};
    std::array<uint8_t, CP_MAX_FRAME> tx_buf{};
    uint32_t last_hb_ms = 0u;
    uint32_t last_rx_ms = 0u;

    for (;;) {
        const uint32_t now = uptime_ms();
        if (now - last_hb_ms >= CP_HEARTBEAT_PERIOD_MS) {
            std::size_t flen = 0u;
            xSemaphoreTake(mutex_, portMAX_DELAY);
            flen = bridge_.encode_heartbeat(now, tx_buf);
            xSemaphoreGive(mutex_);
            if (flen > 0u) {
                uart_write_bytes(kS3Uart, tx_buf.data(), flen);
            }
            last_hb_ms = now;
        }

        if (vision_enabled_) {
            const int vn = uart_read_bytes(kVisionUart, rx_buf.data(), rx_buf.size(), 0);
            if (vn > 0) {
                const uint32_t vnow = uptime_ms();
                std::size_t voff = 0u;
                const auto vtot = static_cast<std::size_t>(vn);
                while (voff < vtot) {
                    std::size_t vcons = 0u;
                    cp_frame_t vframe{};
                    if (cp_parser_feed(&vis_parser_, rx_buf.data() + voff, vtot - voff, &vcons, &vframe)) {
                        if (vframe.type == CP_MSG_FACE) {
                            xSemaphoreTake(mutex_, portMAX_DELAY);
                            (void)bridge_.on_face_payload({vframe.payload, vframe.len}, vnow);
                            xSemaphoreGive(mutex_);
                        }
                    }
                    voff += vcons;
                }
            }
        }

        const int n = uart_read_bytes(kS3Uart, rx_buf.data(), rx_buf.size(), pdMS_TO_TICKS(10));
        if (n > 0) {
            last_rx_ms = uptime_ms();
            std::size_t off = 0u;
            const auto total = static_cast<std::size_t>(n);
            while (off < total) {
                std::size_t consumed = 0u;
                cp_frame_t frame{};
                if (cp_parser_feed(&parser_, rx_buf.data() + off, total - off, &consumed, &frame)) {
                    if (frame.type == CP_MSG_TELEMETRY) {
                        cp_telemetry_t tel{};
                        if (cp_telemetry_decode(frame.payload, frame.len, &tel)) {
                            xSemaphoreTake(mutex_, portMAX_DELAY);
                            bridge_.on_telemetry(tel, last_rx_ms);
                            xSemaphoreGive(mutex_);
                        }
                    } else if (frame.type == CP_MSG_EVENT) {
                        cp_event_t ev{};
                        if (cp_event_decode(frame.payload, frame.len, &ev)) {
                            ESP_LOGI(kTag, "S3 EVENT id=%u arg=%ld", ev.event_id, static_cast<long>(ev.arg));
                        }
                    }
                }
                off += consumed;
            }
        } else if (parser_.fill > 0u && (uptime_ms() - last_rx_ms) > CP_PARSER_IDLE_TIMEOUT_MS) {
            cp_frame_t frame{};
            while (cp_parser_flush(&parser_, &frame)) {
                if (frame.type == CP_MSG_TELEMETRY) {
                    cp_telemetry_t tel{};
                    if (cp_telemetry_decode(frame.payload, frame.len, &tel)) {
                        xSemaphoreTake(mutex_, portMAX_DELAY);
                        bridge_.on_telemetry(tel, uptime_ms());
                        xSemaphoreGive(mutex_);
                    }
                }
            }
        }
    }
}

cph_context_t S3Link::snapshot_context(int8_t hour, int8_t minute) const noexcept {
    xSemaphoreTake(mutex_, portMAX_DELAY);
    const cph_context_t ctx = bridge_.build_context(uptime_ms(), hour, minute);
    xSemaphoreGive(mutex_);
    return ctx;
}

void S3Link::send_gesture(const cph_motion_step_t &step) noexcept {
    std::array<uint8_t, CP_MAX_FRAME> frame{};
    xSemaphoreTake(mutex_, portMAX_DELAY);
    const std::size_t n = bridge_.encode_gesture(step, frame);
    xSemaphoreGive(mutex_);
    if (n > 0u) {
        uart_write_bytes(kS3Uart, frame.data(), n);
    }
}

void S3Link::send_stop(cp_stop_reason_t reason) noexcept {
    std::array<uint8_t, CP_MAX_FRAME> frame{};
    xSemaphoreTake(mutex_, portMAX_DELAY);
    const std::size_t n = bridge_.encode_stop(reason, frame);
    xSemaphoreGive(mutex_);
    if (n > 0u) {
        uart_write_bytes(kS3Uart, frame.data(), n);
    }
}

void S3Link::send_mood(cph_mood_t mood, uint8_t r, uint8_t g, uint8_t b) noexcept {
    std::array<uint8_t, CP_MAX_FRAME> frame{};
    xSemaphoreTake(mutex_, portMAX_DELAY);
    const std::size_t n = bridge_.encode_mood(mood, r, g, b, frame);
    xSemaphoreGive(mutex_);
    if (n > 0u) {
        uart_write_bytes(kVisionUart, frame.data(), n);
    }
}

} // namespace cp::voice
