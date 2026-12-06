# CyberPet ESP32-P4 #2 "voice and brain" firmware (stage 3).
# ESP-IDF v5.5.x, target esp32p4 (revision v1.3), C++20.
cmake_minimum_required(VERSION 3.16)

set(EXTRA_COMPONENT_DIRS "${CMAKE_CURRENT_LIST_DIR}/../../components")

include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(cyberpet_p4_voice)
