# cph_cli: host tool to try real LLM providers through the CyberPet harness core (Linux / macOS / WSL).
#   cmake -S tools/cph_cli -B build/cph_cli && cmake --build build/cph_cli
cmake_minimum_required(VERSION 3.16)
project(cph_cli C)

set(CMAKE_C_STANDARD 99)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS OFF)

option(CPH_CLI_SANITIZE "Build with AddressSanitizer + UndefinedBehaviorSanitizer" OFF)

set(REPO ${CMAKE_CURRENT_SOURCE_DIR}/../..)
set(CPH_DIR ${REPO}/components/cp_harness)

set(WARN -Wall -Wextra -Werror -Wshadow -Wconversion -Wno-sign-conversion -Wdouble-promotion
         -Wstrict-prototypes -Wmissing-prototypes -pedantic)
if(CPH_CLI_SANITIZE)
    set(SAN -fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer)
endif()

add_library(cph_cli_cjson STATIC ${REPO}/third_party/cjson/cJSON.c)
target_include_directories(cph_cli_cjson PUBLIC ${REPO}/third_party/cjson)
target_compile_options(cph_cli_cjson PRIVATE -Wall -Wextra -Werror -pedantic ${SAN})

add_library(cph_cli_core STATIC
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
    ${CPH_DIR}/src/cph_tts_ws.c)
target_include_directories(cph_cli_core PUBLIC ${CPH_DIR}/include PRIVATE ${CPH_DIR}/src ${REPO}/components/cp_proto/include)
target_compile_options(cph_cli_core PRIVATE ${WARN} ${SAN})
target_link_libraries(cph_cli_core PUBLIC cph_cli_cjson)

find_package(OpenSSL REQUIRED)

add_executable(cph_cli src/main.c src/cli_config.c src/curl_transport.c src/ossl_stream.c)
target_compile_options(cph_cli PRIVATE ${WARN} ${SAN})
target_link_libraries(cph_cli PRIVATE cph_cli_core OpenSSL::SSL OpenSSL::Crypto)
target_link_options(cph_cli PRIVATE ${SAN})
