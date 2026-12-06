#include "nvs_secrets.hpp"

#include <array>
#include <cstring>

#include "esp_log.h"
#include "nvs.h"
#include "nvs_flash.h"
#include "sdkconfig.h"

namespace cp::voice {

namespace {
constexpr const char *kTag = "cp_secrets";

template <std::size_t N>
void load_secret_field(nvs_handle_t handle, const char *nvs_key, const char *kconfig_default,
                       SecretString<N> &dst) noexcept {
    std::array<char, N> tmp{};
    std::size_t len = tmp.size();
    if (handle != 0 && nvs_get_str(handle, nvs_key, tmp.data(), &len) == ESP_OK && len > 1u) {
        dst.set(std::string_view{tmp.data(), len - 1u});
        secure_zero(tmp.data(), tmp.size());
        return;
    }
    secure_zero(tmp.data(), tmp.size());
    if (kconfig_default != nullptr && kconfig_default[0] != '\0') {
        dst.set(kconfig_default);
    }
}
} // namespace

esp_err_t NvsSecretsStore::init() noexcept {
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_LOGW(kTag, "NVS partition truncated or version mismatch, erasing");
        err = nvs_flash_erase();
        if (err != ESP_OK) {
            return err;
        }
        err = nvs_flash_init();
    }
    return err;
}

esp_err_t NvsSecretsStore::load(VoiceSecrets &out) const noexcept {
    nvs_handle_t handle = 0;
    const esp_err_t open_err = nvs_open(kNamespace, NVS_READONLY, &handle);
    if (open_err != ESP_OK && open_err != ESP_ERR_NVS_NOT_FOUND) {
        return open_err;
    }

    load_secret_field(handle, "ds_key", CONFIG_CP_LLM_DEEPSEEK_API_KEY, out.deepseek_api_key);
    load_secret_field(handle, "ds_url", CONFIG_CP_LLM_DEEPSEEK_BASE_URL, out.deepseek_base_url);
    load_secret_field(handle, "ds_model", CONFIG_CP_LLM_DEEPSEEK_MODEL, out.deepseek_model);

#ifdef CONFIG_CP_LLM_FALLBACK_ANTHROPIC
    out.enable_anthropic_fallback = true;
    load_secret_field(handle, "ant_key", CONFIG_CP_LLM_ANTHROPIC_API_KEY, out.anthropic_api_key);
    load_secret_field(handle, "ant_url", CONFIG_CP_LLM_ANTHROPIC_BASE_URL, out.anthropic_base_url);
    load_secret_field(handle, "ant_model", CONFIG_CP_LLM_ANTHROPIC_MODEL, out.anthropic_model);
#else
    out.enable_anthropic_fallback = false;
#endif

    load_secret_field(handle, "stt_url", CONFIG_CP_STT_BASE_URL, out.stt_base_url);
    load_secret_field(handle, "dg_key", CONFIG_CP_STT_DEEPGRAM_API_KEY, out.deepgram_api_key);
    load_secret_field(handle, "sp_key", CONFIG_CP_TTS_SPEECHIFY_API_KEY, out.speechify_api_key);
    load_secret_field(handle, "sp_voice", CONFIG_CP_TTS_SPEECHIFY_VOICE_ID, out.speechify_voice_id);
    load_secret_field(handle, "sp_model", CONFIG_CP_TTS_SPEECHIFY_MODEL, out.speechify_model);
    load_secret_field(handle, "sp_lang", CONFIG_CP_TTS_SPEECHIFY_LANGUAGE, out.speechify_language);
    load_secret_field(handle, "wifi_ssid", CONFIG_CP_WIFI_SSID, out.wifi_ssid);
    load_secret_field(handle, "wifi_pass", CONFIG_CP_WIFI_PASSWORD, out.wifi_password);

    out.deepseek_timeout_ms = static_cast<uint32_t>(CONFIG_CP_LLM_DEEPSEEK_TIMEOUT_MS);
    out.deepseek_max_tokens = static_cast<uint32_t>(CONFIG_CP_LLM_DEEPSEEK_MAX_TOKENS);
    out.total_deadline_ms = static_cast<uint32_t>(CONFIG_CP_LLM_TOTAL_DEADLINE_MS);
    out.turn_deadline_ms = static_cast<uint32_t>(CONFIG_CP_TURN_DEADLINE_MS);
#ifdef CONFIG_CP_LLM_STREAM_ENABLE
    out.stream_llm = true;
#else
    out.stream_llm = false;
#endif
#ifdef CONFIG_CP_STT_LIVE_WS_ENABLE
    out.live_stt_ws = true;
#else
    out.live_stt_ws = false;
#endif


    if (handle != 0) {
        nvs_close(handle);
    }

    ESP_LOGI(kTag, "Config loaded: deepseek=%s (model=%s), deepgram=%s, speechify=%s, wifi=%s",
             out.deepseek_api_key.empty() ? "MISSING" : "SET",
             out.deepseek_model.c_str(),
             out.deepgram_api_key.empty() ? "MISSING" : "SET",
             out.speechify_api_key.empty() ? "MISSING" : "SET",
             out.wifi_ssid.empty() ? "UNSET" : "SET");
    return ESP_OK;
}

esp_err_t NvsSecretsStore::save_value(const char *nvs_key, std::string_view value) noexcept {
    if (nvs_key == nullptr || nvs_key[0] == '\0' || value.size() >= 127u) {
        return ESP_ERR_INVALID_ARG;
    }
    nvs_handle_t handle = 0;
    esp_err_t err = nvs_open(kNamespace, NVS_READWRITE, &handle);
    if (err != ESP_OK) {
        return err;
    }
    std::array<char, 128> tmp{};
    if (!value.empty()) {
        std::memcpy(tmp.data(), value.data(), value.size());
    }
    tmp[value.size()] = '\0';
    err = nvs_set_str(handle, nvs_key, tmp.data());
    secure_zero(tmp.data(), tmp.size());
    if (err == ESP_OK) {
        err = nvs_commit(handle);
    }
    nvs_close(handle);
    return err;
}

esp_err_t NvsSecretsStore::erase_all() noexcept {
    nvs_handle_t handle = 0;
    esp_err_t err = nvs_open(kNamespace, NVS_READWRITE, &handle);
    if (err != ESP_OK) {
        return err;
    }
    err = nvs_erase_all(handle);
    if (err == ESP_OK) {
        err = nvs_commit(handle);
    }
    nvs_close(handle);
    return err;
}

} // namespace cp::voice
