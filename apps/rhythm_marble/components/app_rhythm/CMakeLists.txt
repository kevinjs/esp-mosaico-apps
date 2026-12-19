idf_component_register(SRCS "app_rhythm.c" "app_rhythm_model.c" "app_rhythm_text.c"
    INCLUDE_DIRS "include"
    PRIV_REQUIRES log espressif__freetype freertos heap
    REQUIRES esp-gsp
    EMBED_FILES "assets/font-cjk.ttf")
include("${MOSAICO_UTILS_ROOT}/mosaico-tools/cmake/gsp_bundle.cmake")
mosaico_gsp_add_ui_bundle(${COMPONENT_LIB} "ui/main.json")
