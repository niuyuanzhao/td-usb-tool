# Without Bluetooth in sdkconfig (recovery and seed images) only the pure framing, peer, and policy helpers are built.
set(srcs "td_ble_frame.c" "td_ble_peers.c" "td_ble_hid_policy.c")
if(CONFIG_BT_NIMBLE_ENABLED)
    list(APPEND srcs "td_ble.c" "td_ble_hid.c")
endif()
idf_component_register(
    SRCS ${srcs}
    INCLUDE_DIRS "include"
    REQUIRES esp_common td_hid
    PRIV_REQUIRES bt nvs_flash esp_hw_support freertos
)

target_compile_options(${COMPONENT_LIB} PRIVATE -fstack-usage)
