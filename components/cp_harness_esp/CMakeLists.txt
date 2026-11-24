# ESP-IDF glue for cp_harness: cph_transport_t on esp_http_client + esp-tls certificate bundle.
# Only bundled IDF components (no managed components).
idf_component_register(
    SRCS "src/cph_esp_transport.c"
    INCLUDE_DIRS "include"
    REQUIRES cp_harness esp_http_client
    PRIV_REQUIRES esp-tls mbedtls esp_timer log)
target_compile_options(${COMPONENT_LIB} PRIVATE -Wall -Wextra -Werror -Wshadow -Wconversion
                       -Wno-sign-conversion -Wstrict-prototypes -Wmissing-prototypes)
