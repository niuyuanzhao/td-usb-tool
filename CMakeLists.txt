cmake_minimum_required(VERSION 3.16)
if(NOT EXISTS "${CMAKE_CURRENT_LIST_DIR}/.deps/espressif__tinyusb/CMakeLists.txt")
    message(FATAL_ERROR "TinyUSB (espressif/tinyusb 0.21.0~2) is not linked at .deps/espressif__tinyusb: "
                        "run tools/setup.sh --tinyusb DIR")
endif()
set(EXTRA_COMPONENT_DIRS "${CMAKE_CURRENT_LIST_DIR}/.deps/espressif__tinyusb")
include($ENV{IDF_PATH}/tools/cmake/project.cmake)
set(PROJECT_VER "0.7.0")
project(td_usb_tool)
