#ifndef NATIVEKIT_GPU_HEADLESS_CONTEXT_HPP
#define NATIVEKIT_GPU_HEADLESS_CONTEXT_HPP

#include "nativekit_graphics.h"

#include <cstddef>
#include <cstdint>

struct nk_gpu_headless_context;

bool nk_gpu_headless_create(nk_graphics_api api, nk_gpu_headless_context **out_ctx,
                            uint64_t *out_native_device, uint64_t *out_native_context,
                            char *err_buf, size_t err_size);

bool nk_gpu_headless_make_current(nk_gpu_headless_context *ctx, char *err_buf, size_t err_size);

void nk_gpu_headless_destroy(nk_gpu_headless_context *ctx);

#endif
