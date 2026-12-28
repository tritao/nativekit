# What NativeKit's libraries have in common, whichever project builds them: NativeKit's own CMakeLists.txt, a package that
# adds one of its modules alone, or a library built on NativeKit's internals.
#
#   NK_SOURCE_DIR                      NativeKit's root, which PROJECT_SOURCE_DIR is only in NativeKit's own project
#   nk_configure_library(<target> [EXPORT_NAME <name>] [VERSION <version>] [<common option>...])
#                                      a library NativeKit ships: nk_common_options and its version (NK_VERSION by default)
#   nk_common_options(<target> [RTTI | NO_RTTI] [NO_SIZE_OPTIMIZATION])
#                                      how NativeKit's own sources are compiled
#
#                                      RTTI is on except in web builds, unless one of the two says otherwise. The platform
#                                      backends and the audio module find out what a handle refers to with
#                                      dynamic_pointer_cast, so whatever makes a nk::core::Resource they may be given must
#                                      have RTTI too: a cast of an object without it crashes instead of failing.
#   nk_web_options(<target> [NO_SIZE_OPTIMIZATION])
#                                      what every object of a web build needs, vendored sources included
#   nk_section_options(<target>)       functions and data in sections, which a linker can leave out one by one
#   nk_enable_sanitizers(<target>)     NK_ENABLE_SANITIZERS, for a library or a program
#   nk_sanitize_programs()             the same for every test, example and shared library the calling directory has so far;
#                                      its tests ignore the leaks of system libraries that tests/lsan.supp lists
#   nk_keep_assertions()               assert in every program the calling directory has so far, in Release builds too:
#                                      the tests make their calls inside it
#
# They read the NK_* options where they are called. Functions rather than an interface target: a static library would have
# to export such a target to its consumers.

get_filename_component(NK_SOURCE_DIR "${CMAKE_CURRENT_LIST_DIR}/.." ABSOLUTE)

function(nk_enable_sanitizers target)
    if(NOT NK_ENABLE_SANITIZERS OR NOT CMAKE_CXX_COMPILER_ID MATCHES "Clang|GNU")
        return()
    endif()
    target_compile_options(${target} PRIVATE -fsanitize=address,undefined -fno-omit-frame-pointer)
    # The runtime must be in the program, so a library asks it of what links it.
    get_target_property(_type ${target} TYPE)
    if(_type MATCHES "^(STATIC|SHARED)_LIBRARY$")
        target_link_options(${target} PUBLIC -fsanitize=address,undefined)
    elseif(NOT _type STREQUAL "OBJECT_LIBRARY")
        target_link_options(${target} PRIVATE -fsanitize=address,undefined)
    endif()
endfunction()

function(nk_sanitize_programs)
    get_property(_targets DIRECTORY PROPERTY BUILDSYSTEM_TARGETS)
    foreach(_target IN LISTS _targets)
        get_target_property(_type ${_target} TYPE)
        if(_type MATCHES "^(EXECUTABLE|(SHARED|MODULE)_LIBRARY)$")
            nk_enable_sanitizers(${_target})
        endif()
    endforeach()
    if(NK_ENABLE_SANITIZERS)
        get_property(_tests DIRECTORY PROPERTY TESTS)
        foreach(_test IN LISTS _tests)
            set_property(TEST ${_test} APPEND PROPERTY ENVIRONMENT
                "LSAN_OPTIONS=suppressions=${NK_SOURCE_DIR}/tests/lsan.supp:print_suppressions=0")
        endforeach()
    endif()
endfunction()

function(nk_keep_assertions)
    get_property(_targets DIRECTORY PROPERTY BUILDSYSTEM_TARGETS)
    foreach(_target IN LISTS _targets)
        get_target_property(_type ${_target} TYPE)
        if(_type STREQUAL "EXECUTABLE")
            target_compile_options(${_target} PRIVATE $<IF:$<BOOL:${MSVC}>,/UNDEBUG,-UNDEBUG>)
        endif()
    endforeach()
endfunction()

function(nk_section_options target)
    if(MSVC)
        target_compile_options(${target} PRIVATE /Gy /Gw)
    else()
        target_compile_options(${target} PRIVATE -ffunction-sections -fdata-sections)
    endif()
endfunction()

function(nk_web_options target)
    cmake_parse_arguments(PARSE_ARGV 1 ARG "NO_SIZE_OPTIMIZATION" "" "")
    if(NOT EMSCRIPTEN)
        return()
    endif()
    if(NOT ARG_NO_SIZE_OPTIMIZATION)
        target_compile_options(${target} PRIVATE $<$<CONFIG:Release>:-Oz>)
    endif()
    nk_section_options(${target})
    if(NK_AUDIO_WEB_WORKLETS)
        # AudioWorklets share linear memory with the rest of the module, so every object in it is built for threads.
        target_compile_options(${target} PRIVATE -pthread)
    endif()
endfunction()

function(nk_common_options target)
    cmake_parse_arguments(PARSE_ARGV 1 ARG "RTTI;NO_RTTI;NO_SIZE_OPTIMIZATION" "" "")
    if(ARG_UNPARSED_ARGUMENTS)
        message(FATAL_ERROR "nk_common_options(${target}): unknown arguments ${ARG_UNPARSED_ARGUMENTS}")
    endif()
    set_target_properties(${target} PROPERTIES
        C_VISIBILITY_PRESET hidden
        CXX_VISIBILITY_PRESET hidden
        VISIBILITY_INLINES_HIDDEN YES)
    if(NK_ENABLE_NO_EXCEPTIONS)
        target_compile_definitions(${target} PRIVATE NK_ENABLE_NO_EXCEPTIONS=1)
    endif()
    # With MSVC, _HAS_EXCEPTIONS stays at its default: its STL supports no other value outside the kernel, and under
    # /EHs-c- calls std::terminate for what it would throw. /GR- keeps typeid of static types, which <functional> and
    # <memory> use.
    if(ARG_NO_RTTI OR (EMSCRIPTEN AND NOT ARG_RTTI))
        if(MSVC)
            target_compile_options(${target} PRIVATE /GR-)
        else()
            target_compile_options(${target} PRIVATE $<$<COMPILE_LANGUAGE:CXX,OBJCXX>:-fno-rtti>)
        endif()
    endif()
    if(MSVC)
        target_compile_options(${target} PRIVATE /W4 /permissive-
            $<IF:$<BOOL:${NK_ENABLE_NO_EXCEPTIONS}>,/EHs-c-,/EHsc>)
    else()
        target_compile_options(${target} PRIVATE -Wall -Wextra -Wpedantic
            $<$<BOOL:${NK_ENABLE_NO_EXCEPTIONS}>:-fno-exceptions>)
        if(CMAKE_CXX_COMPILER_ID MATCHES "Clang")
            # _Nullable in the public headers records nullability for binding generators; Clang reports that extension, and
            # each pointer without it, to whatever includes them. An installed NativeKit is a system include directory.
            get_target_property(_type ${target} TYPE)
            set(_scope PUBLIC)
            if(_type STREQUAL "OBJECT_LIBRARY")
                set(_scope PRIVATE)
            endif()
            target_compile_options(${target} ${_scope}
                "$<BUILD_INTERFACE:-Wno-nullability-extension;-Wno-nullability-completeness>")
        endif()
    endif()
    set(_size "")
    if(ARG_NO_SIZE_OPTIMIZATION)
        set(_size NO_SIZE_OPTIMIZATION)
    endif()
    nk_web_options(${target} ${_size})
    nk_enable_sanitizers(${target})
endfunction()

function(nk_configure_library target)
    cmake_parse_arguments(PARSE_ARGV 1 ARG "" "EXPORT_NAME;VERSION" "")
    nk_common_options(${target} ${ARG_UNPARSED_ARGUMENTS})
    if(NOT ARG_VERSION)
        set(ARG_VERSION "${NK_VERSION}")
    endif()
    set_target_properties(${target} PROPERTIES VERSION "${ARG_VERSION}" SOVERSION 0)
    if(ARG_EXPORT_NAME)
        set_target_properties(${target} PROPERTIES EXPORT_NAME "${ARG_EXPORT_NAME}")
    endif()
endfunction()
