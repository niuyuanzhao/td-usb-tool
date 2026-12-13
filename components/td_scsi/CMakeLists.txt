idf_component_register(
    SRCS "td_cdframe.c" "td_disc.c" "td_scsi.c" "td_scsi_mmc.c" "td_bot.c" "td_trace.c"
    INCLUDE_DIRS "include"
)
target_compile_options(${COMPONENT_LIB} PRIVATE -fstack-usage)
