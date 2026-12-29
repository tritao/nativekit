#include "headless_context.hpp"

#include <cstdio>

bool nk_gpu_headless_create(nk_graphics_api, nk_gpu_headless_context **out_ctx, uint64_t *,
                            uint64_t *, char *err_buf, size_t err_size) {
    if (out_ctx)
        *out_ctx = nullptr;
    if (err_buf && err_size > 0)
        std::snprintf(err_buf, err_size, "headless GPU renderer is unsupported on this platform");
    return false;
}

bool nk_gpu_headless_make_current(nk_gpu_headless_context *, char *err_buf, size_t err_size) {
    if (err_buf && err_size > 0)
        std::snprintf(err_buf, err_size, "headless GPU renderer is unsupported on this platform");
    return false;
}

void nk_gpu_headless_destroy(nk_gpu_headless_context *) {}
