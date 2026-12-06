#include "wifi_manager.hpp"

#include <cstdlib>
#include <cstring>
#include <ctime>

#include "esp_event.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_sntp.h"
#include "esp_wifi.h"

namespace cp::voice {

namespace {
constexpr const char *kTag = "cp_wifi";
constexpr EventBits_t kConnectedBit = BIT0;
} // namespace

void WifiManager::wifi_event_handler(void *arg, esp_event_base_t base, int32_t id, void *data) noexcept {
    auto *self = static_cast<WifiManager *>(arg);
    if (base == WIFI_EVENT) {
        if (id == WIFI_EVENT_STA_START) {
            esp_wifi_connect();
        } else if (id == WIFI_EVENT_STA_DISCONNECTED) {
            self->connected_.store(false, std::memory_order_release);
            xEventGroupClearBits(self->events_, kConnectedBit);
            ESP_LOGW(kTag, "Wi-Fi disconnected, reconnecting...");
            esp_wifi_connect();
        }
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        const auto *ev = static_cast<const ip_event_got_ip_t *>(data);
        ESP_LOGI(kTag, "Wi-Fi connected, IP=" IPSTR, IP2STR(&ev->ip_info.ip));
        self->connected_.store(true, std::memory_order_release);
        xEventGroupSetBits(self->events_, kConnectedBit);
        if (!self->sntp_started_) {
            esp_sntp_setoperatingmode(ESP_SNTP_OPMODE_POLL);
            esp_sntp_setservername(0, "pool.ntp.org");
            esp_sntp_init();
            self->sntp_started_ = true;
        }
    }
}

esp_err_t WifiManager::init_and_connect(std::string_view ssid, std::string_view password,
                                        std::string_view tz_posix) noexcept {
    if (!tz_posix.empty()) {
        char tz_buf[64]{};
        const std::size_t n = tz_posix.size() < sizeof(tz_buf) - 1u ? tz_posix.size() : sizeof(tz_buf) - 1u;
        std::memcpy(tz_buf, tz_posix.data(), n);
        setenv("TZ", tz_buf, 1);
        tzset();
    }

    events_ = xEventGroupCreate();
    if (events_ == nullptr) {
        return ESP_ERR_NO_MEM;
    }

    esp_err_t err = esp_netif_init();
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        return err;
    }
    err = esp_event_loop_create_default();
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        return err;
    }
    esp_netif_create_default_wifi_sta();

    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    err = esp_wifi_init(&cfg);
    if (err != ESP_OK) {
        ESP_LOGE(kTag, "esp_wifi_init failed (check ESP32-C6 esp_hosted link): %s", esp_err_to_name(err));
        return err;
    }

    ESP_ERROR_CHECK(esp_event_handler_instance_register(WIFI_EVENT, ESP_EVENT_ANY_ID,
                                                        &WifiManager::wifi_event_handler, this, nullptr));
    ESP_ERROR_CHECK(esp_event_handler_instance_register(IP_EVENT, IP_EVENT_STA_GOT_IP,
                                                        &WifiManager::wifi_event_handler, this, nullptr));

    if (ssid.empty()) {
        ESP_LOGW(kTag, "Wi-Fi SSID not configured; run `set-wifi <ssid> <password>` in USB console");
        return ESP_OK;
    }

    wifi_config_t wcfg{};
    const std::size_t sn = ssid.size() < sizeof(wcfg.sta.ssid) - 1u ? ssid.size() : sizeof(wcfg.sta.ssid) - 1u;
    const std::size_t pn = password.size() < sizeof(wcfg.sta.password) - 1u ? password.size() : sizeof(wcfg.sta.password) - 1u;
    std::memcpy(wcfg.sta.ssid, ssid.data(), sn);
    std::memcpy(wcfg.sta.password, password.data(), pn);
    wcfg.sta.threshold.authmode = password.empty() ? WIFI_AUTH_OPEN : WIFI_AUTH_WPA2_PSK;

    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &wcfg));
    ESP_ERROR_CHECK(esp_wifi_start());
    ESP_LOGI(kTag, "Wi-Fi STA started, connecting to SSID '%.*s'", static_cast<int>(sn), ssid.data());
    return ESP_OK;
}

bool WifiManager::wait_connected(uint32_t timeout_ms) const noexcept {
    if (events_ == nullptr) {
        return false;
    }
    const EventBits_t bits =
        xEventGroupWaitBits(events_, kConnectedBit, pdFALSE, pdTRUE, pdMS_TO_TICKS(timeout_ms));
    return (bits & kConnectedBit) != 0u;
}

void WifiManager::get_local_time(int8_t &hour, int8_t &minute) const noexcept {
    std::time_t now = 0;
    std::time(&now);
    // Epoch > 2025-01-01 means SNTP has synced.
    if (now < 1735689600) {
        hour = -1;
        minute = 0;
        return;
    }
    std::tm tm_local{};
    localtime_r(&now, &tm_local);
    hour = static_cast<int8_t>(tm_local.tm_hour);
    minute = static_cast<int8_t>(tm_local.tm_min);
}

} // namespace cp::voice
