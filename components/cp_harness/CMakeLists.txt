# ESP-IDF component registration. Outside ESP-IDF this file does nothing; the host build
# (library + tests, vendored cJSON from third_party/cjson) lives in host/CMakeLists.txt.
# On ESP-IDF, cJSON comes from the bundled IDF `json` component (same upstream version 1.7.18).
if(ESP_PLATFORM)
    idf_component_register(
        SRCS "src/cph_util.c"
             "src/cph_utf8.c"
             "src/cph_contract.c"
             "src/cph_prompt.c"
             "src/cph_provider.c"
             "src/cph_adapter_anthropic.c"
             "src/cph_adapter_openai.c"
             "src/cph_harness.c"
             "src/cph_audio.c"
             "src/cph_stt.c"
             "src/cph_tts.c"
             "src/cph_ws.c"
             "src/cph_stt_stream.c"
             "src/cph_dialog.c"
             "src/cph_sse.c"
             "src/cph_speech_stream.c"
             "src/cph_http1.c"
             "src/cph_tts_ws.c"
             "src/cph_conn.c"
        INCLUDE_DIRS "include"
        PRIV_INCLUDE_DIRS "src"
        PRIV_REQUIRES json cp_proto)
    # Same strictness as the host build (the core includes no IDF headers).
    target_compile_options(${COMPONENT_LIB} PRIVATE -Wall -Wextra -Werror -Wshadow -Wconversion
                           -Wno-sign-conversion -Wstrict-prototypes -Wmissing-prototypes)
endif()
