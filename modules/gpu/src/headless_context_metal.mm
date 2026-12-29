#include "headless_context.hpp"

#import <Metal/Metal.h>

#include <cstdio>
#include <new>

struct nk_gpu_headless_context {
    void *device = nullptr;
    void *queue = nullptr;
};

static void set_err(char *buf, size_t size, const char *msg) {
    if (!buf || size == 0)
        return;
    std::snprintf(buf, size, "%s", msg ? msg : "headless Metal error");
}

bool nk_gpu_headless_create(nk_graphics_api api, nk_gpu_headless_context **out_ctx,
                            uint64_t *out_native_device, uint64_t *out_native_context,
                            char *err_buf, size_t err_size) {
    if (!out_ctx) {
        set_err(err_buf, err_size, "out_ctx is null");
        return false;
    }
    *out_ctx = nullptr;
    if (api != NK_GRAPHICS_METAL) {
        set_err(err_buf, err_size, "unsupported graphics API for Apple headless Metal");
        return false;
    }
    id<MTLDevice> device = MTLCreateSystemDefaultDevice();
    if (!device) {
        set_err(err_buf, err_size, "MTLCreateSystemDefaultDevice returned nil");
        return false;
    }
    id<MTLCommandQueue> queue = [device newCommandQueue];
    if (!queue) {
        set_err(err_buf, err_size, "failed to create Metal command queue");
        return false;
    }
    auto *ctx = new (std::nothrow) nk_gpu_headless_context();
    if (!ctx) {
        set_err(err_buf, err_size, "out of memory allocating headless Metal context");
        return false;
    }
    ctx->device = (__bridge_retained void *)device;
    ctx->queue = (__bridge_retained void *)queue;
    *out_ctx = ctx;
    if (out_native_device)
        *out_native_device = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(ctx->device));
    if (out_native_context)
        *out_native_context = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(ctx->queue));
    return true;
}

bool nk_gpu_headless_make_current(nk_gpu_headless_context *ctx, char *err_buf, size_t err_size) {
    if (!ctx) {
        set_err(err_buf, err_size, "headless Metal context is null");
        return false;
    }
    return true;
}

void nk_gpu_headless_destroy(nk_gpu_headless_context *ctx) {
    if (!ctx)
        return;
    if (ctx->queue) {
        id<MTLCommandQueue> queue = (__bridge_transfer id<MTLCommandQueue>)ctx->queue;
        (void)queue;
    }
    if (ctx->device) {
        id<MTLDevice> device = (__bridge_transfer id<MTLDevice>)ctx->device;
        (void)device;
    }
    delete ctx;
}
