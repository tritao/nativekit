# Private llhttp object library for NativeKit's HTTP/1.1 parser (ADR 0020).
# Compiled with hidden symbol visibility so llhttp never leaks into NativeKit's
# public C ABI.

if(EMSCRIPTEN)
    return()
endif()

set(NK_LLHTTP_DIR "${NK_VENDOR_DIR}/llhttp")
if(NOT EXISTS "${NK_LLHTTP_DIR}/include/llhttp.h")
    message(FATAL_ERROR "llhttp submodule is missing; run git submodule update --init")
endif()

set(NK_LLHTTP_INCLUDE_DIR "${NK_LLHTTP_DIR}/include")
set(_nk_llhttp_sources
    "${NK_LLHTTP_DIR}/src/llhttp.c"
    "${NK_LLHTTP_DIR}/src/http.c"
    "${NK_LLHTTP_DIR}/src/api.c"
)

# An Apple build is for CMAKE_OSX_ARCHITECTURES when that is set, whatever the machine is: its flags go to
# every architecture in it, and only x86_64 has SSE4.2.
set(_nk_llhttp_architectures "${CMAKE_SYSTEM_PROCESSOR}")
if(APPLE AND CMAKE_OSX_ARCHITECTURES)
    set(_nk_llhttp_architectures "${CMAKE_OSX_ARCHITECTURES}")
endif()
set(_nk_llhttp_sse42 OFF)
if(NOT MSVC AND "${_nk_llhttp_architectures}" MATCHES "^(x86_64|amd64|AMD64)$")
    set(_nk_llhttp_sse42 ON)
    list(APPEND _nk_llhttp_sources "${NK_LLHTTP_DIR}/src/llhttp_sse42.c")
    set_source_files_properties(
        "${NK_LLHTTP_DIR}/src/llhttp_sse42.c"
        PROPERTIES COMPILE_OPTIONS "-msse4.2"
    )
endif()

add_library(nk_llhttp OBJECT ${_nk_llhttp_sources})
set_target_properties(nk_llhttp PROPERTIES
    C_STANDARD 99
    C_STANDARD_REQUIRED ON
    C_VISIBILITY_PRESET hidden
    POSITION_INDEPENDENT_CODE ON
)
target_include_directories(nk_llhttp PRIVATE "${NK_LLHTTP_DIR}/include")
if(_nk_llhttp_sse42)
    target_compile_definitions(nk_llhttp PRIVATE LLHTTP_SSE42_DISPATCH)
endif()

if(MSVC)
    target_compile_options(nk_llhttp PRIVATE /W0)
else()
    target_compile_options(nk_llhttp PRIVATE -w)
endif()

nk_enable_sanitizers(nk_llhttp)
