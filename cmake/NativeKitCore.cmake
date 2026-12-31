# nativekit: the full library, with windows and what a desktop, a phone or a page gives an application.
# With NK_BUILD_WINDOW=OFF it keeps core, I/O and transports, its window functions report that there is no backend,
# and it needs no GUI library.

add_library(nativekit ${NK_LIBRARY_TYPE}
    src/core/accessibility.cpp
    src/core/api.cpp
    src/core/clipboard.cpp
    src/core/executor.cpp
    src/core/graphics.cpp
    src/core/gamepad.cpp
    src/core/gamepad_mapping.cpp
    src/core/haptics.cpp
    src/core/graphics_image.cpp
    src/core/file_watch.cpp
    src/core/clipboard_watch.cpp
    src/core/input.cpp
    src/core/joystick.cpp
    src/core/mobile.cpp
    src/core/menu.cpp
    src/core/menu_backend.cpp
    src/core/tray.cpp
    src/core/monitor.cpp
    src/core/plugin.cpp
    src/core/resource_cache.cpp
    src/core/sensor.cpp
    src/core/surface_frame.cpp
    src/core/system.cpp
    src/core/text_input.cpp
    src/core/time.cpp
    src/core/vulkan.cpp
    src/core/window_extensions.cpp
    src/transport/transport.cpp
    src/core/pty.cpp
)
add_library(NativeKit::nativekit ALIAS nativekit)
nk_core_options(nativekit)
nk_use_io_objects(nativekit)
nk_configure_library(nativekit)

if(UNIX AND NOT APPLE AND NOT ANDROID AND NOT EMSCRIPTEN)
    find_library(NK_UTIL_LIBRARY util)
    if(NK_UTIL_LIBRARY)
        target_link_libraries(nativekit PRIVATE ${NK_UTIL_LIBRARY})
    endif()
endif()

if(EMSCRIPTEN)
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
    nk_common_options(nativekit_wasm_host_allocator)
    target_link_options(nativekit_wasm_host_allocator INTERFACE "-sMALLOC=none")
    if(NK_AUDIO_WEB_WORKLETS)
        # What links NativeKit shares its memory, and is built for threads as well.
        target_compile_options(nativekit PUBLIC -pthread)
        target_compile_options(nativekit_wasm_host_allocator PUBLIC -pthread)
    endif()
endif()

if(NK_BUILD_WINDOW AND UNIX AND NOT APPLE AND NOT ANDROID AND NOT EMSCRIPTEN)
    find_package(PkgConfig QUIET)
    if(PkgConfig_FOUND)
        pkg_check_modules(GTK3 QUIET IMPORTED_TARGET gtk+-3.0)
    endif()
endif()

if(NOT NK_BUILD_WINDOW)
    target_sources(nativekit PRIVATE src/core/stub.cpp)
    # File watching needs no window; Linux's is added below.
    if(WIN32)
        target_sources(nativekit PRIVATE src/windows/nativekit_win_file_watch.cpp)
    endif()
elseif(EMSCRIPTEN)
    target_sources(nativekit PRIVATE
        src/web/nativekit_web.cpp
        src/web/web_accessibility.cpp
        src/web/web_events.cpp
        src/web/web_gamepad.cpp
        src/web/web_input.cpp
        src/web/web_platform.cpp
        src/web/web_resources.cpp
        src/web/web_surface.cpp
        src/web/web_webview.cpp
        src/web/web_window.cpp
        src/web/host.cpp
        src/web/host_accessibility.cpp
        src/web/host_canvas.cpp
        src/web/host_input.cpp
        src/web/host_resources.cpp
        src/web/host_sensors.cpp
        src/web/host_webview.cpp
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
            "${NK_SOURCE_DIR}/cmake/compat/webview2")
        target_include_directories(nativekit SYSTEM PRIVATE "${NK_WEBVIEW2_DIR}/include")
        target_compile_definitions(nativekit PRIVATE NK_HAS_WEBVIEW2=1)
        # What the compiler builds for, when it says (MSVC and clang-cl do): with Ninja no generator platform
        # is set, and the system's processor is the build machine's.
        set(_nk_windows_arch "${CMAKE_C_COMPILER_ARCHITECTURE_ID}")
        if(NOT _nk_windows_arch)
            set(_nk_windows_arch "${CMAKE_GENERATOR_PLATFORM}")
        endif()
        if(NOT _nk_windows_arch)
            set(_nk_windows_arch "${CMAKE_SYSTEM_PROCESSOR}")
        endif()
        if(_nk_windows_arch MATCHES "^([Aa][Rr][Mm]64|[Aa][Aa][Rr][Cc][Hh]64)$")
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
        "LINKER:--version-script=${NK_SOURCE_DIR}/cmake/nativekit.exports"
    )
    set_property(TARGET nativekit APPEND PROPERTY
        LINK_DEPENDS "${NK_SOURCE_DIR}/cmake/nativekit.exports")
endif()

install(TARGETS nativekit EXPORT NativeKitTargets
    RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
    LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
    ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
)
if(WIN32 AND NK_WEBVIEW2_LOADER_DLL)
    install(FILES "${NK_WEBVIEW2_LOADER_DLL}" DESTINATION ${CMAKE_INSTALL_BINDIR})
endif()
install(EXPORT NativeKitTargets
    FILE NativeKitTargets.cmake
    NAMESPACE NativeKit::
    DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/NativeKit
)
