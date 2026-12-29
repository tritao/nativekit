#include "headless_context.hpp"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <d3d11.h>

#include <cstdio>
#include <new>

struct nk_gpu_headless_context {
    ID3D11Device *device = nullptr;
    ID3D11DeviceContext *context = nullptr;
};

static void set_err(char *buf, size_t size, const char *msg) {
    if (!buf || size == 0)
        return;
    std::snprintf(buf, size, "%s", msg ? msg : "headless D3D11 error");
}

bool nk_gpu_headless_create(nk_graphics_api api, nk_gpu_headless_context **out_ctx,
                            uint64_t *out_native_device, uint64_t *out_native_context,
                            char *err_buf, size_t err_size) {
    if (!out_ctx) {
        set_err(err_buf, err_size, "out_ctx is null");
        return false;
    }
    *out_ctx = nullptr;
    if (api != NK_GRAPHICS_D3D11) {
        set_err(err_buf, err_size, "unsupported graphics API for Windows headless D3D11");
        return false;
    }
    const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0};
    ID3D11Device *device = nullptr;
    ID3D11DeviceContext *context = nullptr;
    HRESULT hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, levels, 2,
                                   D3D11_SDK_VERSION, &device, nullptr, &context);
    if (FAILED(hr)) {
        hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, levels, 2,
                               D3D11_SDK_VERSION, &device, nullptr, &context);
    }
    if (FAILED(hr) || !device || !context) {
        if (context)
            context->Release();
        if (device)
            device->Release();
        set_err(err_buf, err_size, "D3D11CreateDevice failed for both hardware and WARP adapters");
        return false;
    }
    auto *ctx = new (std::nothrow) nk_gpu_headless_context();
    if (!ctx) {
        context->Release();
        device->Release();
        set_err(err_buf, err_size, "out of memory allocating headless D3D11 context");
        return false;
    }
    ctx->device = device;
    ctx->context = context;
    *out_ctx = ctx;
    if (out_native_device)
        *out_native_device = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(device));
    if (out_native_context)
        *out_native_context = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(context));
    return true;
}

bool nk_gpu_headless_make_current(nk_gpu_headless_context *ctx, char *err_buf, size_t err_size) {
    if (!ctx) {
        set_err(err_buf, err_size, "headless D3D11 context is null");
        return false;
    }
    return true;
}

void nk_gpu_headless_destroy(nk_gpu_headless_context *ctx) {
    if (!ctx)
        return;
    if (ctx->context)
        ctx->context->Release();
    if (ctx->device)
        ctx->device->Release();
    delete ctx;
}
