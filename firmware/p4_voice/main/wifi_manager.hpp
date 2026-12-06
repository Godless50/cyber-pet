#pragma once

#include <atomic>
#include <cstdint>
#include <string_view>

#include "esp_err.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"

namespace cp::voice {

/*
 * Manages Wi-Fi STA connectivity on ESP32-P4 via ESP32-C6 co-processor (esp_wifi_remote + esp_hosted)
 * and SNTP wall-clock sync for daily rhythm & context timestamps.
 */
class WifiManager {
public:
    WifiManager() = default;
    ~WifiManager() = default;

    WifiManager(const WifiManager &) = delete;
    WifiManager &operator=(const WifiManager &) = delete;

    esp_err_t init_and_connect(std::string_view ssid, std::string_view password,
                               std::string_view tz_posix) noexcept;

    [[nodiscard]] bool is_connected() const noexcept { return connected_.load(std::memory_order_acquire); }
    [[nodiscard]] bool wait_connected(uint32_t timeout_ms) const noexcept;

    /* Returns current local (hour, minute) if SNTP synced, else hour = -1. */
    void get_local_time(int8_t &hour, int8_t &minute) const noexcept;

private:
    static void wifi_event_handler(void *arg, esp_event_base_t base, int32_t id, void *data) noexcept;

    EventGroupHandle_t events_ = nullptr;
    std::atomic<bool> connected_{false};
    bool sntp_started_ = false;
};

} // namespace cp::voice
