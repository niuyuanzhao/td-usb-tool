# Pure C (standard headers only): the same td_hid.c and td_hogp.c build in the host tests (tests/run.sh).
idf_component_register(
    SRCS "td_hid.c" "td_hogp.c"
    INCLUDE_DIRS "include"
)
