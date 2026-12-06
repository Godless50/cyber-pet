idf_component_register(
    SRCS
        "app_main.cpp"
        "display_st7789.cpp"
        "servo_sg90.cpp"
        "vision_link.cpp"
    INCLUDE_DIRS
        "."
        "core"
    REQUIRES
        cp_proto
        cp_harness
        driver
        esp_lcd
        esp_timer
        esp_psram
)

target_compile_features(${COMPONENT_LIB} PUBLIC cxx_std_20)
target_compile_options(${COMPONENT_LIB} PRIVATE
    $<$<COMPILE_LANGUAGE:CXX>:-std=gnu++20 -Wall -Wextra -Werror=return-type -fno-exceptions -fno-rtti>
)
