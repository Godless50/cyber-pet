idf_component_register(
    SRCS
        "src/cp_motion.cpp"
    INCLUDE_DIRS
        "include"
    REQUIRES
        cp_proto
        cp_control
)

target_compile_features(${COMPONENT_LIB} PUBLIC cxx_std_20)
target_compile_options(${COMPONENT_LIB} PRIVATE
    $<$<COMPILE_LANGUAGE:CXX>:-std=gnu++20 -Wall -Wextra -Werror=return-type -fno-exceptions -fno-rtti>
)
