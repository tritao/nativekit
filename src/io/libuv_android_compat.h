#pragma once

/* Included ahead of every libuv source on Android (cmake/Libuv.cmake). libuv 1.51 calls
 * functions Bionic declares from API 24, and NativeKit supports API 23. */

#include <pthread.h>

#if __ANDROID_API__ < 24

#include <dlfcn.h>
#include <errno.h>
#include <ifaddrs.h>

/* Bionic defines this at every API level, and libuv takes it to mean pthread_barrier_* exist.
 * Without it libuv builds its own barrier. */
#undef PTHREAD_BARRIER_SERIAL_THREAD

/* A device on API 24 or later has these whatever level the library was built for. */
static inline int nk_uv_getifaddrs(struct ifaddrs **list) {
    int (*get)(struct ifaddrs **) = (int (*)(struct ifaddrs **))dlsym(RTLD_DEFAULT, "getifaddrs");
    if (!get) {
        errno = ENOSYS;
        return -1;
    }
    return get(list);
}

static inline void nk_uv_freeifaddrs(struct ifaddrs *list) {
    void (*release)(struct ifaddrs *) =
        (void (*)(struct ifaddrs *))dlsym(RTLD_DEFAULT, "freeifaddrs");
    if (release)
        release(list);
}

#define getifaddrs nk_uv_getifaddrs
#define freeifaddrs nk_uv_freeifaddrs

#endif
