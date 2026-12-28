# Private libuv object library for NativeKit's I/O loop (ADR 0020).
# Compiled with hidden symbol visibility so libuv never leaks into NativeKit's
# public C ABI or collides with another libuv in the host process.

if(EMSCRIPTEN)
    return()
endif()

set(NK_LIBUV_DIR "${NK_VENDOR_DIR}/libuv")
if(NOT EXISTS "${NK_LIBUV_DIR}/include/uv.h")
    message(FATAL_ERROR "libuv submodule is missing; run git submodule update --init")
endif()

set(NK_LIBUV_INCLUDE_DIR "${NK_LIBUV_DIR}/include")
set(_nk_uv_sources
    "${NK_LIBUV_DIR}/src/fs-poll.c"
    "${NK_LIBUV_DIR}/src/idna.c"
    "${NK_LIBUV_DIR}/src/inet.c"
    "${NK_LIBUV_DIR}/src/random.c"
    "${NK_LIBUV_DIR}/src/strscpy.c"
    "${NK_LIBUV_DIR}/src/strtok.c"
    "${NK_LIBUV_DIR}/src/thread-common.c"
    "${NK_LIBUV_DIR}/src/threadpool.c"
    "${NK_LIBUV_DIR}/src/timer.c"
    "${NK_LIBUV_DIR}/src/uv-common.c"
    "${NK_LIBUV_DIR}/src/uv-data-getter-setters.c"
    "${NK_LIBUV_DIR}/src/version.c"
)
set(_nk_uv_defines)
set(NK_LIBUV_LIBRARIES)

if(WIN32)
    list(APPEND _nk_uv_defines
        WIN32_LEAN_AND_MEAN
        _WIN32_WINNT=0x0A00
        _CRT_DECLARE_NONSTDC_NAMES=0)
    list(APPEND NK_LIBUV_LIBRARIES
        psapi user32 advapi32 iphlpapi userenv ws2_32 dbghelp ole32 shell32)
    list(APPEND _nk_uv_sources
        "${NK_LIBUV_DIR}/src/win/async.c"
        "${NK_LIBUV_DIR}/src/win/core.c"
        "${NK_LIBUV_DIR}/src/win/detect-wakeup.c"
        "${NK_LIBUV_DIR}/src/win/dl.c"
        "${NK_LIBUV_DIR}/src/win/error.c"
        "${NK_LIBUV_DIR}/src/win/fs.c"
        "${NK_LIBUV_DIR}/src/win/fs-event.c"
        "${NK_LIBUV_DIR}/src/win/getaddrinfo.c"
        "${NK_LIBUV_DIR}/src/win/getnameinfo.c"
        "${NK_LIBUV_DIR}/src/win/handle.c"
        "${NK_LIBUV_DIR}/src/win/loop-watcher.c"
        "${NK_LIBUV_DIR}/src/win/pipe.c"
        "${NK_LIBUV_DIR}/src/win/thread.c"
        "${NK_LIBUV_DIR}/src/win/poll.c"
        "${NK_LIBUV_DIR}/src/win/process.c"
        "${NK_LIBUV_DIR}/src/win/process-stdio.c"
        "${NK_LIBUV_DIR}/src/win/signal.c"
        "${NK_LIBUV_DIR}/src/win/snprintf.c"
        "${NK_LIBUV_DIR}/src/win/stream.c"
        "${NK_LIBUV_DIR}/src/win/tcp.c"
        "${NK_LIBUV_DIR}/src/win/tty.c"
        "${NK_LIBUV_DIR}/src/win/udp.c"
        "${NK_LIBUV_DIR}/src/win/util.c"
        "${NK_LIBUV_DIR}/src/win/winapi.c"
        "${NK_LIBUV_DIR}/src/win/winsock.c")
else()
    list(APPEND _nk_uv_defines _FILE_OFFSET_BITS=64 _LARGEFILE_SOURCE)
    if(NOT ANDROID)
        list(APPEND NK_LIBUV_LIBRARIES pthread)
    endif()
    list(APPEND _nk_uv_sources
        "${NK_LIBUV_DIR}/src/unix/async.c"
        "${NK_LIBUV_DIR}/src/unix/core.c"
        "${NK_LIBUV_DIR}/src/unix/dl.c"
        "${NK_LIBUV_DIR}/src/unix/fs.c"
        "${NK_LIBUV_DIR}/src/unix/getaddrinfo.c"
        "${NK_LIBUV_DIR}/src/unix/getnameinfo.c"
        "${NK_LIBUV_DIR}/src/unix/loop-watcher.c"
        "${NK_LIBUV_DIR}/src/unix/loop.c"
        "${NK_LIBUV_DIR}/src/unix/pipe.c"
        "${NK_LIBUV_DIR}/src/unix/poll.c"
        "${NK_LIBUV_DIR}/src/unix/process.c"
        "${NK_LIBUV_DIR}/src/unix/random-devurandom.c"
        "${NK_LIBUV_DIR}/src/unix/signal.c"
        "${NK_LIBUV_DIR}/src/unix/stream.c"
        "${NK_LIBUV_DIR}/src/unix/tcp.c"
        "${NK_LIBUV_DIR}/src/unix/thread.c"
        "${NK_LIBUV_DIR}/src/unix/tty.c"
        "${NK_LIBUV_DIR}/src/unix/udp.c")

    if(ANDROID)
        list(APPEND _nk_uv_defines _GNU_SOURCE)
        list(APPEND NK_LIBUV_LIBRARIES dl)
        list(APPEND _nk_uv_sources
            "${NK_LIBUV_DIR}/src/unix/linux.c"
            "${NK_LIBUV_DIR}/src/unix/procfs-exepath.c"
            "${NK_LIBUV_DIR}/src/unix/proctitle.c"
            "${NK_LIBUV_DIR}/src/unix/random-getentropy.c"
            "${NK_LIBUV_DIR}/src/unix/random-getrandom.c"
            "${NK_LIBUV_DIR}/src/unix/random-sysctl-linux.c")
    elseif(CMAKE_SYSTEM_NAME STREQUAL "Linux")
        list(APPEND _nk_uv_defines _GNU_SOURCE _POSIX_C_SOURCE=200112)
        list(APPEND NK_LIBUV_LIBRARIES dl rt m)
        list(APPEND _nk_uv_sources
            "${NK_LIBUV_DIR}/src/unix/linux.c"
            "${NK_LIBUV_DIR}/src/unix/procfs-exepath.c"
            "${NK_LIBUV_DIR}/src/unix/proctitle.c"
            "${NK_LIBUV_DIR}/src/unix/random-getrandom.c"
            "${NK_LIBUV_DIR}/src/unix/random-sysctl-linux.c")
    elseif(APPLE)
        list(APPEND _nk_uv_defines _DARWIN_UNLIMITED_SELECT=1 _DARWIN_USE_64_BIT_INODE=1)
        list(APPEND NK_LIBUV_LIBRARIES m)
        list(APPEND _nk_uv_sources
            "${NK_LIBUV_DIR}/src/unix/bsd-ifaddrs.c"
            "${NK_LIBUV_DIR}/src/unix/darwin-proctitle.c"
            "${NK_LIBUV_DIR}/src/unix/darwin.c"
            "${NK_LIBUV_DIR}/src/unix/fsevents.c"
            "${NK_LIBUV_DIR}/src/unix/kqueue.c"
            "${NK_LIBUV_DIR}/src/unix/proctitle.c"
            "${NK_LIBUV_DIR}/src/unix/random-getentropy.c")
    elseif(CMAKE_SYSTEM_NAME MATCHES "DragonFly|FreeBSD")
        list(APPEND NK_LIBUV_LIBRARIES m)
        list(APPEND _nk_uv_sources
            "${NK_LIBUV_DIR}/src/unix/bsd-ifaddrs.c"
            "${NK_LIBUV_DIR}/src/unix/bsd-proctitle.c"
            "${NK_LIBUV_DIR}/src/unix/freebsd.c"
            "${NK_LIBUV_DIR}/src/unix/kqueue.c"
            "${NK_LIBUV_DIR}/src/unix/posix-hrtime.c"
            "${NK_LIBUV_DIR}/src/unix/random-getrandom.c")
    endif()
endif()

add_library(nk_libuv OBJECT ${_nk_uv_sources})
set_target_properties(nk_libuv PROPERTIES
    C_STANDARD 11
    C_STANDARD_REQUIRED ON
    C_EXTENSIONS ON
    C_VISIBILITY_PRESET hidden
    POSITION_INDEPENDENT_CODE ON
)
target_include_directories(nk_libuv
    PRIVATE
        "${NK_LIBUV_DIR}/include"
        "${NK_LIBUV_DIR}/src"
)
target_compile_definitions(nk_libuv PRIVATE ${_nk_uv_defines})

if(ANDROID)
    # Stands in for what Bionic lacks below API 24.
    target_compile_options(nk_libuv PRIVATE
        "SHELL:-include \"${PROJECT_SOURCE_DIR}/src/io/libuv_android_compat.h\"")
endif()

# Override UV_EXTERN so static libuv objects never emit default-visibility symbols.
if(NOT WIN32 AND CMAKE_C_COMPILER_ID MATCHES "GNU|Clang|AppleClang")
    target_compile_definitions(nk_libuv PRIVATE "UV_EXTERN=__attribute__((visibility(\"hidden\")))")
endif()

if(MSVC)
    target_compile_options(nk_libuv PRIVATE /W0 /utf-8)
else()
    target_compile_options(nk_libuv PRIVATE -fno-strict-aliasing -w)
endif()

if(NK_ENABLE_SANITIZERS AND CMAKE_C_COMPILER_ID MATCHES "Clang|GNU")
    target_compile_options(nk_libuv PRIVATE -fsanitize=address,undefined -fno-omit-frame-pointer)
    target_compile_definitions(nk_libuv PRIVATE __ASAN__=1 __UBSAN__=1)
endif()
