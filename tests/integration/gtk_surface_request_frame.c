#include "nativekit.h"
#include "nativekit_graphics.h"
#include "nativekit_window.h"
#include "nativekit_time.h"

#include <assert.h>
#include <unistd.h>

typedef struct frame_state {
    int count;
    int request_next;
    unsigned int work_us;
    nk_surface surface;
} frame_state;

static void NK_CALL on_frame(nk_surface surface, int32_t width, int32_t height, void *user_data) {
    frame_state *state = user_data;
    assert(surface != NK_INVALID_HANDLE && width > 0 && height > 0);
    ++state->count;
    if (state->work_us)
        usleep(state->work_us);
    if (state->request_next)
        assert(nk_surface_request_frame(surface) == NK_OK);
}

static void pump_frames(frame_state *state, int iterations) {
    for (int iteration = 0; iteration < iterations; ++iteration) {
        nk_event event = {0};
        event.struct_size = sizeof(event);
        assert(nk_poll_event(&event) == NK_OK);
        nk_event_release(&event);
        usleep(2000);
    }
}

static void pump_until_frames(frame_state *state, int expected) {
    for (int attempt = 0; attempt < 500 && state->count < expected; ++attempt) {
        nk_event event = {0};
        event.struct_size = sizeof(event);
        assert(nk_poll_event(&event) == NK_OK);
        nk_event_release(&event);
        usleep(1000);
    }
    assert(state->count >= expected);
}

/* An owner may build what it draws once the surface is ready and only then show the window. */
static void check_hidden_window(void) {
    nk_window_options window_options = {0};
    window_options.struct_size = sizeof(window_options);
    window_options.flags = NK_WINDOW_RESIZABLE | NK_WINDOW_HIDDEN;
    window_options.width = 320;
    window_options.height = 240;
    window_options.title = "NativeKit hidden window test";
    nk_window window = NK_INVALID_HANDLE;
    assert(nk_window_create(&window_options, &window) == NK_OK);
    nk_surface_options surface_options = {0};
    surface_options.struct_size = sizeof(surface_options);
    surface_options.api = NK_GRAPHICS_OPENGL;
    surface_options.width = 320;
    surface_options.height = 240;
    nk_surface surface = NK_INVALID_HANDLE;
    assert(nk_surface_create(window, &surface_options, &surface) == NK_OK);
    frame_state state = {0};
    assert(nk_surface_set_frame_mode(surface, NK_SURFACE_FRAME_ON_DEMAND) == NK_OK);
    assert(nk_surface_set_frame_callback(surface, on_frame, &state) == NK_OK);

    int ready = 0;
    for (int attempt = 0; attempt < 600; ++attempt) {
        if (attempt == 100) {
            assert(ready == 1 && state.count == 0);
            assert(nk_window_show(window, 1) == NK_OK);
            assert(nk_surface_request_frame(surface) == NK_OK);
        }
        nk_event event = {0};
        event.struct_size = sizeof(event);
        assert(nk_poll_event(&event) == NK_OK);
        ready += event.kind == NK_EVENT_SURFACE_READY && event.source == surface;
        nk_event_release(&event);
        usleep(1000);
    }
    assert(state.count >= 1);
    /* Showing the window does not announce it again. */
    assert(ready == 1);
    assert(nk_surface_set_frame_callback(surface, NULL, NULL) == NK_OK);
    assert(nk_surface_destroy(surface) == NK_OK);
    assert(nk_window_destroy(window) == NK_OK);
}

int main(void) {
    nk_init_options init = {0};
    init.struct_size = sizeof(init);
    init.api_version = NK_API_VERSION;
    assert(nk_init(&init) == NK_OK);
    check_hidden_window();

    nk_window_options window_options = {0};
    window_options.struct_size = sizeof(window_options);
    window_options.flags = NK_WINDOW_RESIZABLE;
    window_options.width = 320;
    window_options.height = 240;
    window_options.title = "NativeKit request-frame test";
    nk_window window = NK_INVALID_HANDLE;
    assert(nk_window_create(&window_options, &window) == NK_OK);

    nk_surface_options surface_options = {0};
    surface_options.struct_size = sizeof(surface_options);
    surface_options.api = NK_GRAPHICS_OPENGL;
    surface_options.width = 320;
    surface_options.height = 240;
    nk_surface surface = NK_INVALID_HANDLE;
    assert(nk_surface_create(window, &surface_options, &surface) == NK_OK);

    frame_state state = {0};
    state.surface = surface;
    assert(nk_surface_set_frame_callback(surface, on_frame, &state) == NK_OK);
    /* Continuous scheduling stays the default for game-loop callers. */
    pump_until_frames(&state, 1);
    pump_until_frames(&state, 3);

    assert(nk_surface_set_frame_mode(surface, NK_SURFACE_FRAME_ON_DEMAND) == NK_OK);
    /* Let the in-flight continuous frame settle, then verify the surface is idle. */
    pump_frames(&state, 40);
    const int idle_count = state.count;
    pump_frames(&state, 80);
    assert(state.count == idle_count);

    /* One request produces exactly one frame. */
    assert(nk_surface_request_frame(surface) == NK_OK);
    pump_until_frames(&state, idle_count + 1);
    const int requested_count = state.count;
    pump_frames(&state, 80);
    assert(state.count == requested_count);

    /* Requests made before the frame coalesce. */
    assert(nk_surface_request_frame(surface) == NK_OK);
    assert(nk_surface_request_frame(surface) == NK_OK);
    assert(nk_surface_request_frame(surface) == NK_OK);
    pump_until_frames(&state, requested_count + 1);
    const int coalesced_count = state.count;
    pump_frames(&state, 80);
    assert(state.count == coalesced_count);

    /* A frame that requests its successor keeps an animation running. */
    state.request_next = 1;
    assert(nk_surface_request_frame(surface) == NK_OK);
    pump_until_frames(&state, coalesced_count + 3);
    state.request_next = 0;
    pump_frames(&state, 80);

    /* It keeps running when its frames may overlap, and settles once they may not. */
    const int separate_count = state.count;
    assert(nk_surface_set_frame_overlap(NK_INVALID_HANDLE, 1) == NK_ERROR_INVALID_HANDLE);
    assert(nk_surface_set_frame_overlap(surface, 1) == NK_OK);
    state.request_next = 1;
    assert(nk_surface_request_frame(surface) == NK_OK);
    pump_until_frames(&state, separate_count + 3);
    state.request_next = 0;
    assert(nk_surface_set_frame_overlap(surface, 0) == NK_OK);
    pump_frames(&state, 80);
    const int settled_count = state.count;
    pump_frames(&state, 80);
    assert(state.count == settled_count);

    /* A direct frame callback is work too: waiting must return to the owner so
       simulation/background work runs before requesting the next frame. */
    const int before_wait = state.count;
    const double wait_started = nk_time_seconds();
    assert(nk_surface_request_frame(surface) == NK_OK);
    while (state.count == before_wait && nk_time_seconds() - wait_started < 0.5) {
        assert(nk_wait_events_timeout(1.0) == NK_OK);
        nk_event event = {0};
        event.struct_size = sizeof(event);
        assert(nk_poll_event(&event) == NK_OK);
        nk_event_release(&event);
    }
    assert(state.count == before_wait + 1);
    assert(nk_time_seconds() - wait_started < 0.5);
    pump_frames(&state, 80);
    assert(state.count == before_wait + 1);

    /* A slow self-requesting frame must yield to the owner between frames.
       Otherwise draining GTK can starve simulation/background work forever. */
    const int before_slow = state.count;
    state.work_us = 40000;
    state.request_next = 1;
    assert(nk_surface_request_frame(surface) == NK_OK);
    const double slow_started = nk_time_seconds();
    while (state.count < before_slow + 3 && nk_time_seconds() - slow_started < 1.0) {
        const int before_poll = state.count;
        nk_event event = {0};
        event.struct_size = sizeof(event);
        assert(nk_poll_event(&event) == NK_OK);
        nk_event_release(&event);
        assert(state.count <= before_poll + 1);
        usleep(1000);
    }
    assert(state.count == before_slow + 3);
    assert(nk_time_seconds() - slow_started < 1.0);
    state.request_next = 0;
    state.work_us = 0;
    pump_frames(&state, 80);
    const int after_slow = state.count;
    pump_frames(&state, 80);
    assert(state.count == after_slow);

    /* Continuous scheduling resumes when the application asks for it. */
    assert(nk_surface_set_frame_mode(surface, NK_SURFACE_FRAME_CONTINUOUS) == NK_OK);
    pump_until_frames(&state, after_slow + 2);

    assert(nk_surface_request_frame(surface) == NK_OK);
    assert(nk_surface_set_frame_mode(surface, (nk_surface_frame_mode)7) ==
           NK_ERROR_INVALID_ARGUMENT);
    assert(nk_surface_request_frame(NK_INVALID_HANDLE) == NK_ERROR_INVALID_HANDLE);
    assert(nk_surface_set_frame_mode(NK_INVALID_HANDLE, NK_SURFACE_FRAME_ON_DEMAND) ==
           NK_ERROR_INVALID_HANDLE);

    assert(nk_surface_set_frame_callback(surface, NULL, NULL) == NK_OK);
    assert(nk_surface_destroy(surface) == NK_OK);
    assert(nk_window_destroy(window) == NK_OK);
    nk_shutdown();
    return 0;
}
