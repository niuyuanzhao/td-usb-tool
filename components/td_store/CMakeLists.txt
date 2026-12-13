idf_component_register(
    SRCS "td_store.c" "td_fm.c" "td_extents.c" "td_media.c" "td_readahead.c" "fatfs/ff.c" "fatfs/ffunicode.c"
    INCLUDE_DIRS "include"
    PRIV_INCLUDE_DIRS "fatfs"
    REQUIRES esp_common td_board
    PRIV_REQUIRES json mbedtls esp_timer
)

# The recovery build (-DTD_RECOVERY_ONLY=ON, tools/build_recovery.sh) compiles FatFs read-only (fatfs/ffconf.h),
# td_store without disk_write and td_fm with its RAM-only helpers only, exactly as main and td_board learn it.
if(TD_RECOVERY_ONLY)
    target_compile_definitions(${COMPONENT_LIB} PRIVATE TD_RECOVERY_ONLY=1)
endif()

# Only selected explicitly with -DTD_PROFILE_SEED=ON in a separate build directory.
if(TD_PROFILE_SEED)
    target_compile_definitions(${COMPONENT_LIB} PRIVATE TD_PROFILE_SEED=1)
    idf_component_get_property(board_lib td_board COMPONENT_LIB)
    target_compile_definitions(${board_lib} PRIVATE TD_PROFILE_SEED=1)
    # A build step, not a configure-time one: regenerated whenever a generator or a demo package changes.
    set(tools "${CMAKE_CURRENT_LIST_DIR}/../../tools")
    file(GLOB seed_inputs "${CMAKE_CURRENT_LIST_DIR}/../../examples/profiles/*/*")
    # Every file of the card trees make_seed.py seeds (TREES): the answer-set samples and their test versions, and the
    # HID script samples, and the previous versions of seeded files (tools/seed_previous, make_seed.py PREVIOUS);
    # CONFIGURE_DEPENDS so an added or removed file re-globs.
    file(GLOB_RECURSE seed_trees CONFIGURE_DEPENDS "${CMAKE_CURRENT_LIST_DIR}/../../examples/answers/*"
         "${CMAKE_CURRENT_LIST_DIR}/../../tests/answers/*" "${CMAKE_CURRENT_LIST_DIR}/../../examples/scripts/*"
         "${tools}/seed_previous/*")
    add_custom_command(OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/seed_blobs.h"
        COMMAND "${PYTHON}" "${tools}/make_seed.py" --output "${CMAKE_CURRENT_BINARY_DIR}/seed_blobs.h"
        DEPENDS "${tools}/make_seed.py" "${tools}/make_samples.py" "${tools}/pack_profile.py"
                "${tools}/gen_profile.py" ${seed_inputs} ${seed_trees}
        VERBATIM)
    add_custom_target(td_seed_blobs DEPENDS "${CMAKE_CURRENT_BINARY_DIR}/seed_blobs.h")
    add_dependencies(${COMPONENT_LIB} td_seed_blobs)
    target_include_directories(${COMPONENT_LIB} PRIVATE "${CMAKE_CURRENT_BINARY_DIR}")
endif()

target_compile_options(${COMPONENT_LIB} PRIVATE -fstack-usage)
