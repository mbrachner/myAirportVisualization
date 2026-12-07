# The globe app. It is built as a subdirectory of the Cesium Native source tree
# (see build.sh), so that it shares Cesium Native's vcpkg dependencies and its
# Emscripten compile and link flags.

if(NOT CESIUM_TARGET_WASM)
  message(FATAL_ERROR "cesium-native-globe must be built with the Emscripten toolchain (emcmake).")
endif()

add_executable(cesium-native-globe src/main.cpp)

target_compile_features(cesium-native-globe PRIVATE cxx_std_20)

target_link_libraries(cesium-native-globe
  PRIVATE
    Cesium3DTilesSelection
    CesiumRasterOverlays
    CesiumGltfContent
    CesiumGltf
    CesiumGeospatial
    CesiumAsync
    CesiumUtility
)

set(GLOBE_SHELL "${CMAKE_CURRENT_SOURCE_DIR}/web/shell.html")

target_link_options(cesium-native-globe
  PRIVATE
    "SHELL:-sFETCH=1"
    "SHELL:-sMIN_WEBGL_VERSION=2"
    "SHELL:-sMAX_WEBGL_VERSION=2"
    "SHELL:-sENVIRONMENT=web"
    "SHELL:-sEXPORTED_RUNTIME_METHODS=ccall"
    "SHELL:-sEXPORTED_FUNCTIONS=_main,_globe_fly_to,_globe_set_imagery,_globe_zoom,_globe_set_max_sse"
    "SHELL:--shell-file ${GLOBE_SHELL}"
    # Keep function names so errors in the browser console have a readable
    # stack, and check for stack overflows and other runtime errors.
    "--profiling-funcs"
    "SHELL:-sASSERTIONS=1"
    "SHELL:-sSTACK_OVERFLOW_CHECK=2"
)

set_target_properties(cesium-native-globe PROPERTIES
  OUTPUT_NAME index
  SUFFIX ".html"
  LINK_DEPENDS "${GLOBE_SHELL}"
)
