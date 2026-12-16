#ifndef NATIVEKIT_GPU_TESTS_RENDER_THREAD_H
#define NATIVEKIT_GPU_TESTS_RENDER_THREAD_H

#include "nativekit.h"

/* These tests draw with the GPU API outside surface frames, on the thread that called nk_init.
 * GTK's GL contexts belong to its UI thread, so there they ask GTK to render on it; the other
 * backends render only on their default thread (docs/api.md, Logical executors). */
static inline nk_render_thread nkgpu_test_render_thread(void) {
#if defined(__linux__) && !defined(__ANDROID__)
    return NK_RENDER_THREAD_UI;
#else
    return NK_RENDER_THREAD_DEFAULT;
#endif
}

#endif
