idf_component_register(
    SRCS
        "app_main.cpp"
        "nvs_secrets.cpp"
        "wifi_manager.cpp"
        "audio_hal.cpp"
        "s3_link.cpp"
        "dialog_runner.cpp"
    INCLUDE_DIRS
        "."
        "core"
    REQUIRES
        cp_proto
        cp_harness
        cp_harness_esp
        cp_agent
        nvs_flash
        esp_wifi
        esp_netif
        esp_event
        esp_timer
        esp_psram
        driver
        esp_codec_dev
        console
)

target_compile_features(${COMPONENT_LIB} PUBLIC cxx_std_20)
target_compile_options(${COMPONENT_LIB} PRIVATE
    $<$<COMPILE_LANGUAGE:CXX>:-std=gnu++20 -Wall -Wextra -Werror=return-type -fno-exceptions -fno-rtti>
)
