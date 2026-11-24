# Build-check app: compiles and links cp_harness + cp_harness_esp for a target (esp32p4, esp32s3).
# Wi-Fi bring-up is out of scope (on the P4 it needs esp_hosted); the app only has to build.
#   idf.py -C components/cp_harness_esp/test_apps/build_check -B <dir> -D SDKCONFIG=<dir>/sdkconfig set-target esp32p4 build
cmake_minimum_required(VERSION 3.16)
set(EXTRA_COMPONENT_DIRS
    "${CMAKE_CURRENT_LIST_DIR}/../../../cp_harness"
    "${CMAKE_CURRENT_LIST_DIR}/../../../cp_harness_esp"
    "${CMAKE_CURRENT_LIST_DIR}/../../../cp_proto")
set(COMPONENTS main)
include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(cph_build_check)
