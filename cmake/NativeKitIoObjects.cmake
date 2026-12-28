# The core and I/O sources that are the same in nativekit and nativekit_io (ADR 0024), compiled once for both.
#
# A source belongs here when its object is the same in either: it may ask which system it is built for, but not which of
# the two libraries it is in (NK_HEADLESS), nor which desktop backend (NK_BACKEND_GTK, _WINDOWS, _MACOS), which only
# nativekit has. api.cpp, executor.cpp and time.cpp do ask, and are compiled in each library.

include(cmake/Libuv.cmake)
include(cmake/Llhttp.cmake)

add_library(nk_io_objects OBJECT
    src/core/error.cpp
    src/core/event_queue.cpp
    src/core/handle_registry.cpp
    src/core/library.cpp
    src/core/request.cpp
    src/core/resource.cpp
    src/core/task.cpp
    src/core/task_backend.cpp
    src/core/thread_name.cpp
    src/core/trace.cpp
    src/core/worker_pool.cpp
    src/net/net.cpp)

if(EMSCRIPTEN)
    target_sources(nk_io_objects PRIVATE
        src/io/io_net_unsupported.cpp
        src/net/http_server_unsupported.cpp
        src/net/net_fetch.cpp)
    target_compile_definitions(nk_io_objects PRIVATE NK_BACKEND_WEB=1)
else()
    target_sources(nk_io_objects PRIVATE
        src/io/dns.cpp
        src/io/io_loop.cpp
        src/io/io_stream.cpp
        src/io/io_support.cpp
        src/io/pipe.cpp
        src/io/tcp.cpp
        src/io/udp.cpp
        src/net/http_server.cpp)
endif()
if(NOT ANDROID AND NOT EMSCRIPTEN)
    target_sources(nk_io_objects PRIVATE src/core/resource_io.cpp)
endif()

# The system's HTTP client.
if(ANDROID)
    target_sources(nk_io_objects PRIVATE src/net/net_android.cpp)
    target_compile_definitions(nk_io_objects PRIVATE NK_BACKEND_ANDROID=1)
elseif(APPLE)
    target_sources(nk_io_objects PRIVATE src/net/net_urlsession.mm)
    target_compile_options(nk_io_objects PRIVATE
        $<$<COMPILE_LANGUAGE:OBJCXX>:-fobjc-arc>
        $<$<COMPILE_LANGUAGE:OBJCXX>:-fblocks>)
    set_target_properties(nk_io_objects PROPERTIES
        OBJCXX_STANDARD 17
        OBJCXX_STANDARD_REQUIRED YES)
    if(CMAKE_SYSTEM_NAME STREQUAL "iOS")
        target_compile_definitions(nk_io_objects PRIVATE NK_BACKEND_IOS=1)
        set_target_properties(nk_io_objects PROPERTIES XCODE_ATTRIBUTE_CLANG_ENABLE_OBJC_ARC YES)
    endif()
elseif(WIN32)
    target_sources(nk_io_objects PRIVATE src/net/net_winhttp.cpp)
elseif(UNIX AND NOT EMSCRIPTEN)
    # libcurl is opened when HTTP or a secure WebSocket is first used, so building needs no
    # curl development files and a system without libcurl reports both as unavailable.
    target_sources(nk_io_objects PRIVATE src/net/curl_runtime.cpp src/net/net_curl.cpp)
elseif(NOT EMSCRIPTEN)
    target_sources(nk_io_objects PRIVATE src/net/net_unsupported.cpp)
endif()

# What a library of core and I/O is compiled with, and the shared objects of one.
function(nk_core_options target)
    target_compile_features(${target} PRIVATE cxx_std_17)
    target_include_directories(${target}
        PUBLIC
            $<BUILD_INTERFACE:${NK_SOURCE_DIR}/include>
            $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>
        PRIVATE "${NK_SOURCE_DIR}/src")
    target_compile_definitions(${target} PRIVATE NK_BUILDING_LIBRARY
        $<$<BOOL:${NK_TRACE}>:NK_TRACE_ENABLED=1>)
    if(NOT NK_LIBRARY_TYPE STREQUAL "SHARED")
        target_compile_definitions(${target} PUBLIC NK_STATIC)
    endif()
    if(NOT EMSCRIPTEN)
        target_include_directories(${target} SYSTEM PRIVATE
            "${NK_LIBUV_INCLUDE_DIR}"
            "${NK_LLHTTP_INCLUDE_DIR}")
        if(NOT WIN32 AND CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang|AppleClang")
            target_compile_definitions(${target} PRIVATE "UV_EXTERN=__attribute__((visibility(\"hidden\")))")
        endif()
    endif()
endfunction()

function(nk_use_io_objects target)
    target_sources(${target} PRIVATE $<TARGET_OBJECTS:nk_io_objects>)
    if(NOT EMSCRIPTEN)
        target_sources(${target} PRIVATE $<TARGET_OBJECTS:nk_libuv> $<TARGET_OBJECTS:nk_llhttp>)
    endif()
    target_link_libraries(${target} PRIVATE ${NK_LIBUV_LIBRARIES} ${CMAKE_DL_LIBS})
    if(WIN32)
        target_link_libraries(${target} PRIVATE advapi32 bcrypt winhttp winmm ws2_32)
    elseif(APPLE)
        target_link_libraries(${target} PRIVATE "-framework CFNetwork" "-framework Foundation")
    elseif(EMSCRIPTEN)
        target_link_libraries(${target} PRIVATE websocket)
    endif()
endfunction()

nk_core_options(nk_io_objects)
if(NK_BUILD_CORE)
    nk_common_options(nk_io_objects)
else()
    # Nothing in nativekit_io alone needs RTTI; nativekit's backends do.
    nk_common_options(nk_io_objects NO_RTTI)
endif()
if(NK_LIBRARY_TYPE STREQUAL "SHARED")
    set_target_properties(nk_io_objects PROPERTIES POSITION_INDEPENDENT_CODE ON)
elseif(NOT APPLE AND NOT EMSCRIPTEN)
    # A program linked with --gc-sections or /OPT:REF keeps only the functions it reaches.
    foreach(target nk_io_objects nk_libuv nk_llhttp)
        nk_section_options(${target})
    endforeach()
endif()
