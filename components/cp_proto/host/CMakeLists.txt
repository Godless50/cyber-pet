cmake_minimum_required(VERSION 3.10)
project(cp_proto_host C)

set(CMAKE_C_STANDARD 99)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS OFF)

get_filename_component(CP_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/.." ABSOLUTE)

set(CP_FLAGS -std=c99 -Wall -Wextra -Werror -pedantic -fsanitize=address,undefined
             -fno-sanitize-recover=undefined -fno-omit-frame-pointer -g)
set(CP_LINK -fsanitize=address,undefined)

add_library(cp_proto STATIC ${CP_ROOT}/src/cp_proto.c)
target_include_directories(cp_proto PUBLIC ${CP_ROOT}/include)
target_compile_options(cp_proto PRIVATE ${CP_FLAGS})
target_link_options(cp_proto PUBLIC ${CP_LINK})

add_executable(test_cp_proto ${CMAKE_CURRENT_SOURCE_DIR}/test_cp_proto.c)
target_compile_options(test_cp_proto PRIVATE ${CP_FLAGS})
target_link_libraries(test_cp_proto PRIVATE cp_proto)

add_executable(cp_frame_dump ${CP_ROOT}/tools/cp_frame_dump.c)
target_compile_options(cp_frame_dump PRIVATE ${CP_FLAGS})
target_link_libraries(cp_frame_dump PRIVATE cp_proto)

enable_testing()
add_test(NAME test_cp_proto COMMAND test_cp_proto)

# cp_frame_dump golden cross-check (docs/protocol.md section 3).
add_test(NAME cp_frame_dump_golden
    COMMAND ${CMAKE_COMMAND}
        -DDUMP=$<TARGET_FILE:cp_frame_dump>
        -DWORKDIR=${CMAKE_CURRENT_BINARY_DIR}
        -P ${CMAKE_CURRENT_SOURCE_DIR}/dump_golden.cmake)
