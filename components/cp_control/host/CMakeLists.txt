# Host build of cp_control + tests (gcc/clang, no downloads).
#   cmake -S components/cp_control/host -B <builddir> && cmake --build <builddir> && ctest --test-dir <builddir>
cmake_minimum_required(VERSION 3.16)
project(cp_control_host C)

set(CMAKE_C_STANDARD 99)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS OFF)

option(CP_SANITIZE "Build with AddressSanitizer + UndefinedBehaviorSanitizer" ON)

set(CP_CONTROL_DIR ${CMAKE_CURRENT_SOURCE_DIR}/..)
set(CP_PROTO_DIR ${CMAKE_CURRENT_SOURCE_DIR}/../../cp_proto)

set(CP_WARN -Wall -Wextra -Werror -Wshadow -Wconversion -Wno-sign-conversion -Wdouble-promotion
            -Wstrict-prototypes -Wmissing-prototypes)
if(CP_SANITIZE)
    set(CP_SAN -fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer)
endif()

add_library(cp_control_host STATIC
    ${CP_CONTROL_DIR}/src/cp_ctl_common.c
    ${CP_CONTROL_DIR}/src/cp_throttle.c
    ${CP_CONTROL_DIR}/src/cp_steering.c
    ${CP_CONTROL_DIR}/src/cp_battery.c
    ${CP_CONTROL_DIR}/src/cp_supervisor.c)
target_include_directories(cp_control_host PUBLIC ${CP_CONTROL_DIR}/include)
target_compile_options(cp_control_host PRIVATE ${CP_WARN} -pedantic ${CP_SAN})
target_link_options(cp_control_host PUBLIC ${CP_SAN})

# cp_proto is owned by its own component; build it with its own (strict, but not -Wconversion) flags.
add_library(cp_proto_for_control STATIC ${CP_PROTO_DIR}/src/cp_proto.c)
target_include_directories(cp_proto_for_control PUBLIC ${CP_PROTO_DIR}/include)
target_compile_options(cp_proto_for_control PRIVATE -Wall -Wextra -Werror -pedantic ${CP_SAN})
target_link_libraries(cp_control_host PUBLIC cp_proto_for_control)

enable_testing()
foreach(t test_throttle test_steering test_battery test_supervisor)
    add_executable(${t} ${t}.c sim_plant.c)
    target_compile_options(${t} PRIVATE ${CP_WARN} ${CP_SAN})
    target_link_libraries(${t} PRIVATE cp_control_host)
    add_test(NAME ${t} COMMAND ${t})
endforeach()
