idf_component_register(SRCS "build_check_main.c"
                       PRIV_REQUIRES cp_harness cp_harness_esp)
target_compile_options(${COMPONENT_LIB} PRIVATE -Wall -Wextra -Werror -Wshadow)
