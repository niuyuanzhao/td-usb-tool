# The ESP-IDF project build directory is build.nosync. Never generate in source.
set(profile_generator "${CMAKE_CURRENT_LIST_DIR}/../../tools/gen_profile.py")
set(profile_c "${CMAKE_CURRENT_BINARY_DIR}/profile_image.c")
set(profile_h "${CMAKE_CURRENT_BINARY_DIR}/profile_image.h")
set(profile_img "${CMAKE_CURRENT_BINARY_DIR}/profile.img")

# Registration must precede non-scriptable commands: IDF's early dependency
# expansion stops at idf_component_register(), before normal target creation.
idf_component_register(
    SRCS "td_profile.c" "${profile_c}"
    INCLUDE_DIRS "include"
    PRIV_INCLUDE_DIRS "${CMAKE_CURRENT_BINARY_DIR}"
)

if(NOT DEFINED PYTHON OR "${PYTHON}" STREQUAL "")
    find_package(Python3 REQUIRED COMPONENTS Interpreter)
    set(PYTHON "${Python3_EXECUTABLE}")
endif()

add_custom_command(
    OUTPUT "${profile_c}" "${profile_h}" "${profile_img}"
    COMMAND "${PYTHON}" "${profile_generator}"
            --output "${profile_img}"
            --c-output "${profile_c}"
            --header-output "${profile_h}"
    DEPENDS "${profile_generator}"
    COMMENT "Generating deterministic TDPROFILE FAT12 disk"
    VERBATIM
)

# Explicitly order header generation before compiling either C translation unit.
set_property(SOURCE "td_profile.c" APPEND PROPERTY OBJECT_DEPENDS "${profile_h}")
