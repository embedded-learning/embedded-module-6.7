idf_component_register(SRCS "main.c"
                       PRIV_REQUIRES esp_hw_support esp_system log)

target_compile_options(${COMPONENT_LIB} PRIVATE -Wextra -Wshadow -Wstrict-prototypes)
