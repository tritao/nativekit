# nativekit_io: NativeKit for programs without windows (ADR 0024). It has the event queue, timers,
# tasks and executors of nativekit, its HTTP client and server, and the I/O functions of
# nativekit_io.h, under the same names and with the same ABI, and links no GUI library.
#
# It is an alternative to nativekit, not an addition: a process loads one of them. A program with
# windows links nativekit, which has all of this too.

if(ANDROID OR EMSCRIPTEN OR CMAKE_SYSTEM_NAME STREQUAL "iOS")
    message(FATAL_ERROR "NK_BUILD_HEADLESS is for desktop systems; nativekit has the I/O functions here")
endif()

add_library(nativekit_io ${NK_LIBRARY_TYPE}
    src/core/api.cpp
    src/core/executor.cpp
    src/core/headless.cpp
    src/core/time.cpp)
add_library(NativeKit::nativekit_io ALIAS nativekit_io)
nk_core_options(nativekit_io)
nk_use_io_objects(nativekit_io)
nk_configure_library(nativekit_io NO_RTTI)
target_compile_definitions(nativekit_io PRIVATE NK_HEADLESS=1)
if(NOT NK_BUILD_SHARED AND NOT APPLE)
    nk_section_options(nativekit_io)
endif()

if(UNIX AND NOT APPLE)
    target_link_options(nativekit_io PRIVATE
        "LINKER:--version-script=${NK_SOURCE_DIR}/cmake/nativekit_io.exports")
    # A source shared with nativekit that needs a part this library lacks fails to link here, not
    # in the program that calls it. Sanitizer runtimes are the program's, so not with them.
    if(NK_BUILD_SHARED AND NOT NK_ENABLE_SANITIZERS)
        target_link_options(nativekit_io PRIVATE "LINKER:-z,defs")
    endif()
    set_property(TARGET nativekit_io APPEND PROPERTY
        LINK_DEPENDS "${NK_SOURCE_DIR}/cmake/nativekit_io.exports")
endif()

install(TARGETS nativekit_io EXPORT NativeKitIoTargets
    RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
    LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
    ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
)
install(EXPORT NativeKitIoTargets
    FILE NativeKitIoTargets.cmake
    NAMESPACE NativeKit::
    DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/NativeKit
)
