idf_component_register(
    SRCS "td_usb.c" "td_usb_desc.c" "td_usb_guard.c" "td_usb_hid.c"
    INCLUDE_DIRS "include" "tusb"
    REQUIRES freertos td_scsi td_hid
    PRIV_REQUIRES usb esp_hw_support esp_timer td_profile espressif__tinyusb esp_driver_gpio hal
    WHOLE_ARCHIVE
)
idf_component_get_property(tusb_lib espressif__tinyusb COMPONENT_LIB)
target_include_directories(${tusb_lib} PRIVATE "${CMAKE_CURRENT_LIST_DIR}/tusb")

target_compile_options(${COMPONENT_LIB} PRIVATE -fstack-usage)
