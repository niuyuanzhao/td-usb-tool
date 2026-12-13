# The tools disk (after the answer disk when that is shown): web/control.html + control.js + README in a FAT12 image, served from flash.
set(tools_c "${CMAKE_CURRENT_BINARY_DIR}/tools_image.c")
set(tools_h "${CMAKE_CURRENT_BINARY_DIR}/tools_image.h")
idf_component_register(SRCS "main.c" "profiles.c" "commands.c" "boot_record.c" "trace_store.c" "answer_store.c"
         "hid_cmd.c" "hid_runner.c" "bt_cmd.c" "buttons.c" "fm_cmd.c" "${tools_c}"
    INCLUDE_DIRS "."
    REQUIRES td_board td_usb td_profile td_store td_answer td_ble td_hid nvs_flash esp_system esp_timer esp_hw_support)
add_custom_command(OUTPUT "${tools_c}" "${tools_h}"
    COMMAND "${PYTHON}" "${CMAKE_CURRENT_LIST_DIR}/../tools/gen_tools.py" --c-output "${tools_c}"
            --header-output "${tools_h}"
    DEPENDS "${CMAKE_CURRENT_LIST_DIR}/../tools/gen_tools.py" "${CMAKE_CURRENT_LIST_DIR}/../tools/gen_profile.py"
            "${CMAKE_CURRENT_LIST_DIR}/../web/control.html" "${CMAKE_CURRENT_LIST_DIR}/../web/control.js"
    VERBATIM)
set_property(SOURCE "main.c" APPEND PROPERTY OBJECT_DEPENDS "${tools_h}")

# The phone control page travels over Bluetooth: web/control.js -> gzip -> base64, regenerated when it changes.
set(page_header "${CMAKE_CURRENT_BINARY_DIR}/page_data.h")
add_custom_command(OUTPUT "${page_header}"
    COMMAND "${PYTHON}" "${CMAKE_CURRENT_LIST_DIR}/../tools/make_page.py" --header "${page_header}"
    DEPENDS "${CMAKE_CURRENT_LIST_DIR}/../web/control.js" "${CMAKE_CURRENT_LIST_DIR}/../tools/make_page.py"
    VERBATIM)
add_custom_target(td_page_data DEPENDS "${page_header}")
add_dependencies(${COMPONENT_LIB} td_page_data)
target_include_directories(${COMPONENT_LIB} PRIVATE "${CMAKE_CURRENT_BINARY_DIR}")

if(TD_PROFILE_SEED)
    target_compile_definitions(${COMPONENT_LIB} PRIVATE TD_PROFILE_SEED=1)
endif()
if(TD_RECOVERY_ONLY)
    target_compile_definitions(${COMPONENT_LIB} PRIVATE TD_RECOVERY_ONLY=1)
endif()

target_compile_options(${COMPONENT_LIB} PRIVATE -fstack-usage)
