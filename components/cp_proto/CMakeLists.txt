# ESP-IDF component registration. Outside ESP-IDF this file does nothing (use host/CMakeLists.txt).
if(ESP_PLATFORM)
    idf_component_register(SRCS "src/cp_proto.c" INCLUDE_DIRS "include")
endif()
