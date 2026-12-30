#include "nativekit_canvas.h"
#include "nativekit_canvas_builder.h"

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <vector>

namespace {

int fail(const char *step, nkcanvas_result status) {
    std::fprintf(stderr, "headless_canvas_smoke FAILED at %s (status=%d)\n", step,
                 static_cast<int>(status));
    return 1;
}

bool near_rgba(const std::vector<uint8_t> &pixels, uint32_t width, uint32_t x, uint32_t y,
               uint8_t r, uint8_t g, uint8_t b, uint8_t a) {
    const size_t offset = (static_cast<size_t>(y) * width + x) * 4;
    return std::abs(static_cast<int>(pixels[offset + 0]) - static_cast<int>(r)) <= 4 &&
           std::abs(static_cast<int>(pixels[offset + 1]) - static_cast<int>(g)) <= 4 &&
           std::abs(static_cast<int>(pixels[offset + 2]) - static_cast<int>(b)) <= 4 &&
           std::abs(static_cast<int>(pixels[offset + 3]) - static_cast<int>(a)) <= 4;
}

} // namespace

int main() {
    nkcanvas_renderer renderer{};
    nkcanvas_result r = nkcanvas_renderer_create(&renderer);
    if (r != NKCANVAS_OK)
        return fail("nkcanvas_renderer_create", r);

    r = nkcanvas_renderer_prepare_headless(renderer);
    if (r != NKCANVAS_OK) {
        nkcanvas_renderer_destroy(renderer);
        return fail("nkcanvas_renderer_prepare_headless", r);
    }

    uint32_t gpu_id = 0;
    r = nkcanvas_renderer_get_gpu_renderer(renderer, &gpu_id);
    if (r != NKCANVAS_OK || gpu_id == 0) {
        nkcanvas_renderer_destroy(renderer);
        return fail("nkcanvas_renderer_get_gpu_renderer", r);
    }

    constexpr int32_t kWidth = 64;
    constexpr int32_t kHeight = 64;

    nkcanvas_resource red_paint{};
    nkcanvas_resource blue_paint{};
    nkcanvas_resource top_rect{};
    nkcanvas_resource bottom_rect{};
    if ((r = nkcanvas_paint_create_solid({0.85f, 0.15f, 0.15f, 1.0f}, &red_paint)) != NKCANVAS_OK ||
        (r = nkcanvas_paint_create_solid({0.10f, 0.35f, 0.90f, 1.0f}, &blue_paint)) !=
            NKCANVAS_OK) {
        nkcanvas_renderer_destroy(renderer);
        return fail("nkcanvas_paint_create_solid", r);
    }

    const nkcanvas_path_element top_elements[] = {
        {NKCANVAS_PATH_MOVE_TO, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f},
        {NKCANVAS_PATH_LINE_TO, static_cast<float>(kWidth), 0.0f, 0.0f, 0.0f, 0.0f, 0.0f},
        {NKCANVAS_PATH_LINE_TO, static_cast<float>(kWidth), static_cast<float>(kHeight / 2), 0.0f,
         0.0f, 0.0f, 0.0f},
        {NKCANVAS_PATH_LINE_TO, 0.0f, static_cast<float>(kHeight / 2), 0.0f, 0.0f, 0.0f, 0.0f},
        {NKCANVAS_PATH_CLOSE, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f}};
    const nkcanvas_path_element bottom_elements[] = {
        {NKCANVAS_PATH_MOVE_TO, 0.0f, static_cast<float>(kHeight / 2), 0.0f, 0.0f, 0.0f, 0.0f},
        {NKCANVAS_PATH_LINE_TO, static_cast<float>(kWidth), static_cast<float>(kHeight / 2), 0.0f,
         0.0f, 0.0f, 0.0f},
        {NKCANVAS_PATH_LINE_TO, static_cast<float>(kWidth), static_cast<float>(kHeight), 0.0f, 0.0f,
         0.0f, 0.0f},
        {NKCANVAS_PATH_LINE_TO, 0.0f, static_cast<float>(kHeight), 0.0f, 0.0f, 0.0f, 0.0f},
        {NKCANVAS_PATH_CLOSE, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f}};
    if ((r = nkcanvas_path_create(top_elements, 5, &top_rect)) != NKCANVAS_OK ||
        (r = nkcanvas_path_create(bottom_elements, 5, &bottom_rect)) != NKCANVAS_OK) {
        nkcanvas_renderer_destroy(renderer);
        return fail("nkcanvas_path_create", r);
    }

    nkcanvas_display_list list{};
    if ((r = nkcanvas_display_list_create(&list)) != NKCANVAS_OK) {
        nkcanvas_renderer_destroy(renderer);
        return fail("nkcanvas_display_list_create", r);
    }
    nkcanvas_builder cmd{};
    nkcanvas_builder_init(&cmd);
    nkcanvas_builder_set_paint(&cmd, red_paint);
    nkcanvas_builder_draw_path(&cmd, top_rect);
    nkcanvas_builder_set_paint(&cmd, blue_paint);
    nkcanvas_builder_draw_path(&cmd, bottom_rect);
    r = nkcanvas_builder_submit(&cmd, list);
    nkcanvas_builder_destroy(&cmd);
    if (r != NKCANVAS_OK) {
        nkcanvas_renderer_destroy(renderer);
        return fail("nkcanvas_display_list_submit", r);
    }

    nkcanvas_frame_info info{};
    info.struct_size = sizeof(info);
    info.logical_width = static_cast<float>(kWidth);
    info.logical_height = static_cast<float>(kHeight);
    info.framebuffer_width = kWidth;
    info.framebuffer_height = kHeight;
    info.pixel_scale = 1.0f;

    r = nkcanvas_renderer_render_frame_headless(renderer, list, &info);
    if (r != NKCANVAS_OK) {
        nkcanvas_renderer_destroy(renderer);
        return fail("nkcanvas_renderer_render_frame_headless", r);
    }

    std::vector<uint8_t> pixels(static_cast<size_t>(kWidth) * kHeight * 4);
    uint32_t written = 0;
    r = nkcanvas_renderer_read_headless_rgba(renderer, pixels.data(),
                                             static_cast<uint32_t>(pixels.size()), &written);
    if (r != NKCANVAS_OK || written != pixels.size()) {
        nkcanvas_renderer_destroy(renderer);
        return fail("nkcanvas_renderer_read_headless_rgba", r);
    }

    // Verify top half is red and bottom half is blue (top-left pixel origin).
    if (!near_rgba(pixels, kWidth, kWidth / 2, kHeight / 4, 217, 38, 38, 255)) {
        const size_t o = (static_cast<size_t>(kHeight / 4) * kWidth + kWidth / 2) * 4;
        std::fprintf(stderr, "headless_canvas_smoke FAILED: top pixel=(%u,%u,%u,%u)\n",
                     pixels[o], pixels[o + 1], pixels[o + 2], pixels[o + 3]);
        nkcanvas_renderer_destroy(renderer);
        return 1;
    }
    if (!near_rgba(pixels, kWidth, kWidth / 2, 3 * kHeight / 4, 26, 89, 230, 255)) {
        const size_t o = (static_cast<size_t>(3 * kHeight / 4) * kWidth + kWidth / 2) * 4;
        std::fprintf(stderr, "headless_canvas_smoke FAILED: bottom pixel=(%u,%u,%u,%u)\n",
                     pixels[o], pixels[o + 1], pixels[o + 2], pixels[o + 3]);
        nkcanvas_renderer_destroy(renderer);
        return 1;
    }

    nkcanvas_display_list_destroy(list);
    nkcanvas_resource_destroy(top_rect);
    nkcanvas_resource_destroy(bottom_rect);
    nkcanvas_resource_destroy(red_paint);
    nkcanvas_resource_destroy(blue_paint);
    nkcanvas_renderer_destroy(renderer);

    std::printf("nativekit_canvas_headless_smoke passed (%dx%d top=red bottom=blue, gpu=%u)\n",
                kWidth, kHeight, gpu_id);
    return 0;
}
