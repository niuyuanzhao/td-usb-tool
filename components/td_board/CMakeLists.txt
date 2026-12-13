idf_component_register(
    SRCS "td_board.c" "td_st7735.c" "td_sd.c" "fonts/spleen_5x8.c"
    INCLUDE_DIRS "include"
    PRIV_INCLUDE_DIRS "." "fonts"
    REQUIRES esp_common
    PRIV_REQUIRES esp_driver_gpio esp_driver_spi esp_driver_sdmmc sdmmc esp_timer
                  heap esp_hw_support esp_rom log freertos
)

if(TD_RECOVERY_ONLY)
    target_compile_definitions(${COMPONENT_LIB} PRIVATE TD_RECOVERY_ONLY=1)
endif()

target_compile_options(${COMPONENT_LIB} PRIVATE -fstack-usage)
