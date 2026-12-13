idf_component_register(SRCS "app_rhythm.c" "app_rhythm_model.c"
    INCLUDE_DIRS "include"
    PRIV_REQUIRES log
    REQUIRES esp-gsp)
include("${MOSAICO_UTILS_ROOT}/mosaico-tools/cmake/gsp_bundle.cmake")
mosaico_gsp_add_ui_bundle(${COMPONENT_LIB} "ui/main.json")
