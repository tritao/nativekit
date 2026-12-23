#include "nativekit.h"
#include "nativekit_gpu.h"
#include "nativekit_window.h"
#include "render_thread.h"

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <initializer_list>
#include <thread>

// Passes over more combinations of render targets than the GL backend keeps framebuffers for, and
// over targets destroyed and created again: each pass draws to its own targets, whichever
// framebuffer it is given.
namespace {

constexpr int TARGET_COUNT = 40;

struct TestResources {
    nkgpu_renderer renderer{};
    nkgpu_image targets[TARGET_COUNT]{};
    nk_surface surface = 0;
    nk_window window = 0;
    bool initialized = false;

    ~TestResources() {
        for (auto &target : targets)
            if (target.id)
                nkgpu_image_destroy(renderer, target);
        if (renderer.id)
            nkgpu_renderer_destroy(renderer);
        if (surface)
            nk_surface_destroy(surface);
        if (window)
            nk_window_destroy(window);
        if (initialized)
            nk_shutdown();
    }
};

bool expect_result(nkgpu_result actual, nkgpu_result expected, const char *expression) {
    if (actual == expected)
        return true;
    std::fprintf(stderr, "%s returned %d, expected %d: %s\n", expression, actual, expected,
                 nkgpu_last_error());
    return false;
}

bool wait_for_surface(nk_surface surface) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (std::chrono::steady_clock::now() < deadline) {
        nk_event event{};
        event.struct_size = sizeof(event);
        if (nk_poll_event(&event) != NK_OK)
            return false;
        const bool ready = event.kind == NK_EVENT_SURFACE_READY && event.source == surface;
        nk_event_release(&event);
        if (ready)
            return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return false;
}

bool read_pixel(TestResources &resources, nkgpu_image image, uint8_t out[4]) {
    nkgpu_image_readback_desc desc{};
    desc.struct_size = sizeof(desc);
    desc.image = image;
    desc.width = 1;
    desc.height = 1;
    nkgpu_readback readback{};
    if (!expect_result(nkgpu_readback_begin_image(resources.renderer, &desc, &readback), NKGPU_OK,
                       "nkgpu_readback_begin_image"))
        return false;
    nkgpu_readback_info info{};
    info.struct_size = sizeof(info);
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (std::chrono::steady_clock::now() < deadline) {
        if (nkgpu_readback_query(resources.renderer, readback, &info) != NKGPU_OK ||
            info.state != NKGPU_READBACK_PENDING)
            break;
        std::this_thread::yield();
    }
    uint32_t size = 0;
    const bool success =
        info.state == NKGPU_READBACK_READY && info.size == 4 &&
        nkgpu_readback_read(resources.renderer, readback, out, 4, &size) == NKGPU_OK && size == 4;
    nkgpu_readback_destroy(resources.renderer, readback);
    return success;
}

bool create_target(TestResources &resources, int index) {
    nkgpu_image_desc desc{};
    desc.struct_size = sizeof(desc);
    desc.width = 1;
    desc.height = 1;
    desc.format = NKGPU_IMAGEFORMAT_RGBA8;
    desc.usage = NKGPU_IMAGE_SAMPLED | NKGPU_IMAGE_RENDER_TARGET;
    return expect_result(
        nkgpu_image_create_desc(resources.renderer, &desc, &resources.targets[index]), NKGPU_OK,
        "nkgpu_image_create_desc");
}

// Clears target `index` to red `round`, green `index`, together with the next target when `pair`.
bool clear_target(TestResources &resources, int index, int round, bool pair) {
    nkgpu_render_pass_desc pass{};
    pass.struct_size = sizeof(pass);
    pass.color_count = pair ? 2 : 1;
    for (int offset = 0; offset < (pair ? 2 : 1); ++offset) {
        pass.colors[offset].image = resources.targets[index + offset];
        pass.colors[offset].action.load_action = NKGPU_LOADACTION_CLEAR;
        pass.colors[offset].action.store_action = NKGPU_STOREACTION_STORE;
        pass.colors[offset].action.clear_color = {round / 255.0f, (index + offset) / 255.0f, 0.0f,
                                                  1.0f};
    }
    return expect_result(nkgpu_begin_render_pass(resources.renderer, &pass), NKGPU_OK,
                         "nkgpu_begin_render_pass") &&
           expect_result(nkgpu_end_pass(resources.renderer), NKGPU_OK, "nkgpu_end_pass");
}

bool clear_and_check(TestResources &resources, int round, bool pairs) {
    if (!expect_result(nkgpu_frame_begin(resources.renderer), NKGPU_OK, "nkgpu_frame_begin"))
        return false;
    for (int index = 0; index < TARGET_COUNT; index += pairs ? 2 : 1)
        if (!clear_target(resources, index, round, pairs))
            return false;
    if (!expect_result(nkgpu_end_frame(resources.renderer), NKGPU_OK, "nkgpu_end_frame"))
        return false;
    for (int index = 0; index < TARGET_COUNT; ++index) {
        const uint8_t expected[4] = {uint8_t(round), uint8_t(index), 0, 255};
        uint8_t pixel[4]{};
        if (!read_pixel(resources, resources.targets[index], pixel))
            return false;
        if (std::memcmp(pixel, expected, 4) != 0) {
            std::fprintf(stderr, "round %d, target %d holds (%u,%u,%u,%u)\n", round, index,
                         pixel[0], pixel[1], pixel[2], pixel[3]);
            return false;
        }
    }
    return true;
}

} // namespace

int main() {
    TestResources resources;
    nk_init_options init{};
    init.struct_size = sizeof(init);
    init.api_version = NK_API_VERSION;
    init.render_thread = nkgpu_test_render_thread();
    if (nk_init(&init) != NK_OK)
        return 1;
    resources.initialized = true;

    nk_window_options window_options{};
    window_options.struct_size = sizeof(window_options);
    window_options.width = 64;
    window_options.height = 64;
    window_options.title = "NativeKit GPU attachment cache smoke";
    if (nk_window_create(&window_options, &resources.window) != NK_OK ||
        nkgpu_surface_create(resources.window, window_options.width, window_options.height,
                             &resources.surface) != NKGPU_OK ||
        !wait_for_surface(resources.surface) ||
        !expect_result(nkgpu_renderer_create(resources.surface, &resources.renderer), NKGPU_OK,
                       "nkgpu_renderer_create"))
        return 1;

    for (int index = 0; index < TARGET_COUNT; ++index)
        if (!create_target(resources, index))
            return 1;
    int round = 0;
    for (const bool pairs : {false, true, true, false})
        if (!clear_and_check(resources, ++round, pairs))
            return 1;
    for (int index = 0; index < TARGET_COUNT; index += 3) {
        nkgpu_image_destroy(resources.renderer, resources.targets[index]);
        resources.targets[index] = {};
        if (!create_target(resources, index))
            return 1;
    }
    for (const bool pairs : {true, false})
        if (!clear_and_check(resources, ++round, pairs))
            return 1;
    std::puts("attachment cache smoke passed");
    return 0;
}
