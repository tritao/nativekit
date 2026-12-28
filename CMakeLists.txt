cmake_minimum_required(VERSION 3.21)

project(nativekit VERSION 0.1.0 LANGUAGES C CXX)

set(NK_VENDOR_DIR "${CMAKE_CURRENT_SOURCE_DIR}/vendor")

# Keep Windows DLLs and the executables that load them together.  Targets are
# declared from several subdirectories, whose default runtime directories would
# otherwise differ and make shared-build tests fail before reaching main().
if(WIN32)
    set(CMAKE_RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
endif()

if(APPLE)
    enable_language(OBJCXX)
endif()

include(GNUInstallDirs)
include(CMakePackageConfigHelpers)

# Tests and examples are NativeKit's own: a project that adds NativeKit as a subdirectory
# builds neither unless it asks for them.
if(PROJECT_IS_TOP_LEVEL)
    include(CTest)
    set(_nk_default_tests ${BUILD_TESTING})
else()
    set(_nk_default_tests OFF)
endif()
option(NK_BUILD_SHARED "Build NativeKit as a shared library" ON)
# Servers and command-line programs exist on desktop systems only; everywhere else the I/O functions
# are in nativekit itself.
if(ANDROID OR EMSCRIPTEN OR CMAKE_SYSTEM_NAME STREQUAL "iOS")
    set(_nk_default_headless OFF)
else()
    set(_nk_default_headless ON)
endif()
option(NK_BUILD_HEADLESS "Build nativekit_io, NativeKit without windows (ADR 0024)" ${_nk_default_headless})
option(NK_BUILD_TESTS "Build NativeKit tests" ${_nk_default_tests})
option(NK_BUILD_EXAMPLES "Build NativeKit examples" ${PROJECT_IS_TOP_LEVEL})
if(NK_BUILD_TESTS AND NOT PROJECT_IS_TOP_LEVEL)
    enable_testing()
endif()
option(NK_BUILD_GPU "Build the experimental GPU graphics module" OFF)
option(NK_BUILD_CANVAS "Build the optional retained 2D, text, and compositing canvas module" OFF)
option(NK_BUILD_CREDENTIALS "Build the optional OS credential-store module" OFF)
option(NK_BUILD_FILESYSTEM "Build the optional root-scoped filesystem module" OFF)
option(NK_BUILD_GPU_BACKEND_MATRIX
    "Enable runtime GLCore/GLES3 Sokol dispatch (desktop Linux only)" OFF)
# STL containers remain in use while this migration is staged. With this option
# enabled, production targets use a fail-fast C ABI: C++ allocation and thread
# failures are not translated because exceptions are disabled. Turn it off for
# the exception-enabled build, whose C boundaries translate bad_alloc and other
# C++ failures to NativeKit results.
option(NK_ENABLE_NO_EXCEPTIONS
    "Compile NativeKit production targets without C++ exception support" ON)
option(NK_BUILD_AUDIO "Build the experimental miniaudio playback module" OFF)
option(NK_TRACE "Compile NativeKit's trace points (see nativekit_trace.h)" ON)
option(NK_AUDIO_WEB_WORKLETS "Use Emscripten AudioWorklets and shared native audio memory" OFF)
if(NK_AUDIO_WEB_WORKLETS)
    add_compile_options(-pthread)
endif()
if(NK_AUDIO_WEB_WORKLETS AND (NOT EMSCRIPTEN OR NOT NK_BUILD_AUDIO))
    message(FATAL_ERROR "NK_AUDIO_WEB_WORKLETS requires Emscripten and NK_BUILD_AUDIO=ON")
endif()
option(NK_ENABLE_SANITIZERS "Enable AddressSanitizer and UndefinedBehaviorSanitizer" OFF)
option(NK_ENABLE_WEBVIEW2 "Enable the Windows WebView2 backend" ON)

if(WIN32)
    set(_nk_default_sokol_backend d3d11)
elseif(APPLE)
    set(_nk_default_sokol_backend metal)
else()
    set(_nk_default_sokol_backend glcore)
endif()
if(ANDROID OR EMSCRIPTEN)
    set(_nk_default_sokol_backend gles3)
endif()
set(NK_SOKOL_BACKEND "${_nk_default_sokol_backend}" CACHE STRING
    "Sokol backend variant for this build (glcore, gles3, d3d11, or metal)")
set_property(CACHE NK_SOKOL_BACKEND PROPERTY STRINGS glcore gles3 d3d11 metal)

if(ANDROID)
    set(NK_BUILD_SHARED ON)
endif()

# The format targets are for working on NativeKit itself: a project that adds it as a subdirectory does not get them, nor
# the recursive glob, which CONFIGURE_DEPENDS would otherwise re-check before every build of that project.
if(PROJECT_IS_TOP_LEVEL)
    find_program(NK_CLANG_FORMAT NAMES clang-format clang-format-20 clang-format-19
        clang-format-18 clang-format-17)
    file(GLOB_RECURSE NK_FORMAT_SOURCES CONFIGURE_DEPENDS
        "${CMAKE_CURRENT_SOURCE_DIR}/examples/*.[ch]"
        "${CMAKE_CURRENT_SOURCE_DIR}/include/*.[ch]"
        "${CMAKE_CURRENT_SOURCE_DIR}/src/*.[ch]"
        "${CMAKE_CURRENT_SOURCE_DIR}/src/*.cc"
        "${CMAKE_CURRENT_SOURCE_DIR}/src/*.cpp"
        "${CMAKE_CURRENT_SOURCE_DIR}/src/*.cxx"
        "${CMAKE_CURRENT_SOURCE_DIR}/src/*.hh"
        "${CMAKE_CURRENT_SOURCE_DIR}/src/*.hpp"
        "${CMAKE_CURRENT_SOURCE_DIR}/src/*.hxx"
        "${CMAKE_CURRENT_SOURCE_DIR}/src/*.m"
        "${CMAKE_CURRENT_SOURCE_DIR}/src/*.mm"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/*.[ch]"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/*.cc"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/*.cpp"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/*.cxx"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/*.hh"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/*.hpp"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/*.hxx"
        "${CMAKE_CURRENT_SOURCE_DIR}/modules/*/examples/*.[ch]"
        "${CMAKE_CURRENT_SOURCE_DIR}/modules/*/include/*.[ch]"
        "${CMAKE_CURRENT_SOURCE_DIR}/modules/*/src/*.[ch]"
        "${CMAKE_CURRENT_SOURCE_DIR}/modules/*/src/*.cpp"
    )
    if(NK_CLANG_FORMAT)
        add_custom_target(format
            COMMAND ${NK_CLANG_FORMAT} -i ${NK_FORMAT_SOURCES}
            COMMENT "Formatting NativeKit sources"
            VERBATIM)
        # ClangFormat reads JavaScript in EM_ASM/EM_JS as C++ and splits `===` and `!==`; the check below catches any
        # embedded script left outside a `// clang-format off` region.
        string(REPLACE ";" "\n" NK_FORMAT_SOURCE_LINES "${NK_FORMAT_SOURCES}")
        file(WRITE "${CMAKE_CURRENT_BINARY_DIR}/format-sources.txt" "${NK_FORMAT_SOURCE_LINES}\n")
        add_custom_target(format-check
            COMMAND ${NK_CLANG_FORMAT} --dry-run --Werror ${NK_FORMAT_SOURCES}
            COMMAND ${CMAKE_COMMAND} -DNK_FORMAT_SOURCE_LIST=${CMAKE_CURRENT_BINARY_DIR}/format-sources.txt
                -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/CheckEmbeddedScript.cmake
            COMMENT "Checking NativeKit source formatting"
            VERBATIM)
    endif()
endif()

set(NK_LIBRARY_TYPE STATIC)
if(NK_BUILD_SHARED AND NOT EMSCRIPTEN)
    set(NK_LIBRARY_TYPE SHARED)
endif()

add_library(nativekit ${NK_LIBRARY_TYPE}
    src/core/accessibility.cpp
    src/core/api.cpp
    src/core/clipboard.cpp
    src/core/error.cpp
    src/core/event_queue.cpp
    src/core/executor.cpp
    src/core/graphics.cpp
    src/core/gamepad.cpp
    src/core/gamepad_mapping.cpp
    src/core/haptics.cpp
    src/core/graphics_image.cpp
    src/core/handle_registry.cpp
    src/core/file_watch.cpp
    src/core/clipboard_watch.cpp
    src/core/input.cpp
    src/core/library.cpp
    src/core/joystick.cpp
    src/core/mobile.cpp
    src/core/menu.cpp
    src/core/menu_backend.cpp
    src/core/tray.cpp
    src/core/monitor.cpp
    src/core/plugin.cpp
    src/core/request.cpp
    src/core/resource.cpp
    src/core/resource_cache.cpp
    src/core/sensor.cpp
    src/core/surface_frame.cpp
    src/core/task.cpp
    src/core/task_backend.cpp
    src/core/worker_pool.cpp
    src/core/system.cpp
    src/core/text_input.cpp
    src/core/thread_name.cpp
    src/core/trace.cpp
    src/core/time.cpp
    src/core/vulkan.cpp
    src/core/worker_pool.cpp
    src/core/window_extensions.cpp
    src/net/net.cpp
    src/transport/transport.cpp
    src/core/pty.cpp
)
add_library(NativeKit::nativekit ALIAS nativekit)

if(UNIX AND NOT APPLE AND NOT ANDROID AND NOT EMSCRIPTEN)
    find_library(NK_UTIL_LIBRARY util)
    if(NK_UTIL_LIBRARY)
        target_link_libraries(nativekit PRIVATE ${NK_UTIL_LIBRARY})
    endif()
endif()

if(EMSCRIPTEN)
    target_link_libraries(nativekit PRIVATE websocket)
endif()

if(NOT ANDROID AND NOT EMSCRIPTEN)
    target_sources(nativekit PRIVATE src/core/resource_io.cpp)
endif()

if(CMAKE_DL_LIBS)
    target_link_libraries(nativekit PRIVATE ${CMAKE_DL_LIBS})
endif()
if(WIN32)
    target_link_libraries(nativekit PRIVATE advapi32)
endif()

target_compile_features(nativekit PRIVATE cxx_std_17)
target_include_directories(nativekit
    PUBLIC
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
        $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>
    PRIVATE src
)
target_compile_definitions(nativekit PRIVATE NK_BUILDING_LIBRARY)
if(NK_TRACE)
    target_compile_definitions(nativekit PRIVATE NK_TRACE_ENABLED=1)
endif()
if(NK_ENABLE_NO_EXCEPTIONS)
    target_compile_definitions(nativekit PRIVATE NK_ENABLE_NO_EXCEPTIONS=1)
endif()
if(NOT NK_BUILD_SHARED OR EMSCRIPTEN)
    target_compile_definitions(nativekit PUBLIC NK_STATIC)
endif()

if(EMSCRIPTEN)
    target_compile_options(nativekit PRIVATE
        $<$<CONFIG:Release>:-Oz>
        $<$<COMPILE_LANGUAGE:CXX>:-fno-rtti>
        -ffunction-sections
        -fdata-sections)
    set(NK_WEB_CANVAS_SELECTOR "#canvas" CACHE STRING
        "CSS selector for the canvas used by NativeKit's browser backend")
    configure_file(src/web/config.h.in
        "${CMAKE_CURRENT_BINARY_DIR}/nativekit_web_config.h" @ONLY)
    target_include_directories(nativekit PRIVATE "${CMAKE_CURRENT_BINARY_DIR}")
    target_compile_definitions(nativekit PRIVATE NK_BACKEND_WEB=1)
    # WebGL2 is part of the first browser backend.  Keep this linker detail on
    # the NativeKit target so consumers inherit it without seeing Emscripten
    # types or headers in the public API.  NativeKit's own JavaScript declares
    # the runtime functions it uses with EM_JS_DEPS; EXPORTED_RUNTIME_METHODS
    # is left to the application, since Emscripten keeps only its last value.
    target_link_options(nativekit INTERFACE "-sUSE_WEBGL2=1")

    set(NK_WASM_HOST_HEAP_LIMIT "134217728" CACHE STRING
        "Exclusive byte limit of NativeKit's bounded WebAssembly host heap")
    if(NOT NK_WASM_HOST_HEAP_LIMIT MATCHES "^[1-9][0-9]*$")
        message(FATAL_ERROR "NK_WASM_HOST_HEAP_LIMIT must be a positive integer byte offset")
    endif()

    # This process-wide allocator belongs to the WebAssembly platform layer,
    # not to any one NativeKit module. Link it once from the final host module
    # when the application partitions linear memory between host and guest
    # (e.g. wasm32). EXCLUDE_FROM_ALL avoids building dlmalloc for host-managed
    # (wasm-gc) hosts that use Emscripten's own native allocator.
    add_library(nativekit_wasm_host_allocator STATIC EXCLUDE_FROM_ALL
        src/wasm/host_allocator.cpp
        src/wasm/host_allocator_wasm.cpp
        src/wasm/host_mspace.c)
    add_library(NativeKit::wasm_host_allocator ALIAS nativekit_wasm_host_allocator)
    target_compile_features(nativekit_wasm_host_allocator PRIVATE cxx_std_17)
    target_include_directories(nativekit_wasm_host_allocator PRIVATE src)
    target_compile_definitions(nativekit_wasm_host_allocator PRIVATE
        NK_WASM_HOST_HEAP_LIMIT=${NK_WASM_HOST_HEAP_LIMIT})
    target_compile_options(nativekit_wasm_host_allocator PRIVATE
        $<$<CONFIG:Release>:-Oz>
        -ffunction-sections
        -fdata-sections
        $<$<COMPILE_LANGUAGE:CXX>:-fno-rtti>)
    if(NK_ENABLE_NO_EXCEPTIONS)
        if(MSVC)
            target_compile_options(nativekit_wasm_host_allocator PRIVATE /EHs-c-)
        else()
            target_compile_options(nativekit_wasm_host_allocator PRIVATE -fno-exceptions)
        endif()
    endif()
    target_link_options(nativekit_wasm_host_allocator INTERFACE "-sMALLOC=none")
    if(NK_AUDIO_WEB_WORKLETS)
        # AudioWorklets share linear memory with the rest of the module, so
        # every object that touches it is built for threads.
        target_compile_options(nativekit PUBLIC -pthread)
        target_compile_options(nativekit_wasm_host_allocator PUBLIC -pthread)
    endif()
endif()

if(UNIX AND NOT APPLE AND NOT ANDROID AND NOT EMSCRIPTEN)
    find_package(PkgConfig QUIET)
    if(PkgConfig_FOUND)
        pkg_check_modules(GTK3 QUIET IMPORTED_TARGET gtk+-3.0)
    endif()
endif()

if(EMSCRIPTEN)
    target_sources(nativekit PRIVATE
        src/web/nativekit_web.cpp
        src/web/host.cpp
        src/core/stub.cpp)
elseif(ANDROID)
    target_sources(nativekit PRIVATE
        src/android/nativekit_android.cpp
        src/core/stub.cpp)
    target_compile_definitions(nativekit PRIVATE NK_BACKEND_ANDROID=1 NK_STUB_ANDROID=1)
    target_link_libraries(nativekit PRIVATE android EGL GLESv2 log)
elseif(WIN32)
    if(NK_ENABLE_WEBVIEW2)
        # The WebView2 SDK header and loader are carried in vendor/webview2 (see its README),
        # so configuring needs no download. nativekit opens the loader at run time.
        set(NK_WEBVIEW2_DIR "${NK_VENDOR_DIR}/webview2")
        target_include_directories(nativekit PRIVATE
            "${CMAKE_CURRENT_SOURCE_DIR}/cmake/compat/webview2")
        target_include_directories(nativekit SYSTEM PRIVATE "${NK_WEBVIEW2_DIR}/include")
        target_compile_definitions(nativekit PRIVATE NK_HAS_WEBVIEW2=1)
        if(CMAKE_GENERATOR_PLATFORM MATCHES "^[Aa][Rr][Mm]64$" OR
           CMAKE_SYSTEM_PROCESSOR MATCHES "^[Aa][Rr][Mm]64$")
            set(NK_WEBVIEW2_ARCH arm64)
        elseif(CMAKE_SIZEOF_VOID_P EQUAL 4)
            set(NK_WEBVIEW2_ARCH x86)
        else()
            set(NK_WEBVIEW2_ARCH x64)
        endif()
        set(NK_WEBVIEW2_LOADER_DLL "${NK_WEBVIEW2_DIR}/${NK_WEBVIEW2_ARCH}/WebView2Loader.dll")
        add_custom_command(TARGET nativekit POST_BUILD
            COMMAND ${CMAKE_COMMAND} -E copy_if_different
                "${NK_WEBVIEW2_LOADER_DLL}" "$<TARGET_FILE_DIR:nativekit>")
    endif()
    target_sources(nativekit PRIVATE
        src/windows/nativekit_win.cpp
        src/windows/nativekit_win_menu.cpp
        src/windows/nativekit_win_accessibility.cpp
        src/windows/nativekit_win_file_watch.cpp
        src/windows/nativekit_win_input_stamps.cpp
        src/windows/nativekit_win_joystick.cpp)
    target_compile_definitions(nativekit PRIVATE NK_BACKEND_WINDOWS=1)
    target_link_libraries(nativekit PRIVATE user32 shell32 ole32 oleaut32 advapi32 imm32
        d3d11 dxgi xinput winmm)
elseif(CMAKE_SYSTEM_NAME STREQUAL "iOS")
    target_sources(nativekit PRIVATE
        src/ios/nativekit_ios.mm
        src/ios/nativekit_ios_sensor.mm
        src/ios/nativekit_ios_joystick.mm
        src/core/stub.cpp)
    target_compile_definitions(nativekit PRIVATE NK_BACKEND_IOS=1)
    set_target_properties(nativekit PROPERTIES
        OBJCXX_STANDARD 17
        OBJCXX_STANDARD_REQUIRED YES
        XCODE_ATTRIBUTE_CLANG_ENABLE_OBJC_ARC YES)
    target_compile_options(nativekit PRIVATE
        $<$<COMPILE_LANGUAGE:OBJCXX>:-fobjc-arc>
        $<$<COMPILE_LANGUAGE:OBJCXX>:-fblocks>)
    target_link_libraries(nativekit PRIVATE
        "-framework Foundation" "-framework UIKit" "-framework CoreGraphics" "-framework CoreMotion"
        "-framework CoreHaptics"
        "-framework Metal" "-framework QuartzCore" "-framework UniformTypeIdentifiers"
        "-framework UserNotifications" "-framework WebKit" "-framework GameController")
elseif(APPLE)
    target_sources(nativekit PRIVATE
        src/macos/nativekit_osx.mm
        src/macos/nativekit_mac_menu.mm
        src/macos/nativekit_mac_tray.mm
        src/macos/nativekit_mac_joystick.mm)
    target_compile_definitions(nativekit PRIVATE NK_BACKEND_MACOS=1)
    set_target_properties(nativekit PROPERTIES
        OBJCXX_STANDARD 17
        OBJCXX_STANDARD_REQUIRED YES)
    target_compile_options(nativekit PRIVATE
        $<$<COMPILE_LANGUAGE:OBJCXX>:-fobjc-arc>
        $<$<COMPILE_LANGUAGE:OBJCXX>:-fblocks>)
    target_link_libraries(nativekit PRIVATE "-framework Cocoa" "-framework Carbon"
        "-framework CoreGraphics" "-framework WebKit"
        "-framework UserNotifications" "-framework UniformTypeIdentifiers"
        "-framework Metal" "-framework QuartzCore" "-framework GameController"
        "-framework CoreHaptics")
elseif(TARGET PkgConfig::GTK3)
    set(NK_BACKEND_GTK_AVAILABLE TRUE)
    # WebKitGTK is opened when the first WebView is created (src/linux/webkitgtk_runtime.hpp),
    # so WebViews depend on the running system, not on the build machine.
    target_sources(nativekit PRIVATE
        src/linux/nativekit_gtk.cpp
        src/linux/gtk_pacing_trace.cpp
        src/linux/gtk_render_thread.cpp
        src/linux/nativekit_gtk_menu.cpp
        src/linux/nativekit_linux_joystick.cpp
        src/linux/webkitgtk_runtime.cpp)
    target_link_libraries(nativekit PRIVATE PkgConfig::GTK3 ${CMAKE_DL_LIBS})
    target_compile_definitions(nativekit PRIVATE NK_BACKEND_GTK=1)
else()
    target_sources(nativekit PRIVATE src/core/stub.cpp)
endif()

if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    target_sources(nativekit PRIVATE src/linux/nativekit_file_watch.cpp)
endif()
set_target_properties(nativekit PROPERTIES
    CXX_VISIBILITY_PRESET hidden
    VISIBILITY_INLINES_HIDDEN YES
    VERSION ${PROJECT_VERSION}
    SOVERSION 0
)

if(EMSCRIPTEN)
    target_sources(nativekit PRIVATE src/net/net_fetch.cpp src/net/http_server_unsupported.cpp
        src/io/io_net_unsupported.cpp)
else()
    include(cmake/Libuv.cmake)
    include(cmake/Llhttp.cmake)
    target_sources(nativekit PRIVATE
        src/io/io_loop.cpp
        src/io/io_stream.cpp
        src/io/io_support.cpp
        src/io/dns.cpp
        src/io/pipe.cpp
        src/io/tcp.cpp
        src/io/udp.cpp
        src/net/http_server.cpp
        $<TARGET_OBJECTS:nk_libuv>
        $<TARGET_OBJECTS:nk_llhttp>
    )
    target_include_directories(nativekit SYSTEM PRIVATE
        "${NK_LIBUV_INCLUDE_DIR}"
        "${NK_LLHTTP_INCLUDE_DIR}"
    )
    if(NOT WIN32 AND CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang|AppleClang")
        target_compile_definitions(nativekit PRIVATE "UV_EXTERN=__attribute__((visibility(\"hidden\")))")
    endif()
    if(NK_LIBUV_LIBRARIES)
        target_link_libraries(nativekit PRIVATE ${NK_LIBUV_LIBRARIES})
    endif()
endif()

if(EMSCRIPTEN)
    # net_fetch.cpp added above.
elseif(ANDROID)
    target_sources(nativekit PRIVATE src/net/net_android.cpp)
elseif(CMAKE_SYSTEM_NAME STREQUAL "iOS" OR APPLE)
    target_sources(nativekit PRIVATE src/net/net_urlsession.mm)
    target_link_libraries(nativekit PRIVATE "-framework CFNetwork")
    set_target_properties(nativekit PROPERTIES
        OBJCXX_STANDARD 17
        OBJCXX_STANDARD_REQUIRED YES)
elseif(WIN32)
    target_sources(nativekit PRIVATE src/net/net_winhttp.cpp)
    target_link_libraries(nativekit PRIVATE winhttp ws2_32 bcrypt)
elseif(UNIX)
    # libcurl is opened when HTTP or a secure WebSocket is first used, so building needs no
    # curl development files and a system without libcurl reports both as unavailable.
    target_sources(nativekit PRIVATE src/net/net_curl.cpp src/net/curl_runtime.cpp)
else()
    target_sources(nativekit PRIVATE src/net/net_unsupported.cpp)
endif()

# Secure WebSocket clients use the platform's own TLS; see src/transport/secure_websocket.hpp.
# Browsers provide wss:// through their WebSocket API (transport_web.cpp).
if(WIN32)
    target_sources(nativekit PRIVATE src/transport/secure_websocket_winhttp.cpp)
    target_compile_definitions(nativekit PRIVATE NK_SECURE_WEBSOCKET_MESSAGES=1)
elseif(APPLE)
    target_sources(nativekit PRIVATE src/transport/secure_websocket_urlsession.mm)
    target_compile_definitions(nativekit PRIVATE NK_SECURE_WEBSOCKET_MESSAGES=1)
elseif(ANDROID)
    target_sources(nativekit PRIVATE src/transport/tls_stream_android.cpp)
    target_compile_definitions(nativekit PRIVATE NK_SECURE_WEBSOCKET_STREAM=1)
elseif(UNIX AND NOT EMSCRIPTEN)
    target_sources(nativekit PRIVATE src/transport/tls_stream_curl.cpp)
    target_compile_definitions(nativekit PRIVATE NK_SECURE_WEBSOCKET_STREAM=1)
endif()

if(UNIX AND NOT APPLE AND NOT ANDROID AND NOT EMSCRIPTEN)
    target_link_options(nativekit PRIVATE
        "LINKER:--version-script=${CMAKE_CURRENT_SOURCE_DIR}/cmake/nativekit.exports"
    )
    set_property(TARGET nativekit APPEND PROPERTY
        LINK_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/cmake/nativekit.exports")
endif()

if(MSVC)
    target_compile_options(nativekit PRIVATE /W4 /permissive-)
    if(NK_ENABLE_NO_EXCEPTIONS)
        target_compile_options(nativekit PRIVATE /EHs-c-)
    else()
        target_compile_options(nativekit PRIVATE /EHsc)
    endif()
else()
    target_compile_options(nativekit PRIVATE -Wall -Wextra -Wpedantic)
    if(NK_ENABLE_NO_EXCEPTIONS)
        target_compile_options(nativekit PRIVATE -fno-exceptions)
    endif()
    if(CMAKE_CXX_COMPILER_ID MATCHES "Clang")
        # _Nullable records public API nullability for binding generators;
        # Clang diagnoses that intentional extension under -Wpedantic.
        add_compile_options(-Wno-nullability-extension -Wno-nullability-completeness)
        target_compile_options(nativekit PRIVATE
            -Wno-nullability-extension -Wno-nullability-completeness)
    endif()
endif()

if(NK_ENABLE_SANITIZERS AND CMAKE_CXX_COMPILER_ID MATCHES "Clang|GNU")
    target_compile_options(nativekit PRIVATE -fsanitize=address,undefined -fno-omit-frame-pointer)
    target_link_options(nativekit PRIVATE -fsanitize=address,undefined)
endif()

if(NK_BUILD_HEADLESS)
    include(cmake/NativeKitIo.cmake)
endif()

if(NK_BUILD_TESTS)
    add_subdirectory(tests)
endif()
if(NK_BUILD_EXAMPLES AND NOT CMAKE_SYSTEM_NAME STREQUAL "iOS")
    add_subdirectory(examples)
endif()
if(NK_BUILD_GPU)
    if(NOT EXISTS "${NK_VENDOR_DIR}/sokol/sokol_gfx.h")
        message(FATAL_ERROR "Sokol submodule is missing; run git submodule update --init")
    endif()
    if(NK_SOKOL_BACKEND STREQUAL "glcore")
        if(NOT UNIX OR APPLE OR ANDROID)
            message(FATAL_ERROR "NativeKit Sokol glcore requires desktop Linux")
        endif()
        find_package(OpenGL REQUIRED)
        set(NK_SOKOL_COMPILE_DEFINITION NK_SOKOL_BACKEND_GLCORE=1)
        set(NK_SOKOL_GRAPHICS_LIBRARIES OpenGL::GL)
        set(NK_SOKOL_GRAPHICS_INCLUDE_DIRS)
    elseif(NK_SOKOL_BACKEND STREQUAL "gles3")
        if(NOT EMSCRIPTEN AND (NOT UNIX OR APPLE))
            message(FATAL_ERROR "NativeKit Sokol gles3 requires Linux or Android")
        endif()
        if(NOT EMSCRIPTEN)
            find_path(NK_SOKOL_GLES3_INCLUDE_DIR GLES3/gl3.h REQUIRED)
            if(ANDROID)
                # The NDK exports the OpenGL ES 3 entry points (glTexStorage3D, ...) from libGLESv3 only.
                find_library(NK_SOKOL_GLES3_LIBRARY NAMES GLESv3 REQUIRED)
            else()
                find_library(NK_SOKOL_GLES3_LIBRARY NAMES GLESv2 REQUIRED)
            endif()
        endif()
        set(NK_SOKOL_COMPILE_DEFINITION NK_SOKOL_BACKEND_GLES3=1)
        if(EMSCRIPTEN)
            set(NK_SOKOL_GRAPHICS_LIBRARIES)
            set(NK_SOKOL_GRAPHICS_INCLUDE_DIRS)
        else()
            set(NK_SOKOL_GRAPHICS_LIBRARIES "${NK_SOKOL_GLES3_LIBRARY}")
            set(NK_SOKOL_GRAPHICS_INCLUDE_DIRS "${NK_SOKOL_GLES3_INCLUDE_DIR}")
        endif()
    elseif(NK_SOKOL_BACKEND STREQUAL "d3d11")
        if(NOT WIN32)
            message(FATAL_ERROR "NativeKit Sokol d3d11 requires Windows")
        endif()
        set(NK_SOKOL_COMPILE_DEFINITION NK_SOKOL_BACKEND_D3D11=1)
        set(NK_SOKOL_GRAPHICS_LIBRARIES d3d11 dxgi d3dcompiler)
        set(NK_SOKOL_GRAPHICS_INCLUDE_DIRS)
    elseif(NK_SOKOL_BACKEND STREQUAL "metal")
        if(NOT APPLE)
            message(FATAL_ERROR "NativeKit Sokol metal requires an Apple platform")
        endif()
        set(NK_SOKOL_COMPILE_DEFINITION NK_SOKOL_BACKEND_METAL=1)
        set(NK_SOKOL_GRAPHICS_LIBRARIES "-framework Foundation" "-framework Metal"
            "-framework QuartzCore")
        set(NK_SOKOL_GRAPHICS_INCLUDE_DIRS)
    else()
        message(FATAL_ERROR
            "Unsupported NK_SOKOL_BACKEND='${NK_SOKOL_BACKEND}'; choose glcore, gles3, d3d11, or metal")
    endif()
    if(NK_BUILD_GPU_BACKEND_MATRIX)
        if(EMSCRIPTEN OR NOT UNIX OR APPLE OR ANDROID)
            message(FATAL_ERROR "NativeKit Sokol backend matrix requires desktop Linux")
        endif()
        find_package(OpenGL REQUIRED)
        find_path(NK_SOKOL_MATRIX_GLES3_INCLUDE_DIR GLES3/gl3.h REQUIRED)
        find_library(NK_SOKOL_MATRIX_GLES3_LIBRARY NAMES GLESv2 REQUIRED)
    endif()
endif()
# Each module is a package component with its own export file (NativeKit<Name>Targets.cmake),
# so packages configured separately can install their modules into one prefix around one
# shared core. The module installs its targets with EXPORT NativeKit<Name>Targets.
function(nk_install_component name)
    install(EXPORT NativeKit${name}Targets
        FILE NativeKit${name}Targets.cmake
        NAMESPACE NativeKit::
        DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/NativeKit)
endfunction()

if(NK_BUILD_GPU)
    add_subdirectory(modules/gpu)
endif()
if(NK_BUILD_CANVAS)
    if(NOT NK_BUILD_GPU)
        message(FATAL_ERROR "NK_BUILD_CANVAS requires NK_BUILD_GPU=ON")
    endif()
    add_subdirectory(modules/canvas)
endif()
if(NK_BUILD_AUDIO)
    add_subdirectory(modules/audio)
endif()
if(NK_BUILD_CREDENTIALS)
    add_subdirectory(modules/credentials)
endif()
if(NK_BUILD_FILESYSTEM)
    add_subdirectory(modules/filesystem)
endif()
install(TARGETS nativekit EXPORT NativeKitTargets
    RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
    LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
    ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
)
install(DIRECTORY include/ DESTINATION ${CMAKE_INSTALL_INCLUDEDIR})
if(WIN32 AND NK_WEBVIEW2_LOADER_DLL)
    install(FILES "${NK_WEBVIEW2_LOADER_DLL}" DESTINATION ${CMAKE_INSTALL_BINDIR})
endif()
configure_package_config_file(
    cmake/NativeKitConfig.cmake.in
    ${CMAKE_CURRENT_BINARY_DIR}/NativeKitConfig.cmake
    INSTALL_DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/NativeKit
)
write_basic_package_version_file(
    ${CMAKE_CURRENT_BINARY_DIR}/NativeKitConfigVersion.cmake
    VERSION ${PROJECT_VERSION}
    COMPATIBILITY SameMajorVersion
)
install(EXPORT NativeKitTargets
    FILE NativeKitTargets.cmake
    NAMESPACE NativeKit::
    DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/NativeKit
)
install(FILES
    ${CMAKE_CURRENT_BINARY_DIR}/NativeKitConfig.cmake
    ${CMAKE_CURRENT_BINARY_DIR}/NativeKitConfigVersion.cmake
    DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/NativeKit
)
