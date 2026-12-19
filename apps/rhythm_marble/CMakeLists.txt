cmake_minimum_required(VERSION 3.16)
# The BSP, ESP-Iris and the Mosaico CMake tooling live in the workspace's
# submodule/ tree, not in this repository. Probe the documented layout first
# (workspace/projects/<repo>/apps/<app>, four levels up), then a checkout one
# level shallower, and finally an explicit root so this repository can be
# checked out anywhere:
#   MOSAICO_SUBMODULE_ROOT=<workspace>/submodule
set(MOSAICO_SUBMODULE_ROOT "" CACHE PATH
    "Workspace submodule/ root holding esp-mosaico-utils and esp-mosaico-bsp")
if(NOT MOSAICO_SUBMODULE_ROOT AND DEFINED ENV{MOSAICO_SUBMODULE_ROOT})
    set(MOSAICO_SUBMODULE_ROOT "$ENV{MOSAICO_SUBMODULE_ROOT}")
endif()
if(NOT MOSAICO_SUBMODULE_ROOT)
    foreach(candidate
            "${CMAKE_CURRENT_LIST_DIR}/../../../../submodule"
            "${CMAKE_CURRENT_LIST_DIR}/../../../submodule"
            "${CMAKE_CURRENT_LIST_DIR}/../../submodule")
        if(EXISTS "${candidate}/esp-mosaico-utils/mosaico-tools/cmake" AND
           EXISTS "${candidate}/esp-mosaico-bsp/components/esp-mosaico-bsp")
            set(MOSAICO_SUBMODULE_ROOT "${candidate}")
            break()
        endif()
    endforeach()
endif()
if(NOT MOSAICO_SUBMODULE_ROOT)
    message(FATAL_ERROR
        "Mosaico workspace not found: check this app out under "
        "<workspace>/projects/<repo>/apps/<app>, or set MOSAICO_SUBMODULE_ROOT "
        "to the workspace's submodule/ directory.")
endif()
set(MOSAICO_UTILS_ROOT "${MOSAICO_SUBMODULE_ROOT}/esp-mosaico-utils")
set(MOSAICO_BSP_ROOT "${MOSAICO_SUBMODULE_ROOT}/esp-mosaico-bsp")
if(NOT SDKCONFIG)
    set(SDKCONFIG "${CMAKE_BINARY_DIR}/sdkconfig")
endif()
if(NOT SDKCONFIG_DEFAULTS)
    set(SDKCONFIG_DEFAULTS "sdkconfig.defaults;sdkconfig.application.defaults")
endif()
include("${MOSAICO_UTILS_ROOT}/mosaico-tools/cmake/gsp_compiler.cmake")
# The BSP and ESP-Iris are workspace components, not registry packages: hand
# their directories to the build directly. Their own manifests still pull the
# registry dependencies (codec, panel, touch, ...). Only the two components this
# app uses: the BSP directory also holds optional modules (camera, ToF, ...)
# whose manifests would pull heavy dependencies that are not built here.
list(APPEND EXTRA_COMPONENT_DIRS
    "${MOSAICO_BSP_ROOT}/components/esp-mosaico-bsp"
    "${MOSAICO_UTILS_ROOT}/ESP-Iris/components/esp_iris"
    "${MOSAICO_UTILS_ROOT}/mosaico-tools/components/esp_mosaico_app_recovery"
    "${MOSAICO_UTILS_ROOT}/mosaico-tools/components/esp_mosaico_gsp_bundle"
    "${MOSAICO_UTILS_ROOT}/mosaico-tools/components/esp_mosaico_gsp_iris")
include("${MOSAICO_UTILS_ROOT}/mosaico-tools/cmake/mosaico_idf_project.cmake")
project(rhythm_marble VERSION 1.0.0)
include("${MOSAICO_UTILS_ROOT}/mosaico-tools/cmake/system_update.cmake")
