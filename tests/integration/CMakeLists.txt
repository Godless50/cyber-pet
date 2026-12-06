# virtual_s3: the real cp_control + cp_proto + the firmware's own config glue, on the host, over a pty.
#   cmake -S tests/integration -B <builddir> && cmake --build <builddir>
# Output: <builddir>/virtual_s3  (test_e2e.py builds it automatically when VIRTUAL_S3 is not set).
cmake_minimum_required(VERSION 3.16)
project(virtual_s3 C)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS OFF)

option(CP_SANITIZE "Build with AddressSanitizer + UndefinedBehaviorSanitizer" ON)

set(REPO ${CMAKE_CURRENT_SOURCE_DIR}/../..)
set(CP_CONTROL_DIR ${REPO}/components/cp_control)
set(CP_PROTO_DIR ${REPO}/components/cp_proto)
set(FW_MAIN_DIR ${REPO}/firmware/s3/main)

find_package(Python3 REQUIRED COMPONENTS Interpreter)

# sdkconfig.h from the Kconfig defaults (what a fresh `idf.py set-target esp32s3` would give).
set(GEN_DIR ${CMAKE_CURRENT_BINARY_DIR}/gen)
file(MAKE_DIRECTORY ${GEN_DIR})
add_custom_command(
    OUTPUT ${GEN_DIR}/sdkconfig.h
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/gen_sdkconfig.py
            ${FW_MAIN_DIR}/Kconfig.projbuild ${GEN_DIR}/sdkconfig.h
    DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/gen_sdkconfig.py ${FW_MAIN_DIR}/Kconfig.projbuild
    COMMENT "Generating sdkconfig.h from Kconfig defaults")
add_custom_target(gen_sdkconfig DEPENDS ${GEN_DIR}/sdkconfig.h)

# Firmware version and git SHA exactly as firmware/s3/main/CMakeLists.txt derives them.
file(STRINGS ${FW_MAIN_DIR}/CMakeLists.txt FW_VER_LINES REGEX "^set\\(CP_FW_(MAJOR|MINOR|PATCH) [0-9]+\\)")
foreach(line IN LISTS FW_VER_LINES)
    string(REGEX MATCH "CP_FW_(MAJOR|MINOR|PATCH) ([0-9]+)" _m "${line}")
    set(CP_FW_${CMAKE_MATCH_1} ${CMAKE_MATCH_2})
endforeach()
set(CP_GIT_SHA_HEX "00000000")
find_package(Git QUIET)
if(GIT_FOUND)
    execute_process(COMMAND ${GIT_EXECUTABLE} rev-parse HEAD WORKING_DIRECTORY ${REPO}
                    OUTPUT_VARIABLE CP_GIT_HEAD RESULT_VARIABLE CP_GIT_RESULT
                    ERROR_QUIET OUTPUT_STRIP_TRAILING_WHITESPACE)
    if(CP_GIT_RESULT EQUAL 0 AND CP_GIT_HEAD MATCHES "^[0-9a-fA-F]+$")
        string(SUBSTRING "${CP_GIT_HEAD}" 0 8 CP_GIT_SHA_HEX)
    endif()
endif()
message(STATUS "virtual_s3: fw ${CP_FW_MAJOR}.${CP_FW_MINOR}.${CP_FW_PATCH}, git ${CP_GIT_SHA_HEX}")

if(CP_SANITIZE)
    set(CP_SAN -fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer)
endif()

add_executable(virtual_s3
    virtual_s3.c
    ${CP_CONTROL_DIR}/src/cp_ctl_common.c
    ${CP_CONTROL_DIR}/src/cp_throttle.c
    ${CP_CONTROL_DIR}/src/cp_steering.c
    ${CP_CONTROL_DIR}/src/cp_battery.c
    ${CP_CONTROL_DIR}/src/cp_supervisor.c
    ${CP_PROTO_DIR}/src/cp_proto.c
    ${CP_CONTROL_DIR}/host/sim_plant.c
    ${FW_MAIN_DIR}/cp_config.c)
add_dependencies(virtual_s3 gen_sdkconfig)
target_include_directories(virtual_s3 PRIVATE
    ${GEN_DIR} ${CP_CONTROL_DIR}/include ${CP_CONTROL_DIR}/host ${CP_PROTO_DIR}/include ${FW_MAIN_DIR})
target_compile_definitions(virtual_s3 PRIVATE
    CP_FW_MAJOR=${CP_FW_MAJOR} CP_FW_MINOR=${CP_FW_MINOR} CP_FW_PATCH=${CP_FW_PATCH}
    CP_GIT_SHA=0x${CP_GIT_SHA_HEX}u)
target_compile_options(virtual_s3 PRIVATE -Wall -Wextra -Werror -pedantic -g ${CP_SAN})
target_link_options(virtual_s3 PRIVATE ${CP_SAN})
