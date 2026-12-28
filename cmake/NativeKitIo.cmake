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
    src/core/error.cpp
    src/core/event_queue.cpp
    src/core/executor.cpp
    src/core/handle_registry.cpp
    src/core/headless.cpp
    src/core/library.cpp
    src/core/request.cpp
    src/core/resource.cpp
    src/core/resource_io.cpp
    src/core/task.cpp
    src/core/task_backend.cpp
    src/core/thread_name.cpp
    src/core/time.cpp
    src/core/trace.cpp
    src/core/worker_pool.cpp
    src/io/dns.cpp
    src/io/io_loop.cpp
    src/io/io_stream.cpp
    src/io/io_support.cpp
    src/io/pipe.cpp
    src/io/tcp.cpp
    src/io/udp.cpp
    src/net/http_server.cpp
    src/net/net.cpp
    $<TARGET_OBJECTS:nk_libuv>
    $<TARGET_OBJECTS:nk_llhttp>
)
add_library(NativeKit::nativekit_io ALIAS nativekit_io)

target_compile_features(nativekit_io PRIVATE cxx_std_17)
target_include_directories(nativekit_io
    PUBLIC
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
        $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>
    PRIVATE src
)
target_include_directories(nativekit_io SYSTEM PRIVATE
    "${NK_LIBUV_INCLUDE_DIR}"
    "${NK_LLHTTP_INCLUDE_DIR}"
)
# What nativekit was given, for the sources they share.
target_compile_definitions(nativekit_io PRIVATE NK_BUILDING_LIBRARY NK_HEADLESS=1
    $<$<BOOL:${NK_TRACE}>:NK_TRACE_ENABLED=1>
    $<$<BOOL:${NK_ENABLE_NO_EXCEPTIONS}>:NK_ENABLE_NO_EXCEPTIONS=1>)
if(NOT NK_BUILD_SHARED)
    target_compile_definitions(nativekit_io PUBLIC NK_STATIC)
endif()
if(NOT WIN32 AND CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang|AppleClang")
    target_compile_definitions(nativekit_io PRIVATE "UV_EXTERN=__attribute__((visibility(\"hidden\")))")
endif()
target_link_libraries(nativekit_io PRIVATE ${NK_LIBUV_LIBRARIES} ${CMAKE_DL_LIBS})

if(WIN32)
    target_sources(nativekit_io PRIVATE src/net/net_winhttp.cpp)
    target_link_libraries(nativekit_io PRIVATE advapi32 bcrypt winhttp winmm ws2_32)
elseif(APPLE)
    target_sources(nativekit_io PRIVATE src/net/net_urlsession.mm)
    target_link_libraries(nativekit_io PRIVATE "-framework CFNetwork" "-framework Foundation")
    target_compile_options(nativekit_io PRIVATE
        $<$<COMPILE_LANGUAGE:OBJCXX>:-fobjc-arc>
        $<$<COMPILE_LANGUAGE:OBJCXX>:-fblocks>)
    set_target_properties(nativekit_io PROPERTIES
        OBJCXX_STANDARD 17
        OBJCXX_STANDARD_REQUIRED YES)
else()
    target_sources(nativekit_io PRIVATE src/net/curl_runtime.cpp src/net/net_curl.cpp)
    target_link_options(nativekit_io PRIVATE
        "LINKER:--version-script=${CMAKE_CURRENT_SOURCE_DIR}/cmake/nativekit_io.exports")
    # A source shared with nativekit that needs a part this library lacks fails to link here, not
    # in the program that calls it. Sanitizer runtimes are the program's, so not with them.
    if(NK_BUILD_SHARED AND NOT NK_ENABLE_SANITIZERS)
        target_link_options(nativekit_io PRIVATE "LINKER:-z,defs")
    endif()
    set_property(TARGET nativekit_io APPEND PROPERTY
        LINK_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/cmake/nativekit_io.exports")
endif()

set_target_properties(nativekit_io PROPERTIES
    CXX_VISIBILITY_PRESET hidden
    VISIBILITY_INLINES_HIDDEN YES
    VERSION ${PROJECT_VERSION}
    SOVERSION 0
)

# It has no dynamic_cast or typeid, so no RTTI either. With MSVC, _HAS_EXCEPTIONS stays at its default:
# its STL supports no other value outside the kernel, and under /EHs-c- calls std::terminate for what
# it would throw. /GR- keeps typeid of static types, which <functional> and <memory> use.
if(MSVC)
    target_compile_options(nativekit_io PRIVATE /GR-)
else()
    target_compile_options(nativekit_io PRIVATE
        $<$<COMPILE_LANGUAGE:CXX,OBJCXX>:-fno-rtti>)
endif()
if(NOT NK_BUILD_SHARED)
    # A program linked with --gc-sections or /OPT:REF keeps only the functions it reaches.
    foreach(target nativekit_io nk_libuv nk_llhttp)
        if(MSVC)
            target_compile_options(${target} PRIVATE /Gy /Gw)
        elseif(NOT APPLE)
            target_compile_options(${target} PRIVATE -ffunction-sections -fdata-sections)
        endif()
    endforeach()
endif()

if(MSVC)
    target_compile_options(nativekit_io PRIVATE /W4 /permissive-
        $<IF:$<BOOL:${NK_ENABLE_NO_EXCEPTIONS}>,/EHs-c-,/EHsc>)
else()
    target_compile_options(nativekit_io PRIVATE -Wall -Wextra -Wpedantic
        $<$<BOOL:${NK_ENABLE_NO_EXCEPTIONS}>:-fno-exceptions>)
    if(CMAKE_CXX_COMPILER_ID MATCHES "Clang")
        target_compile_options(nativekit_io PRIVATE
            -Wno-nullability-extension -Wno-nullability-completeness)
    endif()
endif()
if(NK_ENABLE_SANITIZERS AND CMAKE_CXX_COMPILER_ID MATCHES "Clang|GNU")
    target_compile_options(nativekit_io PRIVATE -fsanitize=address,undefined -fno-omit-frame-pointer)
    target_link_options(nativekit_io PRIVATE -fsanitize=address,undefined)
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
