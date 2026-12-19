/*
 * A frame the render thread drew can end after its surface closed: when the platform thread handles
 * its completion, and at shutdown when it never did. Neither may reach the images the surface's
 * render thread drew into, which closed with it.
 */
#include "nativekit.h"
#include "nativekit_graphics.h"
#include "nativekit_time.h"
#include "nativekit_window.h"

#include "core/frame_backend.hpp"

#include <atomic>
#include <cassert>
#include <chrono>
#include <memory>
#include <thread>

namespace {

std::atomic<int> drawn{0};

void pump_events(int iterations) {
    for (int iteration = 0; iteration < iterations; ++iteration) {
        nk_event event{};
        event.struct_size = sizeof(event);
        assert(nk_poll_event(&event) == NK_OK);
        nk_event_release(&event);
    }
}

nk_surface create_surface(nk_window window) {
    nk_surface_options options{};
    options.struct_size = sizeof(options);
    options.api = NK_GRAPHICS_OPENGL;
    options.width = 160;
    options.height = 120;
    nk_surface surface = NK_INVALID_HANDLE;
    assert(nk_surface_create(window, &options, &surface) == NK_OK);
    return surface;
}

/* Submits a frame on `surface` whose one step submits the target, as a renderer's does, and
   returns once the render thread has drawn it and queued its completion. */
nk_surface_frame submit_drawn_frame(nk_surface surface) {
    nk_surface_frame frame = NK_INVALID_HANDLE;
    nk_surface_frame_target target{};
    target.struct_size = sizeof(target);
    assert(nk_surface_acquire_frame(surface, &frame, &target) == NK_OK);
    auto execute = [](void *, const nk::core::FrameTicket &ticket) -> nk_result {
        const nk_result submitted = ticket.backend.submit(ticket);
        if (submitted == NK_OK)
            nk::core::mark_frame_render_submitted(ticket.frame);
        drawn.fetch_add(1);
        return submitted;
    };
    nk_surface_frame_step step = NK_INVALID_HANDLE;
    assert(nk::core::register_frame_step({std::make_shared<int>(0), execute}, &step) == NK_OK);
    const int before = drawn.load();
    assert(nk_surface_frame_submit(frame, &step, 1) == NK_OK);
    while (drawn.load() == before)
        std::this_thread::yield();
    /* The completion is queued just after the step returns. */
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    return frame;
}

} // namespace

int main() {
    nk_init_options init{};
    init.struct_size = sizeof(init);
    init.api_version = NK_API_VERSION;
    assert(nk_init(&init) == NK_OK);

    nk_window_options window_options{};
    window_options.struct_size = sizeof(window_options);
    window_options.width = 320;
    window_options.height = 240;
    window_options.title = "NativeKit frame after surface close test";
    nk_window window = NK_INVALID_HANDLE;
    assert(nk_window_create(&window_options, &window) == NK_OK);
    const nk_surface handled = create_surface(window);
    const nk_surface unhandled = create_surface(window);
    /* Let GTK realize both GL areas before frames are acquired. */
    pump_events(20);

    /* Completed after its surface closed: the completion still reports the frame. */
    const nk_surface_frame frame = submit_drawn_frame(handled);
    assert(nk_surface_destroy(handled) == NK_OK);
    bool completed = false;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (!completed && std::chrono::steady_clock::now() < deadline) {
        nk_event event{};
        event.struct_size = sizeof(event);
        assert(nk_poll_event(&event) == NK_OK);
        completed = event.kind == NK_EVENT_SURFACE_FRAME_COMPLETE && event.request_id == frame;
        nk_event_release(&event);
        if (!completed)
            assert(nk_wait_events_timeout(0.01) == NK_OK);
    }
    assert(completed);

    /* Never completed: shutdown ends the frame its surface left. */
    (void)submit_drawn_frame(unhandled);
    assert(nk_surface_destroy(unhandled) == NK_OK);
    assert(nk_window_destroy(window) == NK_OK);
    nk_shutdown();
    return 0;
}
