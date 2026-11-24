# Host build of cp_harness + tests (gcc/clang, no downloads).
#   cmake -S components/cp_harness/host -B <builddir> && cmake --build <builddir> && ctest --test-dir <builddir>
cmake_minimum_required(VERSION 3.16)
project(cp_harness_host C)

set(CMAKE_C_STANDARD 99)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS OFF)

option(CPH_SANITIZE "Build with AddressSanitizer + UndefinedBehaviorSanitizer" ON)

set(CPH_DIR ${CMAKE_CURRENT_SOURCE_DIR}/..)
set(CPH_REPO ${CMAKE_CURRENT_SOURCE_DIR}/../../..)
set(CPH_CJSON_DIR ${CPH_REPO}/third_party/cjson)
set(CP_PROTO_INC ${CPH_REPO}/components/cp_proto/include)

set(CPH_WARN -Wall -Wextra -Werror -Wshadow -Wconversion -Wno-sign-conversion -Wdouble-promotion
             -Wstrict-prototypes -Wmissing-prototypes -pedantic)
if(CPH_SANITIZE)
    set(CPH_SAN -fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer)
endif()

# Vendored third-party cJSON: built with its own upstream-clean flags (not our -Wconversion set).
add_library(cph_cjson STATIC ${CPH_CJSON_DIR}/cJSON.c)
target_include_directories(cph_cjson PUBLIC ${CPH_CJSON_DIR})
target_compile_options(cph_cjson PRIVATE -Wall -Wextra -Werror -pedantic ${CPH_SAN})
target_link_options(cph_cjson PUBLIC ${CPH_SAN})

add_library(cp_harness_host STATIC
    ${CPH_DIR}/src/cph_util.c
    ${CPH_DIR}/src/cph_utf8.c
    ${CPH_DIR}/src/cph_contract.c
    ${CPH_DIR}/src/cph_prompt.c
    ${CPH_DIR}/src/cph_provider.c
    ${CPH_DIR}/src/cph_adapter_anthropic.c
    ${CPH_DIR}/src/cph_adapter_openai.c
    ${CPH_DIR}/src/cph_harness.c
    ${CPH_DIR}/src/cph_audio.c
    ${CPH_DIR}/src/cph_stt.c
    ${CPH_DIR}/src/cph_tts.c
    ${CPH_DIR}/src/cph_ws.c
    ${CPH_DIR}/src/cph_stt_stream.c
    ${CPH_DIR}/src/cph_dialog.c
    ${CPH_DIR}/src/cph_sse.c
    ${CPH_DIR}/src/cph_speech_stream.c
    ${CPH_DIR}/src/cph_http1.c
    ${CPH_DIR}/src/cph_tts_ws.c
    ${CPH_DIR}/src/cph_conn.c)
target_include_directories(cp_harness_host PUBLIC ${CPH_DIR}/include PRIVATE ${CPH_DIR}/src ${CP_PROTO_INC})
target_compile_options(cp_harness_host PRIVATE ${CPH_WARN} ${CPH_SAN})
target_link_libraries(cp_harness_host PUBLIC cph_cjson)
target_link_options(cp_harness_host PUBLIC ${CPH_SAN})

option(CPH_BUILD_TESTS "Build the host tests" ON)
if(CPH_BUILD_TESTS)
    enable_testing()
    add_library(cph_test_support STATIC fake_transport.c fake_stream.c fake_http.c heap_meter.c)
    target_include_directories(cph_test_support PUBLIC ${CMAKE_CURRENT_SOURCE_DIR} ${CPH_DIR}/src ${CP_PROTO_INC})
    target_compile_options(cph_test_support PRIVATE ${CPH_WARN} ${CPH_SAN})
    target_link_libraries(cph_test_support PUBLIC cp_harness_host)
    foreach(t test_utf8 test_contract test_prompt test_adapters test_harness test_fuzz test_ws test_speech test_stream test_http1 test_integration test_tts_ws test_conn)
        add_executable(${t} ${t}.c)
        target_compile_options(${t} PRIVATE ${CPH_WARN} ${CPH_SAN})
        target_link_libraries(${t} PRIVATE cph_test_support)
        add_test(NAME ${t} COMMAND ${t})
        set_tests_properties(${t} PROPERTIES ENVIRONMENT "ASAN_OPTIONS=detect_leaks=1:abort_on_error=1;UBSAN_OPTIONS=print_stacktrace=1")
    endforeach()

    # Stack bound (review #7): the core sources once more, optimised and without sanitizers, with GCC's
    # per-function stack usage and call graph; stack_check.py fails when one frame exceeds 1024 bytes or an
    # entry point's core chain exceeds 6144 bytes (platform budgets: see README "Стек задачи").
    if(CMAKE_C_COMPILER_ID STREQUAL "GNU" AND CMAKE_C_COMPILER_VERSION VERSION_GREATER_EQUAL 10)
        find_package(Python3 COMPONENTS Interpreter)
        if(Python3_Interpreter_FOUND)
            get_target_property(cph_core_srcs cp_harness_host SOURCES)
            add_library(cph_stack_objs OBJECT ${cph_core_srcs} ${CPH_CJSON_DIR}/cJSON.c)
            target_include_directories(cph_stack_objs PRIVATE ${CPH_DIR}/include ${CPH_DIR}/src ${CP_PROTO_INC}
                                                              ${CPH_CJSON_DIR})
            target_compile_options(cph_stack_objs PRIVATE -O2 -fstack-usage -fcallgraph-info=su)
            add_custom_target(cph_stack_info ALL DEPENDS cph_stack_objs)
            add_test(NAME stack_usage
                     COMMAND ${Python3_EXECUTABLE} -I ${CMAKE_CURRENT_SOURCE_DIR}/stack_check.py
                             ${CMAKE_CURRENT_BINARY_DIR}/CMakeFiles/cph_stack_objs.dir
                             --max-frame 1024 --max-core 6144
                             --stream 6144 --user 512 --clock 64 --rng 256 --alloc 256 --libc 1024)
        endif()
    endif()
endif()
