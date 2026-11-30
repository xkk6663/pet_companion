idf_component_register(
    SRCS "src/static_pool.c"
    INCLUDE_DIRS "include"
    PRIV_REQUIRES log freertos
)

if(CONFIG_MCU_STATIC_POOL_TOTAL)
    target_compile_definitions(${COMPONENT_LIB} PRIVATE
        STATIC_POOL_TOTAL=${CONFIG_MCU_STATIC_POOL_TOTAL})
endif()
