# ESP-IDF glue for cp_harness: cph_stream_t on esp-tls (certificate bundle), cph_transport_t = the
# portable cph_http1 client over that stream, RNG on esp_fill_random. Only bundled IDF components.
idf_component_register(
    SRCS "src/cph_esp_transport.c"
         "src/cph_esp_stream.c"
    INCLUDE_DIRS "include"
    REQUIRES cp_harness esp-tls lwip
    PRIV_REQUIRES mbedtls esp_timer esp_hw_support log freertos)
target_compile_options(${COMPONENT_LIB} PRIVATE -Wall -Wextra -Werror -Wshadow -Wconversion
                       -Wno-sign-conversion -Wstrict-prototypes -Wmissing-prototypes)
