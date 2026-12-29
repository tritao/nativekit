#include "nativekit_gpu.h"

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <thread>
#include <vector>

namespace {

int fail(const char *step, nkgpu_result res) {
    std::fprintf(stderr, "headless_smoke FAILED at %s (result=%d, error=%s)\n", step,
                 static_cast<int>(res), nkgpu_last_error());
    return 1;
}

} // namespace

int run_once(uint8_t r_val, uint8_t g_val, uint8_t b_val) {
    // Verify headless creation works with zero windows, zero surfaces, and no DISPLAY.
    nkgpu_renderer renderer{};
    nkgpu_result r = nkgpu_renderer_create_headless(&renderer);
    if (r != NKGPU_OK)
        return fail("nkgpu_renderer_create_headless", r);

    // Windowed begin_frame must cleanly refuse on a headless renderer.
    if (nkgpu_begin_frame(renderer) != NKGPU_ERROR_UNSUPPORTED) {
        std::fprintf(stderr, "headless_smoke FAILED: nkgpu_begin_frame should return UNSUPPORTED\n");
        nkgpu_renderer_destroy(renderer);
        return 1;
    }

    constexpr uint32_t kSize = 32;
    nkgpu_image_desc img_desc{};
    img_desc.struct_size = sizeof(img_desc);
    img_desc.type = NKGPU_IMAGETYPE_2D;
    img_desc.format = NKGPU_IMAGEFORMAT_RGBA8;
    img_desc.width = kSize;
    img_desc.height = kSize;
    img_desc.mip_count = 1;
    img_desc.sample_count = 1;
    img_desc.layer_count = 1;
    img_desc.usage = NKGPU_IMAGE_RENDER_TARGET | NKGPU_IMAGE_SAMPLED;

    nkgpu_image color_image{};
    r = nkgpu_image_create_desc(renderer, &img_desc, &color_image);
    if (r != NKGPU_OK) {
        nkgpu_renderer_destroy(renderer);
        return fail("nkgpu_image_create_desc", r);
    }

    // Render an offscreen pass clearing to a distinctive RGBA color (64, 160, 224, 255).
    r = nkgpu_frame_begin(renderer);
    if (r != NKGPU_OK) {
        nkgpu_image_destroy(renderer, color_image);
        nkgpu_renderer_destroy(renderer);
        return fail("nkgpu_frame_begin", r);
    }

    nkgpu_render_pass_desc pass{};
    pass.struct_size = sizeof(pass);
    pass.color_count = 1;
    pass.colors[0].image = color_image;
    pass.colors[0].action.load_action = NKGPU_LOADACTION_CLEAR;
    pass.colors[0].action.store_action = NKGPU_STOREACTION_STORE;
    pass.colors[0].action.clear_color = {r_val / 255.0f, g_val / 255.0f, b_val / 255.0f, 1.0f};

    r = nkgpu_begin_render_pass(renderer, &pass);
    if (r != NKGPU_OK) {
        nkgpu_end_frame(renderer);
        nkgpu_image_destroy(renderer, color_image);
        nkgpu_renderer_destroy(renderer);
        return fail("nkgpu_begin_render_pass", r);
    }
    r = nkgpu_end_pass(renderer);
    if (r != NKGPU_OK) {
        nkgpu_end_frame(renderer);
        nkgpu_image_destroy(renderer, color_image);
        nkgpu_renderer_destroy(renderer);
        return fail("nkgpu_end_pass", r);
    }

    // Read back rendered pixels through the portable readback API.
    r = nkgpu_begin_copy_pass(renderer);
    if (r != NKGPU_OK) {
        nkgpu_end_frame(renderer);
        nkgpu_image_destroy(renderer, color_image);
        nkgpu_renderer_destroy(renderer);
        return fail("nkgpu_begin_copy_pass", r);
    }
    nkgpu_image_readback_desc rb_desc{};
    rb_desc.struct_size = sizeof(rb_desc);
    rb_desc.image = color_image;
    rb_desc.width = kSize;
    rb_desc.height = kSize;
    nkgpu_readback rb{};
    r = nkgpu_readback_begin_image(renderer, &rb_desc, &rb);
    if (r != NKGPU_OK) {
        nkgpu_end_pass(renderer);
        nkgpu_end_frame(renderer);
        nkgpu_image_destroy(renderer, color_image);
        nkgpu_renderer_destroy(renderer);
        return fail("nkgpu_readback_begin_image", r);
    }
    r = nkgpu_end_pass(renderer);
    if (r != NKGPU_OK) {
        nkgpu_end_frame(renderer);
        nkgpu_readback_destroy(renderer, rb);
        nkgpu_image_destroy(renderer, color_image);
        nkgpu_renderer_destroy(renderer);
        return fail("nkgpu_end_pass(copy)", r);
    }

    r = nkgpu_end_frame(renderer);
    if (r != NKGPU_OK) {
        nkgpu_readback_destroy(renderer, rb);
        nkgpu_image_destroy(renderer, color_image);
        nkgpu_renderer_destroy(renderer);
        return fail("nkgpu_end_frame", r);
    }

    nkgpu_readback_info info{};
    info.struct_size = sizeof(info);
    for (int attempt = 0; attempt < 200; ++attempt) {
        r = nkgpu_readback_query(renderer, rb, &info);
        if (r != NKGPU_OK)
            break;
        if (info.state != NKGPU_READBACK_PENDING)
            break;
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    if (r != NKGPU_OK || info.state != NKGPU_READBACK_READY || info.size != kSize * kSize * 4) {
        nkgpu_readback_destroy(renderer, rb);
        nkgpu_image_destroy(renderer, color_image);
        nkgpu_renderer_destroy(renderer);
        return fail("nkgpu_readback_query", r);
    }

    std::vector<uint8_t> pixels(info.size);
    uint32_t out_size = 0;
    r = nkgpu_readback_read(renderer, rb, pixels.data(), static_cast<uint32_t>(pixels.size()), &out_size);
    if (r != NKGPU_OK || out_size != pixels.size()) {
        nkgpu_readback_destroy(renderer, rb);
        nkgpu_image_destroy(renderer, color_image);
        nkgpu_renderer_destroy(renderer);
        return fail("nkgpu_readback_read", r);
    }

    const size_t mid = (kSize / 2 * kSize + kSize / 2) * 4;
    const int dr = std::abs(static_cast<int>(pixels[mid + 0]) - static_cast<int>(r_val));
    const int dg = std::abs(static_cast<int>(pixels[mid + 1]) - static_cast<int>(g_val));
    const int db = std::abs(static_cast<int>(pixels[mid + 2]) - static_cast<int>(b_val));
    const int da = std::abs(static_cast<int>(pixels[mid + 3]) - 255);
    if (dr > 2 || dg > 2 || db > 2 || da > 2) {
        std::fprintf(stderr, "headless_smoke FAILED: unexpected pixel (%u,%u,%u,%u)\n",
                     pixels[mid + 0], pixels[mid + 1], pixels[mid + 2], pixels[mid + 3]);
        nkgpu_readback_destroy(renderer, rb);
        nkgpu_image_destroy(renderer, color_image);
        nkgpu_renderer_destroy(renderer);
        return 1;
    }

    if (nkgpu_readback_destroy(renderer, rb) != NKGPU_OK ||
        nkgpu_image_destroy(renderer, color_image) != NKGPU_OK ||
        nkgpu_renderer_destroy(renderer) != NKGPU_OK) {
        return fail("cleanup", NKGPU_ERROR_UNKNOWN);
    }

    std::printf("nativekit_gpu_headless_smoke passed (%ux%u RGBA=(%u,%u,%u,%u))\n",
                kSize, kSize, pixels[mid + 0], pixels[mid + 1], pixels[mid + 2], pixels[mid + 3]);
    return 0;
}

int main() {
    if (const int first = run_once(64, 160, 224); first != 0)
        return first;
    return run_once(220, 96, 48);
}
