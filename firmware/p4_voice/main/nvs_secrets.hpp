#pragma once

#include <string_view>

#include "esp_err.h"
#include "core/voice_config.hpp"

namespace cp::voice {

/*
 * Loads and stores API keys and Wi-Fi credentials in NVS namespace "cp_secrets".
 * Priority: NVS value > Kconfig compile-time default.
 * Never logs secret values. Supports runtime provisioning over USB console (`set-key`, `set-wifi`).
 */
class NvsSecretsStore {
public:
    static constexpr const char *kNamespace = "cp_secrets";

    esp_err_t init() noexcept;
    esp_err_t load(VoiceSecrets &out) const noexcept;
    esp_err_t save_value(const char *nvs_key, std::string_view value) noexcept;
    esp_err_t erase_all() noexcept;
};

} // namespace cp::voice
