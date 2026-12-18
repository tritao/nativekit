# Both text engines resolve bidirectional text with SheenBidi: Skribidi itself, and the browser canvas engine, which
# lays out each line's runs in visual order from it.
file(GLOB _nkcanvas_vendored "${NKCANVAS_VENDOR_DIR}/sheenbidi/*")
if(NOT _nkcanvas_vendored)
    message(FATAL_ERROR "sheenbidi submodule is missing; run git submodule update --init")
endif()

add_library(nkcanvas_sheenbidi STATIC
    "${NKCANVAS_VENDOR_DIR}/sheenbidi/Source/SheenBidi.c")
target_compile_definitions(nkcanvas_sheenbidi PRIVATE SB_CONFIG_UNITY)
target_include_directories(nkcanvas_sheenbidi
    PUBLIC "$<BUILD_INTERFACE:${NKCANVAS_VENDOR_DIR}/sheenbidi/Headers>"
    PRIVATE "${NKCANVAS_VENDOR_DIR}/sheenbidi/Source")
set_target_properties(nkcanvas_sheenbidi PROPERTIES
    POSITION_INDEPENDENT_CODE YES
    C_VISIBILITY_PRESET hidden)
if(EMSCRIPTEN)
    target_compile_options(nkcanvas_sheenbidi PRIVATE $<$<CONFIG:Release>:-Oz>)
endif()
