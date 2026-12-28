# Checks what a program and its nativekit_io load, and what the library exports (ADR 0021).
#   cmake -DPROGRAM=... -DLIBRARY=... -DNM=... -P headless_link.cmake

foreach(file "${PROGRAM}" "${LIBRARY}")
    execute_process(COMMAND ldd "${file}" OUTPUT_VARIABLE loaded RESULT_VARIABLE result)
    if(NOT result EQUAL 0)
        message(FATAL_ERROR "ldd ${file} failed")
    endif()
    message(STATUS "${file}\n${loaded}")
    if(loaded MATCHES "lib(gtk|gdk|X11|xcb|wayland|gio|glib|gobject|webkit|GL|EGL|vulkan|uv)[-.0-9a-zA-Z]*\\.so")
        message(FATAL_ERROR "${file} loads ${CMAKE_MATCH_0}")
    endif()
    if(loaded MATCHES "not found")
        message(FATAL_ERROR "${file} misses a library")
    endif()
endforeach()

execute_process(COMMAND "${NM}" -D --defined-only "${LIBRARY}"
    OUTPUT_VARIABLE symbols RESULT_VARIABLE result)
if(NOT result EQUAL 0)
    message(FATAL_ERROR "nm ${LIBRARY} failed")
endif()
if(symbols MATCHES " (uv_|llhttp_)[a-z_]*")
    message(FATAL_ERROR "${LIBRARY} exports${CMAKE_MATCH_0}")
endif()
if(NOT symbols MATCHES " nk_tcp_listen")
    message(FATAL_ERROR "${LIBRARY} doesn't export nk_tcp_listen")
endif()
