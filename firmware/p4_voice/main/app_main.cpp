#include <cstdio>
#include <cstring>
#include <string_view>

#include "driver/gpio.h"
#include "esp_console.h"
#include "esp_log.h"
#include "esp_psram.h"
#include "esp_system.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "sdkconfig.h"

#include "audio_hal.hpp"
#include "dialog_runner.hpp"
#include "nvs_secrets.hpp"
#include "s3_link.hpp"
#include "wifi_manager.hpp"

namespace {
constexpr const char *kTag = "cp_p4_main";

cp::voice::NvsSecretsStore g_store;
cp::voice::VoiceSecrets g_secrets;
cp::voice::WifiManager g_wifi;
cp::voice::S3Link g_s3;
cp::voice::AudioHal g_audio;
cp::voice::DialogRunner g_dialog;
bool g_audio_ok = false;

int cmd_set_key(int argc, char **argv) {
    if (argc != 3) {
        std::printf("Usage: set-key <deepseek|anthropic|speechify|voice_id|deepgram|stt_url> <value>\n");
        return 1;
    }
    const std::string_view which{argv[1]};
    const char *nvs_key = nullptr;
    if (which == "deepseek") {
        nvs_key = "ds_key";
    } else if (which == "anthropic") {
        nvs_key = "ant_key";
    } else if (which == "speechify") {
        nvs_key = "sp_key";
    } else if (which == "voice_id") {
        nvs_key = "sp_voice";
    } else if (which == "deepgram") {
        nvs_key = "dg_key";
    } else if (which == "stt_url") {
        nvs_key = "stt_url";
    } else {
        std::printf("Unknown key slot '%s'\n", argv[1]);
        return 1;
    }
    const esp_err_t err = g_store.save_value(nvs_key, argv[2]);
    if (err == ESP_OK) {
        std::printf("Saved '%s' to NVS. Run `reboot` to apply.\n", argv[1]);
        return 0;
    }
    std::printf("Failed to save '%s': %s\n", argv[1], esp_err_to_name(err));
    return 1;
}

int cmd_set_wifi(int argc, char **argv) {
    if (argc < 2 || argc > 3) {
        std::printf("Usage: set-wifi <ssid> [password]\n");
        return 1;
    }
    const esp_err_t e1 = g_store.save_value("wifi_ssid", argv[1]);
    const esp_err_t e2 = g_store.save_value("wifi_pass", argc == 3 ? argv[2] : "");
    if (e1 == ESP_OK && e2 == ESP_OK) {
        std::printf("Saved Wi-Fi credentials to NVS. Run `reboot` to connect.\n");
        return 0;
    }
    std::printf("Failed to save Wi-Fi credentials.\n");
    return 1;
}

int cmd_ask(int argc, char **argv) {
    if (argc < 2) {
        std::printf("Usage: ask <text>\n");
        return 1;
    }
    char joined[512]{};
    std::size_t pos = 0u;
    for (int i = 1; i < argc && pos + 2u < sizeof(joined); ++i) {
        if (i > 1) {
            joined[pos++] = ' ';
        }
        const std::size_t n = std::strlen(argv[i]);
        const std::size_t copy = (pos + n < sizeof(joined) - 1u) ? n : (sizeof(joined) - 1u - pos);
        std::memcpy(joined + pos, argv[i], copy);
        pos += copy;
    }
    joined[pos] = '\0';
    g_dialog.ask_text({joined, pos});
    return 0;
}

int cmd_status(int, char **) {
    int8_t h = -1;
    int8_t m = 0;
    g_wifi.get_local_time(h, m);
    const cph_context_t ctx = g_s3.snapshot_context(h, m);
    std::printf("Wi-Fi: %s | Time: %02d:%02d | S3 batt: %d%% | Motion inhibited: %s | Audio: %s | PSRAM: %u KB\n",
                g_wifi.is_connected() ? "UP" : "DOWN",
                static_cast<int>(h), static_cast<int>(m),
                static_cast<int>(ctx.battery_pct),
                ctx.motion_inhibited ? "YES" : "NO",
                g_audio_ok ? "ES8311" : "OFF",
                static_cast<unsigned>(esp_psram_get_size() / 1024u));
    return 0;
}

int cmd_reboot(int, char **) {
    std::printf("Rebooting...\n");
    esp_restart();
    return 0;
}

void start_console() {
    esp_console_repl_t *repl = nullptr;
    esp_console_repl_config_t repl_cfg = ESP_CONSOLE_REPL_CONFIG_DEFAULT();
    repl_cfg.prompt = "cyberpet> ";
    repl_cfg.max_cmdline_length = 512;

    esp_console_dev_uart_config_t uart_cfg = ESP_CONSOLE_DEV_UART_CONFIG_DEFAULT();
    if (esp_console_new_repl_uart(&uart_cfg, &repl_cfg, &repl) != ESP_OK) {
        ESP_LOGW(kTag, "USB-UART console unavailable");
        return;
    }

    const esp_console_cmd_t cmds[] = {
        {"set-key", "Save API key to NVS (deepseek|anthropic|speechify|voice_id|deepgram|stt_url)", nullptr, &cmd_set_key, nullptr},
        {"set-wifi", "Save Wi-Fi SSID & password to NVS", nullptr, &cmd_set_wifi, nullptr},
        {"ask", "Send a text prompt directly to DeepSeek harness", nullptr, &cmd_ask, nullptr},
        {"status", "Print Wi-Fi, S3 telemetry, audio, and PSRAM status", nullptr, &cmd_status, nullptr},
        {"reboot", "Restart ESP32-P4", nullptr, &cmd_reboot, nullptr},
    };
    for (const auto &c : cmds) {
        esp_console_cmd_register(&c);
    }
    esp_console_start_repl(repl);
}
} // namespace

extern "C" void app_main(void) {
    ESP_LOGI(kTag, "CyberPet ESP32-P4 #2 Voice Firmware (Stage 3, C++20) booting...");
    ESP_LOGI(kTag, "PSRAM size: %u KB", static_cast<unsigned>(esp_psram_get_size() / 1024u));

    ESP_ERROR_CHECK(g_store.init());
    ESP_ERROR_CHECK(g_store.load(g_secrets));

    if (g_s3.init(CONFIG_CP_S3_UART_TX_GPIO, CONFIG_CP_S3_UART_RX_GPIO,
                  CONFIG_CP_VISION_UART_TX_GPIO, CONFIG_CP_VISION_UART_RX_GPIO) != ESP_OK) {
        ESP_LOGW(kTag, "S3Link init failed (continuing with motion_inhibited=true)");
    }

    cp::voice::AudioPins pins{};
    pins.i2c_sda = CONFIG_CP_ES8311_I2C_SDA_GPIO;
    pins.i2c_scl = CONFIG_CP_ES8311_I2C_SCL_GPIO;
    pins.i2s_mclk = CONFIG_CP_I2S_MCLK_GPIO;
    pins.i2s_bclk = CONFIG_CP_I2S_BCLK_GPIO;
    pins.i2s_lrck = CONFIG_CP_I2S_LRCK_GPIO;
    pins.i2s_dout = CONFIG_CP_I2S_DOUT_GPIO;
    pins.i2s_din = CONFIG_CP_I2S_DIN_GPIO;
    pins.pa_ctrl = CONFIG_CP_PA_CTRL_GPIO;

    if (g_audio.init(pins, CONFIG_CP_VAD_RMS_THRESHOLD) == ESP_OK) {
        g_audio_ok = true;
    } else {
        ESP_LOGW(kTag, "AudioHal init failed (continuing in text-console mode)");
    }

    ESP_ERROR_CHECK(g_wifi.init_and_connect(g_secrets.wifi_ssid.view(),
                                            g_secrets.wifi_password.view(),
                                            CONFIG_CP_SNTP_TIMEZONE));

    if (g_dialog.init(g_secrets, g_wifi, g_s3, g_audio_ok ? &g_audio : nullptr) == ESP_OK) {
        g_dialog.start_voice_loop();
    }

    start_console();
}
