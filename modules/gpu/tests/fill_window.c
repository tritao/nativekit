#include "nativekit_gpu.h"
#include "nativekit_time.h"
#include "nativekit_window.h"
#include "render_thread.h"

#include <stdio.h>
#include <string.h>

static int32_t previous_width = -1, previous_height = -1;

/* Windows sets a window's outer bounds, so there the client size only has to change; elsewhere it
   must match. */
static int has_size(int32_t w, int32_t h, int width, int height) {
#if defined(_WIN32)
    (void)width;
    (void)height;
    return w != previous_width || h != previous_height;
#else
    return w == width && h == height;
#endif
}

/* The surface's framebuffer size. The Windows test window is hidden, and a hidden surface reports
   none, so there it comes from the last resize event, and before the first resize only the window
   is checked. */
static int surface_size(nk_surface surface, const nk_surface_resize_event *last, int resized,
                        int32_t window_w, int32_t window_h, int32_t *width, int32_t *height) {
#if defined(_WIN32)
    (void)surface;
    *width = resized ? last->framebuffer_width : window_w;
    *height = resized ? last->framebuffer_height : window_h;
    return 1;
#else
    (void)last;
    (void)resized;
    (void)window_w;
    (void)window_h;
    return nk_surface_get_framebuffer_size(surface, width, height) == NK_OK;
#endif
}

/* Waits until the surface fills the window. After a resize, the last NK_EVENT_SURFACE_RESIZE must
   also carry the window's logical size and framebuffer size. */
static int matches_window(nk_window window, nk_surface surface, int width, int height,
                          int resized) {
    int32_t w = 0, h = 0, window_w = 0, window_h = 0, surface_w = 0, surface_h = 0;
    nk_surface_resize_event last = {0};
    int resize_seen = 0;
    for (int attempt = 0; attempt < 100; ++attempt) {
        nk_event event = {0};
        event.struct_size = sizeof(event);
        if (nk_poll_event(&event) != NK_OK)
            return 0;
        if (event.kind == NK_EVENT_SURFACE_RESIZE && event.source == surface &&
            event.data_size >= sizeof(last)) {
            memcpy(&last, event.data, sizeof(last));
            resize_seen = 1;
        }
        nk_event_release(&event);
        if (nk_window_get_size(window, &w, &h) == NK_OK && has_size(w, h, width, height) &&
            nk_window_get_framebuffer_size(window, &window_w, &window_h) == NK_OK &&
            surface_size(surface, &last, resized, window_w, window_h, &surface_w, &surface_h) &&
            window_w > 0 && window_h > 0 && window_w == surface_w && window_h == surface_h &&
            (!resized ||
             (resize_seen && last.width == w && last.height == h &&
              last.framebuffer_width == window_w && last.framebuffer_height == window_h))) {
            previous_width = w;
            previous_height = h;
            return 1;
        }
        if (nk_wait_events_timeout(0.02) != NK_OK)
            return 0;
    }
    fprintf(stderr,
            "Expected %dx%d; window %dx%d, framebuffer %dx%d, surface %dx%d, last surface resize%s "
            "%dx%d (%dx%d)\n",
            width, height, w, h, window_w, window_h, surface_w, surface_h,
            resize_seen ? "" : " (none)", last.width, last.height, last.framebuffer_width,
            last.framebuffer_height);
    return 0;
}

int main(void) {
    nk_init_options init = {0};
    init.struct_size = sizeof(init);
    init.api_version = NK_API_VERSION;
    init.render_thread = nkgpu_test_render_thread();
    if (nk_init(&init) != NK_OK)
        return 1;

    nk_window window = NK_INVALID_HANDLE;
    nk_surface surface = NK_INVALID_HANDLE;
    nk_window_options window_options = {0};
    window_options.struct_size = sizeof(window_options);
    window_options.title = "NativeKit window-filling surface";
    window_options.flags = NK_WINDOW_RESIZABLE;
#if defined(_WIN32)
    /* A hidden Windows window still gets WM_SIZE, so the test opens nothing on the desktop. */
    window_options.flags |= NK_WINDOW_HIDDEN;
#endif
    window_options.width = 240;
    window_options.height = 180;

    nk_surface_options surface_options = {0};
    surface_options.struct_size = sizeof(surface_options);
    surface_options.api = nkgpu_default_graphics_api();
    surface_options.flags = NK_SURFACE_FILL_WINDOW;
    surface_options.x = 9;
    surface_options.y = 11;
    surface_options.width = 64;
    surface_options.height = 64;
    if (surface_options.api == NK_GRAPHICS_OPENGL) {
        surface_options.major_version = 3;
        surface_options.minor_version = 3;
        surface_options.flags |= NK_SURFACE_FORWARD_COMPATIBLE;
    }

    const int passed = nk_window_create(&window_options, &window) == NK_OK &&
                       nk_surface_create(window, &surface_options, &surface) == NK_OK &&
                       matches_window(window, surface, 240, 180, 0) &&
                       nk_window_set_bounds(window, 0, 0, 320, 230) == NK_OK &&
                       matches_window(window, surface, 320, 230, 1) &&
                       nk_window_set_bounds(window, 0, 0, 200, 150) == NK_OK &&
                       matches_window(window, surface, 200, 150, 1);
    if (!passed)
        fprintf(stderr, "%s\n", nk_last_error());

    if (surface != NK_INVALID_HANDLE)
        nk_surface_destroy(surface);
    if (window != NK_INVALID_HANDLE)
        nk_window_destroy(window);
    nk_shutdown();
    return passed ? 0 : 1;
}
