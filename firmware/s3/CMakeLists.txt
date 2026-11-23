# CyberPet ESP32-S3 "spinal cord" firmware (stage 1). ESP-IDF v5.5.x, target esp32s3.
cmake_minimum_required(VERSION 3.16)

set(EXTRA_COMPONENT_DIRS "${CMAKE_CURRENT_LIST_DIR}/../../components")
# Only what this firmware needs (keeps the build small and avoids unused networking components).
set(COMPONENTS main)

include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(cyberpet_s3)
