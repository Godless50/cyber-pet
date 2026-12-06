# ESP-IDF component registration. Outside ESP-IDF this file does nothing; the host build
# (library + tests) lives in host/CMakeLists.txt.
if(ESP_PLATFORM)
    idf_component_register(
        SRCS "src/cp_ctl_common.c"
             "src/cp_throttle.c"
             "src/cp_steering.c"
             "src/cp_battery.c"
             "src/cp_supervisor.c"
        INCLUDE_DIRS "include"
        REQUIRES cp_proto)
endif()
