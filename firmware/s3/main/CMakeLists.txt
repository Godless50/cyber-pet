idf_component_register(
    SRCS "app_main.c"
         "cp_config.c"
         "cp_control_task.c"
         "cp_hw_esc.c"
         "cp_hw_drv8833.c"
         "cp_hw_adc.c"
         "cp_hw_safe.c"
         "cp_link.c"
         "cp_storage.c"
    INCLUDE_DIRS "."
    REQUIRES cp_control cp_proto esp_driver_rmt esp_driver_ledc esp_driver_gpio esp_driver_uart
             esp_driver_usb_serial_jtag esp_adc nvs_flash esp_timer esp_system esp_ringbuf log hal soc
             esp_rom)

# Firmware version (INFO fw_major/minor/patch).
set(CP_FW_MAJOR 0)
set(CP_FW_MINOR 1)
set(CP_FW_PATCH 0)

# Git short SHA for INFO.git_sha_short: the u32 whose %08x equals the first 8 hex digits of HEAD.
# Evaluated at CMake configure time (re-run "idf.py reconfigure" after a commit); 0 when unknown.
set(CP_GIT_SHA_HEX "")
find_package(Git QUIET)
if(GIT_FOUND)
    execute_process(COMMAND ${GIT_EXECUTABLE} rev-parse HEAD
                    WORKING_DIRECTORY ${CMAKE_CURRENT_LIST_DIR}
                    OUTPUT_VARIABLE CP_GIT_HEAD
                    RESULT_VARIABLE CP_GIT_RESULT
                    ERROR_QUIET OUTPUT_STRIP_TRAILING_WHITESPACE)
    if(CP_GIT_RESULT EQUAL 0 AND CP_GIT_HEAD MATCHES "^[0-9a-fA-F]+$")
        string(LENGTH "${CP_GIT_HEAD}" CP_GIT_LEN)
        if(CP_GIT_LEN GREATER_EQUAL 8)
            string(SUBSTRING "${CP_GIT_HEAD}" 0 8 CP_GIT_SHA_HEX)
        endif()
    endif()
endif()
if(CP_GIT_SHA_HEX STREQUAL "")
    set(CP_GIT_SHA_HEX "00000000")
endif()
message(STATUS "CyberPet S3 firmware ${CP_FW_MAJOR}.${CP_FW_MINOR}.${CP_FW_PATCH}, git ${CP_GIT_SHA_HEX}")

target_compile_definitions(${COMPONENT_LIB} PRIVATE
    CP_FW_MAJOR=${CP_FW_MAJOR}
    CP_FW_MINOR=${CP_FW_MINOR}
    CP_FW_PATCH=${CP_FW_PATCH}
    CP_GIT_SHA=0x${CP_GIT_SHA_HEX}u)

# Panic hook: put the actuator pins into a safe state before the panic handler runs (LEDC is not
# reset by a CPU restart on the S3; see cp_hw_safe.c).
target_link_libraries(${COMPONENT_LIB} INTERFACE "-Wl,--wrap=esp_panic_handler")
