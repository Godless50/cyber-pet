# ESP-IDF glue for cp_harness: cph_transport_t on esp_http_client and cph_stream_t on esp-tls (both with
# the certificate bundle), RNG on esp_fill_random. Only bundled IDF components (no managed components).
idf_component_register(
    SRCS "src/cph_esp_transport.c"
         "src/cph_esp_stream.c"
    INCLUDE_DIRS "include"
    REQUIRES cp_harness esp_http_client esp-tls
    PRIV_REQUIRES mbedtls esp_timer esp_hw_support log)
target_compile_options(${COMPONENT_LIB} PRIVATE -Wall -Wextra -Werror -Wshadow -Wconversion
                       -Wno-sign-conversion -Wstrict-prototypes -Wmissing-prototypes)
