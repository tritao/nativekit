if(NOT TARGET NativeKit::nativekit OR NOT TARGET NativeKit::gpu)
    message(FATAL_ERROR "NativeKit::canvas requires NativeKit::nativekit and NativeKit::gpu")
endif()

set(NKCANVAS_NATIVEKIT_DIR "${PROJECT_SOURCE_DIR}")
if(NOT DEFINED NKCANVAS_VENDOR_DIR)
    set(NKCANVAS_VENDOR_DIR "${CMAKE_CURRENT_SOURCE_DIR}/vendor")
endif()

option(NKCANVAS_ENABLE_SECTION_GC
    "Compile Canvas code into discardable sections and garbage-collect unused sections"
    ON)
option(NKCANVAS_ENABLE_WEB_SIZE_OPTIMIZATION
    "Compile the NativeKit Canvas library for smaller Emscripten Release builds"
    ON)
option(NKCANVAS_ENABLE_RELEASE_RENDER_VERIFICATION
    "Keep native render verification available in Release builds"
    OFF)
option(NKCANVAS_ENABLE_BUDOUX
    "Enable Skribidi's language-specific BudouX word-break models"
    OFF)
option(NKCANVAS_WEB_CANVAS_TEXT
    "Use the browser Canvas 2D text backend instead of Skribidi/HarfBuzz on Emscripten"
    ON)
option(NKCANVAS_EXPORT_INTERNALS
    "Export internal C++ symbols from nativekit_canvas for downstream modules"
    OFF)

if(EMSCRIPTEN AND NKCANVAS_WEB_CANVAS_TEXT)
    set(NKCANVAS_USE_WEB_CANVAS_TEXT TRUE)
else()
    set(NKCANVAS_USE_WEB_CANVAS_TEXT FALSE)
endif()

include(cmake/SheenBidi.cmake)
if(NOT NKCANVAS_USE_WEB_CANVAS_TEXT)
    include(cmake/SkribidiSubmodules.cmake)
endif()
include(cmake/NanoVGSubmodules.cmake)

# The text engine decodes bitmap color glyphs with it, so its own test programs link it too.
add_library(nkcanvas_image_decode STATIC src/image_decode.cpp)
target_compile_features(nkcanvas_image_decode PRIVATE cxx_std_20)
target_include_directories(nkcanvas_image_decode PRIVATE "${NKCANVAS_VENDOR_DIR}/nanovg/src")
set_target_properties(nkcanvas_image_decode PROPERTIES
    POSITION_INDEPENDENT_CODE ON
    CXX_VISIBILITY_PRESET hidden
    VISIBILITY_INLINES_HIDDEN YES)

if(NKCANVAS_USE_WEB_CANVAS_TEXT)
    set(NKCANVAS_TEXT_ENGINE_SOURCES
        "${CMAKE_CURRENT_SOURCE_DIR}/src/platform/wasm/web_canvas_text_engine.cpp")
else()
    set(NKCANVAS_TEXT_ENGINE_SOURCES
        "${CMAKE_CURRENT_SOURCE_DIR}/src/prepare/text_engine.cpp"
        "${CMAKE_CURRENT_SOURCE_DIR}/src/prepare/text_engine_fonts.cpp"
        "${CMAKE_CURRENT_SOURCE_DIR}/src/prepare/text_engine_glyphs.cpp"
        "${CMAKE_CURRENT_SOURCE_DIR}/src/prepare/text_engine_navigation.cpp"
        "${CMAKE_CURRENT_SOURCE_DIR}/src/prepare/system_fonts.cpp")
endif()
list(APPEND NKCANVAS_TEXT_ENGINE_SOURCES "${CMAKE_CURRENT_SOURCE_DIR}/src/prepare/text_runs.cpp")
set(NKCANVAS_RENDERER_SOURCES
    "${CMAKE_CURRENT_SOURCE_DIR}/src/render/canvas_renderer.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/render/canvas_renderer_draw.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/render/canvas_renderer_effects.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/render/canvas_renderer_geometry.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/render/canvas_renderer_glyphs.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/render/canvas_renderer_passes.cpp")

if(UNIX AND NOT APPLE AND NOT ANDROID AND NOT EMSCRIPTEN)
    find_package(PkgConfig QUIET)
    if(PkgConfig_FOUND)
        pkg_check_modules(FONTCONFIG QUIET IMPORTED_TARGET fontconfig)
    endif()
endif()
function(nkcanvas_use_system_fonts target)
    if(TARGET PkgConfig::FONTCONFIG)
        target_link_libraries(${target} PRIVATE PkgConfig::FONTCONFIG)
        target_compile_definitions(${target} PRIVATE NKCANVAS_HAS_FONTCONFIG=1)
    elseif(APPLE)
        target_link_libraries(${target} PRIVATE "-framework CoreText" "-framework CoreFoundation")
    endif()
endfunction()

add_library(nativekit_canvas ${NK_LIBRARY_TYPE}
    src/api.cpp
    src/api_display_list_frame.cpp
    src/api_frame_prepare.cpp
    src/api_render.cpp
    src/api_resources.cpp
    src/api_text.cpp
    src/compositor/compositor.cpp
    src/compositor/render_plan.cpp
    src/display_list/display_list.cpp
    src/prepare/nanovg_path.cpp
    ${NKCANVAS_TEXT_ENGINE_SOURCES}
    src/render/frame_resources.cpp
    src/render/mesh_surface_producer.cpp
    src/render/render_plan_executor.cpp
    src/render/sealed_render_plan.cpp
    ${NKCANVAS_RENDERER_SOURCES})
add_library(NativeKit::canvas ALIAS nativekit_canvas)
target_compile_features(nativekit_canvas PRIVATE cxx_std_20)
set_target_properties(nativekit_canvas PROPERTIES
    EXPORT_NAME canvas
    POSITION_INDEPENDENT_CODE ON
    CXX_VISIBILITY_PRESET hidden
    VISIBILITY_INLINES_HIDDEN YES
    VERSION ${PROJECT_VERSION}
    SOVERSION 0)
if(NKCANVAS_EXPORT_INTERNALS)
    target_compile_definitions(nativekit_canvas PUBLIC NKCANVAS_EXPORT_INTERNALS=1)
endif()
if(EMSCRIPTEN AND NKCANVAS_ENABLE_WEB_SIZE_OPTIMIZATION)
    target_compile_options(nativekit_canvas PRIVATE $<$<CONFIG:Release>:-Oz>)
endif()
if(EMSCRIPTEN)
    target_compile_options(nativekit_canvas PRIVATE -fno-rtti)
endif()
if(NOT NK_BUILD_TESTS AND NOT NKCANVAS_ENABLE_RELEASE_RENDER_VERIFICATION)
    target_compile_definitions(nativekit_canvas PRIVATE $<$<CONFIG:Release>:NKCANVAS_DISABLE_RENDER_VERIFICATION=1>)
endif()
if(NK_ENABLE_NO_EXCEPTIONS)
    target_compile_definitions(nativekit_canvas PRIVATE NK_ENABLE_NO_EXCEPTIONS=1)
    if(MSVC)
        target_compile_options(nativekit_canvas PRIVATE /EHs-c-)
    else()
        target_compile_options(nativekit_canvas PRIVATE -fno-exceptions)
    endif()
endif()
target_include_directories(nativekit_canvas
    PUBLIC
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
        $<BUILD_INTERFACE:${NKCANVAS_NATIVEKIT_DIR}/include>
        $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>
    PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}/src"
        "${NKCANVAS_VENDOR_DIR}/nanovg/src"
        "${NKCANVAS_NATIVEKIT_DIR}/src"
        "${NKCANVAS_NATIVEKIT_DIR}/modules/gpu/src")
target_link_libraries(nativekit_canvas
    PUBLIC NativeKit::gpu
    PRIVATE nkcanvas_nanovg_core nkcanvas_image_decode nkcanvas_sheenbidi)
if(NKCANVAS_USE_WEB_CANVAS_TEXT)
    target_compile_definitions(nativekit_canvas PRIVATE NKCANVAS_WEB_CANVAS_TEXT=1)
else()
    target_link_libraries(nativekit_canvas PRIVATE nkcanvas_skribidi)
endif()
nkcanvas_use_system_fonts(nativekit_canvas)
target_compile_definitions(nativekit_canvas PRIVATE NKCANVAS_BUILDING_LIBRARY)
if(NK_ENABLE_SANITIZERS AND CMAKE_CXX_COMPILER_ID MATCHES "Clang|GNU")
    target_compile_options(nativekit_canvas PRIVATE
        -fsanitize=address,undefined -fno-omit-frame-pointer)
    target_link_options(nativekit_canvas PRIVATE -fsanitize=address,undefined)
endif()

if(NKCANVAS_ENABLE_SECTION_GC AND
   CMAKE_C_COMPILER_ID MATCHES "GNU|Clang|AppleClang" AND
   CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang|AppleClang")
    set(NKCANVAS_SIZE_TARGETS
        nativekit_canvas nkcanvas_nanovg_core nkcanvas_image_decode nkcanvas_sheenbidi)
    if(NOT NKCANVAS_USE_WEB_CANVAS_TEXT)
        list(APPEND NKCANVAS_SIZE_TARGETS harfbuzz nkcanvas_libunibreak nkcanvas_skribidi)
    endif()
    if(TARGET nkcanvas_budouxc)
        list(APPEND NKCANVAS_SIZE_TARGETS nkcanvas_budouxc)
    endif()
    foreach(NKCANVAS_SIZE_TARGET IN LISTS NKCANVAS_SIZE_TARGETS)
        target_compile_options(${NKCANVAS_SIZE_TARGET} PRIVATE
            -ffunction-sections -fdata-sections)
    endforeach()
    if(NK_LIBRARY_TYPE STREQUAL "SHARED" AND NOT APPLE)
        target_link_options(nativekit_canvas PRIVATE -Wl,--gc-sections)
    endif()
endif()

if(EMSCRIPTEN)
    option(NKCANVAS_EMBED_DEFAULT_FONT
        "Embed IBMPlexSans-Regular.ttf into the Emscripten web host"
        ON)
    target_compile_options(nativekit_canvas PRIVATE
        $<$<CONFIG:Release>:-Oz>
        $<$<COMPILE_LANGUAGE:CXX>:-fno-rtti>)
    target_compile_options(nkcanvas_image_decode PRIVATE
        $<$<CONFIG:Release>:-Oz>
        $<$<COMPILE_LANGUAGE:CXX>:-fno-rtti>)
    if(NKCANVAS_EMBED_DEFAULT_FONT)
        if(NOT DEFINED NKCANVAS_DEFAULT_FONT)
            set(NKCANVAS_DEFAULT_FONT "${NKCANVAS_VENDOR_DIR}/skribidi/example/data/IBMPlexSans-Regular.ttf")
        endif()
        if(NOT DEFINED NKCANVAS_DEFAULT_FONT_LICENSE)
            set(NKCANVAS_DEFAULT_FONT_LICENSE "${NKCANVAS_VENDOR_DIR}/skribidi/LICENSE")
        endif()
        target_compile_definitions(nativekit_canvas PRIVATE NKCANVAS_EMBED_DEFAULT_FONT=1)
        target_compile_definitions(nkcanvas_image_decode PRIVATE NKCANVAS_EMBED_DEFAULT_FONT=1)
        if(EXISTS "${NKCANVAS_DEFAULT_FONT}")
            target_link_options(nativekit_canvas INTERFACE
                "--embed-file=${NKCANVAS_DEFAULT_FONT}@/ui/fonts/IBMPlexSans-Regular.ttf")
            set_property(TARGET nativekit_canvas APPEND PROPERTY INTERFACE_LINK_DEPENDS
                "${NKCANVAS_DEFAULT_FONT}")
        endif()
        if(EXISTS "${NKCANVAS_DEFAULT_FONT_LICENSE}")
            target_link_options(nativekit_canvas INTERFACE
                "--embed-file=${NKCANVAS_DEFAULT_FONT_LICENSE}@/ui/fonts/IBM-Plex-OFL.txt")
            set_property(TARGET nativekit_canvas APPEND PROPERTY INTERFACE_LINK_DEPENDS
                "${NKCANVAS_DEFAULT_FONT_LICENSE}")
        endif()
    else()
        target_link_options(nativekit_canvas INTERFACE "-sFILESYSTEM=0")
    endif()
endif()

if(NK_BUILD_TESTS)
    find_program(NKCANVAS_XVFB_RUN xvfb-run)
    add_executable(nativekit_canvas_abi_test tests/abi.c)
    target_compile_definitions(nativekit_canvas_abi_test PRIVATE
        NKCANVAS_TEST_FONT_PATH="${NKCANVAS_VENDOR_DIR}/skribidi/example/data/IBMPlexSans-Regular.ttf")
    target_link_libraries(nativekit_canvas_abi_test PRIVATE NativeKit::canvas)
    add_test(NAME nativekit_canvas_abi COMMAND nativekit_canvas_abi_test)

    add_executable(nativekit_canvas_display_list_test
        tests/display_list.cpp src/display_list/display_list.cpp)
    target_include_directories(nativekit_canvas_display_list_test PRIVATE src)
    add_test(NAME nativekit_canvas_display_list COMMAND nativekit_canvas_display_list_test)

    add_executable(nativekit_canvas_image_pixels_test tests/image_pixels.cpp)
    target_include_directories(nativekit_canvas_image_pixels_test PRIVATE src)
    add_test(NAME nativekit_canvas_image_pixels COMMAND nativekit_canvas_image_pixels_test)

    add_executable(nativekit_canvas_nanovg_recorder_test
        tests/nanovg_recorder.cpp tests/nanovg_recorder_fixture.cpp)
    target_include_directories(nativekit_canvas_nanovg_recorder_test PRIVATE src)
    target_link_libraries(nativekit_canvas_nanovg_recorder_test PRIVATE nkcanvas_nanovg_core)
    add_test(NAME nativekit_canvas_nanovg_recorder COMMAND nativekit_canvas_nanovg_recorder_test)

    add_executable(nativekit_canvas_nanovg_path_test
        tests/nanovg_path.cpp tests/nanovg_recorder_fixture.cpp src/prepare/nanovg_path.cpp)
    target_include_directories(nativekit_canvas_nanovg_path_test PRIVATE src)
    target_link_libraries(nativekit_canvas_nanovg_path_test PRIVATE nkcanvas_nanovg_core)
    add_test(NAME nativekit_canvas_nanovg_path COMMAND nativekit_canvas_nanovg_path_test)

    add_executable(nativekit_canvas_text_engine_test
        tests/text_engine.cpp ${NKCANVAS_TEXT_ENGINE_SOURCES})
    target_include_directories(nativekit_canvas_text_engine_test PRIVATE src)
    target_compile_definitions(nativekit_canvas_text_engine_test PRIVATE
        NKCANVAS_TEST_FONT_PATH="${NKCANVAS_VENDOR_DIR}/skribidi/example/data/IBMPlexSans-Regular.ttf"
        NKCANVAS_TEST_BOLD_FONT_PATH="${NKCANVAS_VENDOR_DIR}/skribidi/example/data/IBMPlexSans-Bold.ttf"
        NKCANVAS_TEST_ITALIC_FONT_PATH="${NKCANVAS_VENDOR_DIR}/skribidi/example/data/IBMPlexSans-Italic.ttf"
        NKCANVAS_TEST_MONO_FONT_PATH="${NKCANVAS_VENDOR_DIR}/skribidi/example/data/IBMPlexMono-Regular.ttf"
        NKCANVAS_TEST_COLOR_FONT_PATH="${NKCANVAS_VENDOR_DIR}/skribidi/example/data/NotoColorEmoji-Regular.ttf"
        NKCANVAS_TEST_BITMAP_EMOJI_FONT_PATH="${CMAKE_CURRENT_SOURCE_DIR}/tests/data/NotoColorEmoji-CBDT-subset.ttf")
    target_link_libraries(nativekit_canvas_text_engine_test PRIVATE nkcanvas_skribidi nkcanvas_sheenbidi nkcanvas_image_decode)
    nkcanvas_use_system_fonts(nativekit_canvas_text_engine_test)
    add_test(NAME nativekit_canvas_text_engine COMMAND nativekit_canvas_text_engine_test)

    # One program checks that both text engines place carets alike: a test natively, a page the web suite opens.
    set(NKCANVAS_CARET_PARITY_FONTS
        IBMPlexSans-Regular.ttf IBMPlexSans-Bold.ttf IBMPlexSans-Italic.ttf IBMPlexSansArabic-Regular.ttf
        IBMPlexSansHebrew-Regular.ttf)
    add_executable(nativekit_canvas_caret_parity tests/text_caret_parity.cpp ${NKCANVAS_TEXT_ENGINE_SOURCES})
    target_include_directories(nativekit_canvas_caret_parity PRIVATE src)
    target_compile_features(nativekit_canvas_caret_parity PRIVATE cxx_std_20)
    if(NKCANVAS_USE_WEB_CANVAS_TEXT)
        target_compile_definitions(nativekit_canvas_caret_parity PRIVATE NKCANVAS_TEST_FONT_DIR="/fonts")
        target_link_libraries(nativekit_canvas_caret_parity PRIVATE nkcanvas_sheenbidi)
        foreach(font IN LISTS NKCANVAS_CARET_PARITY_FONTS)
            target_link_options(nativekit_canvas_caret_parity PRIVATE
                "--embed-file=${NKCANVAS_VENDOR_DIR}/skribidi/example/data/${font}@/fonts/${font}")
        endforeach()
        set_target_properties(nativekit_canvas_caret_parity PROPERTIES SUFFIX ".html")
    elseif(NOT EMSCRIPTEN)
        target_compile_definitions(nativekit_canvas_caret_parity PRIVATE
            NKCANVAS_TEST_FONT_DIR="${NKCANVAS_VENDOR_DIR}/skribidi/example/data")
        target_link_libraries(nativekit_canvas_caret_parity PRIVATE
            nkcanvas_skribidi nkcanvas_sheenbidi nkcanvas_image_decode)
        nkcanvas_use_system_fonts(nativekit_canvas_caret_parity)
        add_test(NAME nativekit_canvas_caret_parity COMMAND nativekit_canvas_caret_parity)
    endif()

    add_executable(nativekit_canvas_system_fonts_test tests/system_fonts.cpp src/prepare/system_fonts.cpp)
    target_include_directories(nativekit_canvas_system_fonts_test PRIVATE src)
    target_compile_definitions(nativekit_canvas_system_fonts_test PRIVATE
        NKCANVAS_TEST_FONT_PATH="${NKCANVAS_VENDOR_DIR}/skribidi/example/data/IBMPlexSans-Regular.ttf"
        NKCANVAS_TEST_MONO_FONT_PATH="${NKCANVAS_VENDOR_DIR}/skribidi/example/data/IBMPlexMono-Regular.ttf")
    target_link_libraries(nativekit_canvas_system_fonts_test PRIVATE nkcanvas_skribidi nkcanvas_sheenbidi)
    nkcanvas_use_system_fonts(nativekit_canvas_system_fonts_test)
    add_test(NAME nativekit_canvas_system_fonts COMMAND nativekit_canvas_system_fonts_test)

    add_executable(nativekit_canvas_compositor_test
        tests/compositor.cpp src/compositor/compositor.cpp src/compositor/render_plan.cpp
        src/display_list/display_list.cpp)
    target_include_directories(nativekit_canvas_compositor_test PRIVATE src)
    add_test(NAME nativekit_canvas_compositor COMMAND nativekit_canvas_compositor_test)

    add_executable(nativekit_canvas_frame_resources_test
        tests/frame_resources.cpp src/display_list/display_list.cpp
        tests/nanovg_recorder_fixture.cpp src/prepare/nanovg_path.cpp src/render/frame_resources.cpp)
    target_include_directories(nativekit_canvas_frame_resources_test PRIVATE
        src "${NKCANVAS_NATIVEKIT_DIR}/include")
    target_link_libraries(nativekit_canvas_frame_resources_test PRIVATE
        nkcanvas_nanovg_core NativeKit::nativekit)
    add_test(NAME nativekit_canvas_frame_resources COMMAND nativekit_canvas_frame_resources_test)

    add_executable(nativekit_canvas_path_cache_retention_test tests/path_cache_retention.cpp)
    target_link_libraries(nativekit_canvas_path_cache_retention_test PRIVATE NativeKit::canvas)
    add_executable(nativekit_canvas_public_renderer_smoke_test tests/public_renderer_smoke.cpp)
    target_compile_definitions(nativekit_canvas_public_renderer_smoke_test PRIVATE
        NKGPU_TESTING=1
        NKCANVAS_TEST_FONT_PATH="${NKCANVAS_VENDOR_DIR}/skribidi/example/data/IBMPlexSans-Regular.ttf")
    target_include_directories(nativekit_canvas_public_renderer_smoke_test PRIVATE
        "${NKCANVAS_NATIVEKIT_DIR}/modules/gpu/src")
    target_link_libraries(nativekit_canvas_public_renderer_smoke_test PRIVATE NativeKit::canvas)
    if(NOT EMSCRIPTEN AND NOT ANDROID)
        find_package(OpenGL QUIET)
        if(TARGET OpenGL::GL)
            target_link_libraries(nativekit_canvas_public_renderer_smoke_test PRIVATE OpenGL::GL)
        endif()
    endif()

    if(NKCANVAS_XVFB_RUN)
        add_test(NAME nativekit_canvas_path_cache_retention
            COMMAND ${NKCANVAS_XVFB_RUN} -a $<TARGET_FILE:nativekit_canvas_path_cache_retention_test>)
        set_tests_properties(nativekit_canvas_path_cache_retention PROPERTIES
            LABELS "graphics;canvas" TIMEOUT 30 ENVIRONMENT "LIBGL_ALWAYS_SOFTWARE=1")
        add_test(NAME nativekit_canvas_public_renderer_smoke
            COMMAND ${NKCANVAS_XVFB_RUN} -a $<TARGET_FILE:nativekit_canvas_public_renderer_smoke_test>)
        add_test(NAME nativekit_canvas_stress
            COMMAND ${NKCANVAS_XVFB_RUN} -a $<TARGET_FILE:nativekit_canvas_public_renderer_smoke_test> --stress)
        set_tests_properties(nativekit_canvas_public_renderer_smoke nativekit_canvas_stress PROPERTIES
            LABELS "graphics;canvas" TIMEOUT 45 ENVIRONMENT "LIBGL_ALWAYS_SOFTWARE=1")
    endif()

    foreach(target IN ITEMS
        nativekit_canvas_display_list_test
        nativekit_canvas_image_pixels_test
        nativekit_canvas_nanovg_recorder_test
        nativekit_canvas_nanovg_path_test
        nativekit_canvas_text_engine_test
        nativekit_canvas_system_fonts_test
        nativekit_canvas_compositor_test
        nativekit_canvas_frame_resources_test
        nativekit_canvas_path_cache_retention_test
        nativekit_canvas_public_renderer_smoke_test)
        if(TARGET ${target})
            target_compile_features(${target} PRIVATE cxx_std_20)
        endif()
    endforeach()
endif()

if(NK_BUILD_EXAMPLES)
    add_executable(nativekit_canvas_c_api examples/canvas_c_api/showcase.cpp)
    set(NKCANVAS_C_API_FONT_PATH
        "${NKCANVAS_VENDOR_DIR}/skribidi/example/data/IBMPlexSans-Regular.ttf")
    target_compile_definitions(nativekit_canvas_c_api PRIVATE
        NKCANVAS_TEST_FONT_PATH="${NKCANVAS_C_API_FONT_PATH}")
    target_link_libraries(nativekit_canvas_c_api PRIVATE NativeKit::canvas NativeKit::nativekit NativeKit::gpu)
    if(NK_BUILD_TESTS AND NKCANVAS_XVFB_RUN)
        add_test(NAME nativekit_canvas_c_api_smoke
            COMMAND ${NKCANVAS_XVFB_RUN} -a $<TARGET_FILE:nativekit_canvas_c_api> --smoke-test)
        # Its frames draw on software GL, which on CI's runners is many times slower than on a desktop.
        set_tests_properties(nativekit_canvas_c_api_smoke PROPERTIES
            LABELS "graphics;canvas;abi" TIMEOUT 60 ENVIRONMENT "LIBGL_ALWAYS_SOFTWARE=1")
    endif()
endif()

if(NOT EMSCRIPTEN)
    install(TARGETS nativekit_canvas EXPORT NativeKitCanvasTargets
        RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
        LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
        ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR})
    if(NK_LIBRARY_TYPE STREQUAL "STATIC")
        set_target_properties(harfbuzz PROPERTIES EXPORT_NAME canvas_harfbuzz)
        set_target_properties(nkcanvas_sheenbidi PROPERTIES EXPORT_NAME canvas_sheenbidi)
        set_target_properties(nkcanvas_libunibreak PROPERTIES EXPORT_NAME canvas_libunibreak)
        if(TARGET nkcanvas_budouxc)
            set_target_properties(nkcanvas_budouxc PROPERTIES EXPORT_NAME canvas_budouxc)
        endif()
        set_target_properties(nkcanvas_skribidi PROPERTIES EXPORT_NAME canvas_skribidi)
        set_target_properties(nkcanvas_nanovg_core PROPERTIES EXPORT_NAME canvas_nanovg_core)
        set_target_properties(nkcanvas_image_decode PROPERTIES EXPORT_NAME canvas_image_decode)
        set(NKCANVAS_INSTALL_TARGETS
            harfbuzz nkcanvas_sheenbidi nkcanvas_libunibreak nkcanvas_skribidi
            nkcanvas_nanovg_core nkcanvas_image_decode)
        if(TARGET nkcanvas_budouxc)
            list(APPEND NKCANVAS_INSTALL_TARGETS nkcanvas_budouxc)
        endif()
        install(TARGETS ${NKCANVAS_INSTALL_TARGETS}
            EXPORT NativeKitCanvasTargets
            ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR})
    endif()
    nk_install_component(Canvas)
    if(NOT NK_LIBRARY_TYPE STREQUAL "SHARED" AND TARGET PkgConfig::FONTCONFIG)
        # A static canvas module carries its Fontconfig link dependency to the consumer.
        file(WRITE "${CMAKE_CURRENT_BINARY_DIR}/NativeKitCanvasDependencies.cmake"
            "include(CMakeFindDependencyMacro)\nfind_dependency(PkgConfig)\npkg_check_modules(FONTCONFIG REQUIRED IMPORTED_TARGET fontconfig)\n")
        install(FILES "${CMAKE_CURRENT_BINARY_DIR}/NativeKitCanvasDependencies.cmake"
            DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/NativeKit)
    endif()
endif()
install(FILES
    include/nativekit_canvas.h
    include/nativekit_canvas_builder.h
    DESTINATION ${CMAKE_INSTALL_INCLUDEDIR})
