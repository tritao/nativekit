cmake_minimum_required(VERSION 3.21)

project(nativekit VERSION 0.1.0 LANGUAGES C CXX)

set(NK_VENDOR_DIR "${CMAKE_CURRENT_SOURCE_DIR}/vendor")

set(NK_VERSION "${PROJECT_VERSION}")
include(cmake/NativeKitCommon.cmake)

# Keep Windows DLLs and the executables that load them together.  Targets are
# declared from several subdirectories, whose default runtime directories would
# otherwise differ and make shared-build tests fail before reaching main(). A
# project that adds NativeKit decides where its own runtime output goes.
if(PROJECT_IS_TOP_LEVEL AND WIN32)
    set(CMAKE_RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
endif()

if(APPLE)
    enable_language(OBJCXX)
endif()

include(GNUInstallDirs)
include(CMakePackageConfigHelpers)
include(CMakeDependentOption)

# Tests and examples are NativeKit's own: a project that adds NativeKit as a subdirectory
# builds neither unless it asks for them.
if(PROJECT_IS_TOP_LEVEL)
    include(CTest)
    set(_nk_default_tests ${BUILD_TESTING})
else()
    set(_nk_default_tests OFF)
endif()
option(NK_BUILD_SHARED "Build NativeKit as a shared library" ON)
option(NK_BUILD_CORE "Build nativekit, the full library with windows" ON)
# For programs that use a module of nativekit, such as audio, and open no windows. Desktop only: on Android, iOS and the
# web the platform backend is the runtime itself.
option(NK_BUILD_WINDOW "Build nativekit's windowing and platform UI backend" ON)
if(NK_BUILD_CORE AND NOT NK_BUILD_WINDOW AND
   (ANDROID OR EMSCRIPTEN OR CMAKE_SYSTEM_NAME STREQUAL "iOS"))
    message(FATAL_ERROR "NK_BUILD_WINDOW=OFF is for desktop systems")
endif()
# Servers and command-line programs exist on desktop systems only; everywhere else the I/O functions
# are in nativekit itself. A project that adds NativeKit asks for the one it links.
if(ANDROID OR EMSCRIPTEN OR CMAKE_SYSTEM_NAME STREQUAL "iOS")
    set(_nk_default_headless OFF)
else()
    set(_nk_default_headless ${PROJECT_IS_TOP_LEVEL})
endif()
option(NK_BUILD_HEADLESS "Build nativekit_io, NativeKit without windows (ADR 0024)" ${_nk_default_headless})
option(NK_BUILD_TESTS "Build NativeKit tests" ${_nk_default_tests})
cmake_dependent_option(NK_BUILD_EXAMPLES "Build NativeKit examples" ${PROJECT_IS_TOP_LEVEL}
    "NK_BUILD_CORE;NK_BUILD_WINDOW" OFF)
if(NK_BUILD_TESTS AND NOT PROJECT_IS_TOP_LEVEL)
    enable_testing()
endif()
option(NK_BUILD_GPU "Build the experimental GPU graphics module" OFF)
option(NK_BUILD_CANVAS "Build the optional retained 2D, text, and compositing canvas module" OFF)
option(NK_BUILD_CREDENTIALS "Build the optional OS credential-store module" OFF)
option(NK_BUILD_FILESYSTEM "Build the optional root-scoped filesystem module" OFF)
option(NK_BUILD_IMAGE "Build the optional bounded CPU image codec and resize module" OFF)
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
if(NK_AUDIO_WEB_WORKLETS AND (NOT EMSCRIPTEN OR NOT NK_BUILD_AUDIO))
    message(FATAL_ERROR "NK_AUDIO_WEB_WORKLETS requires Emscripten and NK_BUILD_AUDIO=ON")
endif()
option(NK_ENABLE_SANITIZERS "Enable AddressSanitizer and UndefinedBehaviorSanitizer" OFF)
option(NK_ENABLE_WEBVIEW2 "Enable the Windows WebView2 backend" ON)

if(NOT NK_BUILD_CORE)
    if(NOT NK_BUILD_HEADLESS)
        message(FATAL_ERROR "NK_BUILD_CORE=OFF builds nativekit_io alone, so it needs NK_BUILD_HEADLESS=ON")
    endif()
    foreach(_nk_module GPU CANVAS AUDIO)
        if(NK_BUILD_${_nk_module})
            message(FATAL_ERROR "NK_BUILD_${_nk_module} builds on nativekit: it requires NK_BUILD_CORE=ON")
        endif()
    endforeach()
endif()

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

include(cmake/NativeKitIoObjects.cmake)
if(NK_BUILD_CORE)
    include(cmake/NativeKitCore.cmake)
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
if(NK_BUILD_IMAGE)
    add_subdirectory(modules/image)
endif()
install(DIRECTORY include/ DESTINATION ${CMAKE_INSTALL_INCLUDEDIR})
configure_package_config_file(
    cmake/NativeKitConfig.cmake.in
    ${CMAKE_CURRENT_BINARY_DIR}/NativeKitConfig.cmake
    INSTALL_DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/NativeKit
)
write_basic_package_version_file(
    ${CMAKE_CURRENT_BINARY_DIR}/NativeKitConfigVersion.cmake
    VERSION ${NK_VERSION}
    COMPATIBILITY SameMajorVersion
)
install(FILES
    ${CMAKE_CURRENT_BINARY_DIR}/NativeKitConfig.cmake
    ${CMAKE_CURRENT_BINARY_DIR}/NativeKitConfigVersion.cmake
    DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/NativeKit
)
