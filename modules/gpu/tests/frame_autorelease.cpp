/*
 * Offscreen frames on a thread that never drains an autorelease pool must not
 * keep their render targets alive. Sokol's Metal backend autoreleases each
 * frame's command buffer, encoders and pass descriptors, and a descriptor
 * retains its attachments; before the adapter drained a pool per frame, every
 * target a frame drew into stayed allocated (about 2 MB a frame here).
 */
#include "nativekit.h"
#include "nativekit_gpu.h"
#include "nativekit_window.h"

#include <mach/mach.h>

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <thread>

namespace {

uint64_t footprint() {
    task_vm_info_data_t info{};
    mach_msg_type_number_t count = TASK_VM_INFO_COUNT;
    if (task_info(mach_task_self(), TASK_VM_INFO, reinterpret_cast<task_info_t>(&info), &count) !=
        KERN_SUCCESS)
        return 0;
    return info.phys_footprint;
}

bool ok(nkgpu_result result, const char *operation) {
    if (result == NKGPU_OK)
        return true;
    std::fprintf(stderr, "frame autorelease: %s failed (%d): %s\n", operation,
                 static_cast<int>(result), nk_last_error());
    return false;
}

bool draw_frame(nkgpu_renderer renderer, int index) {
    nkgpu_image_desc desc{};
    desc.struct_size = sizeof(desc);
    desc.width = 1024;
    desc.height = 512;
    desc.format = NKGPU_IMAGEFORMAT_BGRA8;
    desc.usage = NKGPU_IMAGE_SAMPLED | NKGPU_IMAGE_RENDER_TARGET;
    nkgpu_image target{};
    if (!ok(nkgpu_image_create_desc(renderer, &desc, &target), "nkgpu_image_create_desc"))
        return false;
    nkgpu_render_pass_desc pass{};
    pass.struct_size = sizeof(pass);
    pass.color_count = 1;
    pass.colors[0].image = target;
    pass.colors[0].action.load_action = NKGPU_LOADACTION_CLEAR;
    pass.colors[0].action.store_action = NKGPU_STOREACTION_STORE;
    pass.colors[0].action.clear_color = {static_cast<float>(index % 5) / 5.0f, 0.0f, 0.0f, 1.0f};
    const bool drawn = ok(nkgpu_frame_begin(renderer), "nkgpu_frame_begin") &&
                       ok(nkgpu_begin_render_pass(renderer, &pass), "nkgpu_begin_render_pass") &&
                       ok(nkgpu_end_pass(renderer), "nkgpu_end_pass") &&
                       ok(nkgpu_end_frame(renderer), "nkgpu_end_frame");
    return ok(nkgpu_image_destroy(renderer, target), "nkgpu_image_destroy") && drawn;
}

} // namespace

int main() {
    nk_init_options init{};
    init.struct_size = sizeof(init);
    init.api_version = NK_API_VERSION;
    if (nk_init(&init) != NK_OK)
        return 1;
    nk_window_options options{};
    options.struct_size = sizeof(options);
    options.width = 64;
    options.height = 64;
    options.title = "NativeKit GPU frame autorelease";
    nk_window window{};
    nk_surface surface{};
    nkgpu_renderer renderer{};
    int status = 1;
    if (nk_window_create(&options, &window) == NK_OK &&
        ok(nkgpu_surface_create(window, options.width, options.height, &surface),
           "nkgpu_surface_create")) {
        for (int attempt = 0; attempt < 500 && !renderer.id; ++attempt) {
            nk_event event{};
            event.struct_size = sizeof(event);
            (void)nk_poll_event(&event);
            nk_event_release(&event);
            if (nkgpu_renderer_create(surface, &renderer) != NKGPU_OK)
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
    }
    if (!renderer.id) {
        std::fprintf(stderr, "frame autorelease: no renderer: %s\n", nk_last_error());
    } else {
        // Warm up Sokol's per-frame buffers and Metal's heaps before measuring.
        bool drawn = true;
        for (int index = 0; drawn && index < 60; ++index)
            drawn = draw_frame(renderer, index);
        const uint64_t before = footprint();
        constexpr int kFrames = 300;
        for (int index = 0; drawn && index < kFrames; ++index)
            drawn = draw_frame(renderer, index);
        const uint64_t after = footprint();
        const double growth_mb =
            (static_cast<double>(after) - static_cast<double>(before)) / (1024.0 * 1024.0);
        std::printf("frame autorelease: %d frames, footprint %.1f -> %.1f MB (%+.1f MB)\n",
                    kFrames, before / (1024.0 * 1024.0), after / (1024.0 * 1024.0), growth_mb);
        // A leaked 2 MB target per frame would grow the footprint by about 600 MB.
        if (drawn && growth_mb < 64.0)
            status = 0;
        else if (drawn)
            std::fprintf(stderr, "frame autorelease: offscreen frames kept their targets alive\n");
        nkgpu_renderer_destroy(renderer);
    }
    if (window)
        nk_window_destroy(window);
    nk_shutdown();
    return status;
}
