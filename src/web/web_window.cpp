#include "web/web_internal.h"

namespace nk::web_backend {

void queue_window_state(WebWindowResource &window) {
    nk_window_state payload{sizeof(payload), 0, {0, 0}};
    if (window.visible)
        payload.flags |= NK_WINDOW_STATE_VISIBLE;
    if (window.focused)
        payload.flags |= NK_WINDOW_STATE_ACTIVE;
    if (window.fullscreen)
        payload.flags |= NK_WINDOW_STATE_FULLSCREEN;
    nk::core::QueuedEvent event;
    event.kind = NK_EVENT_WINDOW_STATE_CHANGED;
    event.source = window.handle;
    event.data = bytes_of(payload);
    nk::core::push_event(std::move(event));
}

static void queue_surface_resize(WebSurfaceResource &surface) {
    const nk_surface_resize_event payload{surface.width, surface.height, surface.framebuffer_width,
                                          surface.framebuffer_height};
    nk::core::QueuedEvent event;
    event.kind = NK_EVENT_SURFACE_RESIZE;
    event.source = surface.handle;
    event.data = bytes_of(payload);
    nk::core::push_event(std::move(event));
}

void apply_canvas_size(WebWindowResource &window, const nk::web::CanvasSize &size) {
    const bool logical_changed = window.width != size.width || window.height != size.height;
    const bool framebuffer_changed = window.framebuffer_width != size.framebuffer_width ||
                                     window.framebuffer_height != size.framebuffer_height;
    const bool scale_changed = window.scale != size.scale;
    window.width = size.width;
    window.height = size.height;
    window.framebuffer_width = size.framebuffer_width;
    window.framebuffer_height = size.framebuffer_height;
    window.scale = size.scale;

    if (logical_changed) {
        const nk_window_resize_event payload{window.width, window.height};
        nk::core::QueuedEvent event;
        event.kind = NK_EVENT_WINDOW_RESIZE;
        event.source = window.handle;
        event.data = bytes_of(payload);
        nk::core::push_event(std::move(event));
    }
    if (framebuffer_changed) {
        const nk_window_framebuffer_resize_event payload{window.framebuffer_width,
                                                         window.framebuffer_height};
        nk::core::QueuedEvent event;
        event.kind = NK_EVENT_WINDOW_FRAMEBUFFER_RESIZE;
        event.source = window.handle;
        event.data = bytes_of(payload);
        nk::core::push_event(std::move(event));
    }
    if (scale_changed) {
        const nk_window_scale_event payload{window.scale};
        nk::core::QueuedEvent event;
        event.kind = NK_EVENT_WINDOW_SCALE_CHANGED;
        event.source = window.handle;
        event.data = bytes_of(payload);
        nk::core::push_event(std::move(event));
    }

    for (const nk_handle surface_handle : window.surfaces) {
        auto surface = get_surface(surface_handle);
        if (!surface)
            continue;
        if (surface->width != window.width || surface->height != window.height ||
            surface->framebuffer_width != window.framebuffer_width ||
            surface->framebuffer_height != window.framebuffer_height) {
            surface->width = window.width;
            surface->height = window.height;
            surface->framebuffer_width = window.framebuffer_width;
            surface->framebuffer_height = window.framebuffer_height;
            queue_surface_resize(*surface);
            // Canvas size is polled on input and frame submission. Only a resize changes
            // the projection here. Visibility, focus and tree edits publish separately.
            if (nk::web_hooks::accessibility_publish)
                nk::web_hooks::accessibility_publish(surface.get(), nullptr, {});
        }
    }
}

void sync_canvas_size(WebWindowResource &window) {
    nk::web::CanvasSize size{};
    if (nk::web::canvas_size(window.selector.c_str(), &size)) {
        if (size.framebuffer_width != window.framebuffer_width ||
            size.framebuffer_height != window.framebuffer_height)
            nk::web::set_canvas_framebuffer_size(window.selector.c_str(), size);
        apply_canvas_size(window, size);
    }
}

void update_canvas_visibility(WebWindowResource &window) {
    const bool surface_visible =
        std::any_of(window.surfaces.begin(), window.surfaces.end(), [](nk_handle handle) {
            const auto surface = get_surface(handle);
            return surface && surface->visible;
        });
    nk::web::set_canvas_visible(window.selector.c_str(), window.visible && surface_visible);
}

} // namespace nk::web_backend

using namespace nk::web_backend;

extern "C" {

nk_result NK_CALL nk_window_set_drop_enabled(nk_handle handle, nk_bool enabled) {
    if (const auto result = nk::core::require_ui_thread(); result != NK_OK)
        return result;
    auto window = get_window(handle);
    if (!window)
        return invalid_handle("invalid web window handle");
    window->drops_enabled = enabled != 0;
    nk::web::set_drop_handlers(window->selector.c_str(), window->handle, window->drops_enabled);
    return NK_OK;
}

nk_result NK_CALL nk_window_create(const nk_window_options *options, nk_handle *out_window) {
    return nk::core::result_boundary(
        "unexpected error while creating web window", [&]() -> nk_result {
            if (const auto result = nk::core::require_ui_thread(); result != NK_OK)
                return result;
            if (!options || options->struct_size < sizeof(nk_window_options) || !out_window ||
                options->width <= 0 || options->height <= 0)
                return invalid_argument("invalid web window options");
            if (options->owner != NK_INVALID_HANDLE || (options->flags & NK_WINDOW_MODAL))
                return unsupported("owned and modal web windows are not supported");
            auto window = std::make_shared<WebWindowResource>();
            window->generation = nk::core::runtime_generation();
            window->title = options->title ? options->title : "";
            window->visible = (options->flags & NK_WINDOW_HIDDEN) == 0;
            window->resizable = (options->flags & NK_WINDOW_RESIZABLE) != 0;
            window->last_display_orientation = nk::web::display_orientation();
            const auto handle = nk::core::handles().insert(nk::core::ResourceType::window, window);
            if (handle == NK_INVALID_HANDLE)
                return NK_ERROR_OUT_OF_MEMORY;
            window->handle = handle;
            window->owned_canvas = !web_windows.empty();
            window->selector = window->owned_canvas
                                   ? "#nativekit-window-" + std::to_string(window->handle)
                                   : nk::web::canvas_selector();
            if (!nk::web::create_canvas(window->selector.c_str(), window->owned_canvas,
                                        options->width, options->height) ||
                !nk::web::set_canvas_size(window->selector.c_str(), options->width,
                                          options->height)) {
                nk::web::destroy_canvas(window->selector.c_str(), window->owned_canvas);
                nk::core::handles().erase(handle, nk::core::ResourceType::window);
                return NK_ERROR_UNKNOWN;
            }
            if (!install_window_callbacks(*window)) {
                nk::web::destroy_canvas(window->selector.c_str(), window->owned_canvas);
                nk::core::handles().erase(handle, nk::core::ResourceType::window);
                return NK_ERROR_UNKNOWN;
            }
            web_windows.insert(handle);
            nk::web::set_canvas_size_limits(window->selector.c_str(), 0, 0, 0, 0);
            nk::web::set_canvas_aspect_ratio(window->selector.c_str(), 0, 0);
            nk::web::set_canvas_resizable(window->selector.c_str(), window->resizable);
            nk::web::set_canvas_opacity(window->selector.c_str(), window->opacity);
            nk::web::set_canvas_mouse_passthrough(window->selector.c_str(),
                                                  window->mouse_passthrough);
            nk::web::set_canvas_visible(window->selector.c_str(), window->visible);
            if (!window->title.empty())
                nk::web::set_title(window->title.c_str());
            nk::web::CanvasSize size{};
            nk::web::canvas_size(window->selector.c_str(), &size);
            apply_canvas_size(*window, size);
            queue_window_state(*window);
            *out_window = handle;
            return NK_OK;
        });
}

nk_result NK_CALL nk_window_destroy(nk_handle handle) {
    return nk::core::result_boundary(
        "unexpected error while destroying web window", [&]() -> nk_result {
            if (const auto result = nk::core::require_ui_thread(); result != NK_OK)
                return result;
            auto window = get_window(handle);
            if (!window)
                return invalid_handle("invalid web window handle");
            const auto surfaces = window->surfaces;
            for (const auto surface : surfaces)
                nk_surface_destroy(surface);
            destroy_child_webviews(handle);
            nk::web::remove_callbacks(window->selector.c_str(), window->handle);
            nk::web::destroy_canvas(window->selector.c_str(), window->owned_canvas);
            web_windows.erase(handle);
            if (web_windows.empty())
                shutdown_web();
            if (!nk::core::handles().erase(handle, nk::core::ResourceType::window))
                return invalid_handle("web window was already destroyed");
            return NK_OK;
        });
}

nk_result NK_CALL nk_window_show(nk_handle handle, nk_bool visible) {
    if (const auto result = nk::core::require_ui_thread(); result != NK_OK)
        return result;
    auto window = get_window(handle);
    if (!window)
        return invalid_handle("invalid web window handle");
    window->visible = visible != 0;
    if (window->surfaces.empty())
        nk::web::set_canvas_visible(window->selector.c_str(), window->visible);
    else
        update_canvas_visibility(*window);
    for (const auto surface_handle : window->surfaces) {
        if (auto surface = get_surface(surface_handle))
            if (nk::web_hooks::accessibility_visible)
                nk::web_hooks::accessibility_visible(surface->handle,
                                                     window->visible && surface->visible);
    }
    queue_window_state(*window);
    return NK_OK;
}

nk_result NK_CALL nk_window_set_title(nk_handle handle, const char *title) {
    if (const auto result = nk::core::require_ui_thread(); result != NK_OK)
        return result;
    if (!title)
        return invalid_argument("web window title is null");
    auto window = get_window(handle);
    if (!window)
        return invalid_handle("invalid web window handle");
    window->title = title;
    return nk::web::set_title(window->title.c_str()) ? NK_OK : NK_ERROR_UNKNOWN;
}

nk_result NK_CALL nk_window_set_icons(nk_handle, const uint8_t *, uint32_t, const nk_icon_image *,
                                      uint32_t) {
    return NK_ERROR_UNSUPPORTED;
}

nk_result NK_CALL nk_window_set_bounds(nk_handle handle, int32_t x, int32_t y, int32_t width,
                                       int32_t height) {
    if (const auto result = nk::core::require_ui_thread(); result != NK_OK)
        return result;
    if (x != 0 || y != 0)
        return unsupported("browser canvas positions are controlled by the page");
    if (width <= 0 || height <= 0)
        return invalid_argument("web window size must be positive");
    auto window = get_window(handle);
    if (!window)
        return invalid_handle("invalid web window handle");
    if (!nk::web::set_canvas_size(window->selector.c_str(), width, height))
        return NK_ERROR_UNKNOWN;
    sync_canvas_size(*window);
    return NK_OK;
}

nk_result NK_CALL nk_window_get_scale(nk_handle handle, float *out_scale) {
    if (const auto result = nk::core::require_ui_thread(); result != NK_OK)
        return result;
    if (!out_scale)
        return invalid_argument("web window scale output is null");
    auto window = get_window(handle);
    if (!window)
        return invalid_handle("invalid web window handle");
    sync_canvas_size(*window);
    *out_scale = window->scale;
    return NK_OK;
}

nk_result NK_CALL nk_window_get_state(nk_handle handle, nk_window_state *out_state) {
    if (const auto result = nk::core::require_ui_thread(); result != NK_OK)
        return result;
    if (!out_state || out_state->struct_size < sizeof(nk_window_state))
        return invalid_argument("invalid web window state output");
    auto window = get_window(handle);
    if (!window)
        return invalid_handle("invalid web window handle");
    const auto size = out_state->struct_size;
    *out_state = {size, 0, {0, 0}};
    if (window->visible)
        out_state->flags |= NK_WINDOW_STATE_VISIBLE;
    if (window->focused)
        out_state->flags |= NK_WINDOW_STATE_ACTIVE;
    if (window->fullscreen)
        out_state->flags |= NK_WINDOW_STATE_FULLSCREEN;
    return NK_OK;
}

nk_result NK_CALL nk_window_is_focused(nk_handle handle, nk_bool *out_focused) {
    if (const auto result = nk::core::require_ui_thread(); result != NK_OK)
        return result;
    if (!out_focused)
        return invalid_argument("web window focus output is null");
    auto window = get_window(handle);
    if (!window)
        return invalid_handle("invalid web window handle");
    *out_focused = window->focused ? 1u : 0u;
    return NK_OK;
}

nk_result NK_CALL nk_window_is_visible(nk_handle handle, nk_bool *out_visible) {
    if (const auto result = nk::core::require_ui_thread(); result != NK_OK)
        return result;
    if (!out_visible)
        return invalid_argument("web window visibility output is null");
    auto window = get_window(handle);
    if (!window)
        return invalid_handle("invalid web window handle");
    *out_visible = window->visible ? 1u : 0u;
    return NK_OK;
}

nk_result NK_CALL nk_window_minimize(nk_handle) {
    return unsupported("browser canvases cannot be minimized by NativeKit");
}
nk_result NK_CALL nk_window_maximize(nk_handle) {
    return unsupported("browser canvases cannot be maximized by NativeKit");
}
nk_result NK_CALL nk_window_restore(nk_handle) {
    return unsupported("browser canvases cannot be restored by NativeKit");
}
nk_result NK_CALL nk_window_activate(nk_handle) {
    return unsupported("browser canvas activation is controlled by the page");
}

nk_result NK_CALL nk_window_set_fullscreen(nk_handle handle, nk_bool enabled) {
    if (const auto result = nk::core::require_ui_thread(); result != NK_OK)
        return result;
    auto window = get_window(handle);
    if (!window)
        return invalid_handle("invalid web window handle");
    const bool success = enabled ? nk::web::request_fullscreen(window->selector.c_str())
                                 : nk::web::exit_fullscreen();
    if (!success)
        return unsupported("fullscreen requires a browser gesture and page permission");
    window->fullscreen = enabled != 0;
    queue_window_state(*window);
    return NK_OK;
}

nk_result NK_CALL nk_window_request_attention(nk_handle) {
    return unsupported("browser canvases have no window-manager attention state");
}

nk_result NK_CALL nk_window_set_size_limits(nk_handle handle, const nk_window_size_limits *limits) {
    if (const auto result = nk::core::require_ui_thread(); result != NK_OK)
        return result;
    if (!limits || limits->struct_size < sizeof(*limits) || limits->min_width < 0 ||
        limits->min_height < 0 || limits->max_width < 0 || limits->max_height < 0 ||
        (limits->max_width && limits->max_width < limits->min_width) ||
        (limits->max_height && limits->max_height < limits->min_height))
        return invalid_argument("invalid web window size limits");
    auto window = get_window(handle);
    if (!window)
        return invalid_handle("invalid web window handle");
    window->min_width = limits->min_width;
    window->min_height = limits->min_height;
    window->max_width = limits->max_width;
    window->max_height = limits->max_height;
    nk::web::set_canvas_size_limits(window->selector.c_str(), window->min_width, window->min_height,
                                    window->max_width, window->max_height);
    return NK_OK;
}

nk_result NK_CALL nk_window_get_native(nk_handle, nk_native_window *) {
    return unsupported("browser windows have no NativeKit native-window descriptor");
}

nk_result NK_CALL nk_window_wrap_native(const nk_native_window *, nk_handle *) {
    return unsupported("browser windows cannot wrap native-window descriptors");
}

nk_result NK_CALL nk_window_get_content_scale(nk_handle handle,
                                              nk_window_content_scale *out_scale) {
    if (const auto result = nk::core::require_ui_thread(); result != NK_OK)
        return result;
    if (!out_scale || out_scale->struct_size < sizeof(nk_window_content_scale))
        return invalid_argument("invalid web content-scale output");
    auto window = get_window(handle);
    if (!window)
        return invalid_handle("invalid web window handle");
    sync_canvas_size(*window);
    const auto size = out_scale->struct_size;
    *out_scale = {size, window->scale, window->scale, 0, {0, 0}};
    return NK_OK;
}

nk_result NK_CALL nk_window_get_position(nk_handle handle, int32_t *out_x, int32_t *out_y) {
    if (const auto result = nk::core::require_ui_thread(); result != NK_OK)
        return result;
    if (!out_x || !out_y)
        return invalid_argument("invalid web window-position output");
    auto window = get_window(handle);
    if (!window)
        return invalid_handle("invalid web window handle");
    *out_x = window->x;
    *out_y = window->y;
    return NK_OK;
}

nk_result NK_CALL nk_window_get_size(nk_handle handle, int32_t *out_width, int32_t *out_height) {
    if (const auto result = nk::core::require_ui_thread(); result != NK_OK)
        return result;
    if (!out_width || !out_height)
        return invalid_argument("invalid web window-size output");
    auto window = get_window(handle);
    if (!window)
        return invalid_handle("invalid web window handle");
    sync_canvas_size(*window);
    *out_width = window->width;
    *out_height = window->height;
    return NK_OK;
}

nk_result NK_CALL nk_window_get_framebuffer_size(nk_handle handle, int32_t *out_width,
                                                 int32_t *out_height) {
    if (const auto result = nk::core::require_ui_thread(); result != NK_OK)
        return result;
    if (!out_width || !out_height)
        return invalid_argument("invalid web window framebuffer output");
    auto window = get_window(handle);
    if (!window)
        return invalid_handle("invalid web window handle");
    sync_canvas_size(*window);
    *out_width = window->framebuffer_width;
    *out_height = window->framebuffer_height;
    return NK_OK;
}

nk_result NK_CALL nk_window_get_frame_extents(nk_handle handle,
                                              nk_window_frame_extents *out_extents) {
    if (const auto result = nk::core::require_ui_thread(); result != NK_OK)
        return result;
    if (!out_extents || out_extents->struct_size < sizeof(nk_window_frame_extents))
        return invalid_argument("invalid web frame-extents output");
    if (!get_window(handle))
        return invalid_handle("invalid web window handle");
    const auto size = out_extents->struct_size;
    *out_extents = {size, 0, 0, 0, 0, 0, {0, 0}};
    return NK_OK;
}

nk_result NK_CALL nk_window_set_aspect_ratio(nk_handle handle, int32_t numerator,
                                             int32_t denominator) {
    if (const auto result = nk::core::require_ui_thread(); result != NK_OK)
        return result;
    if ((numerator == 0) != (denominator == 0) || numerator < 0 || denominator < 0)
        return invalid_argument("invalid web window aspect ratio");
    auto window = get_window(handle);
    if (!window)
        return invalid_handle("invalid web window handle");
    window->aspect_numerator = numerator;
    window->aspect_denominator = denominator;
    nk::web::set_canvas_aspect_ratio(window->selector.c_str(), numerator, denominator);
    return NK_OK;
}

nk_result NK_CALL nk_window_set_resizable(nk_handle handle, nk_bool enabled) {
    if (const auto result = nk::core::require_ui_thread(); result != NK_OK)
        return result;
    auto window = get_window(handle);
    if (!window)
        return invalid_handle("invalid web window handle");
    window->resizable = enabled != 0;
    nk::web::set_canvas_resizable(window->selector.c_str(), window->resizable);
    return NK_OK;
}

nk_result NK_CALL nk_window_set_decorated(nk_handle, nk_bool) {
    return unsupported("browser canvas decorations are controlled by the page");
}
nk_result NK_CALL nk_window_set_decoration_regions(nk_handle, const nk_window_decoration_region *,
                                                   uint32_t) {
    return unsupported("browser canvas decorations are controlled by the page");
}
nk_result NK_CALL nk_window_set_floating(nk_handle, nk_bool) {
    return unsupported("browser canvases have no window-manager stacking state");
}
nk_result NK_CALL nk_window_set_opacity(nk_handle handle, float opacity) {
    if (const auto result = nk::core::require_ui_thread(); result != NK_OK)
        return result;
    if (!(opacity >= 0.0f && opacity <= 1.0f))
        return invalid_argument("web window opacity must be between zero and one");
    auto window = get_window(handle);
    if (!window)
        return invalid_handle("invalid web window handle");
    window->opacity = opacity;
    nk::web::set_canvas_opacity(window->selector.c_str(), window->opacity);
    return NK_OK;
}

nk_result NK_CALL nk_window_set_mouse_passthrough(nk_handle handle, nk_bool enabled) {
    if (const auto result = nk::core::require_ui_thread(); result != NK_OK)
        return result;
    auto window = get_window(handle);
    if (!window)
        return invalid_handle("invalid web window handle");
    window->mouse_passthrough = enabled != 0;
    if (window->mouse_passthrough)
        window->hovered = false;
    nk::web::set_canvas_mouse_passthrough(window->selector.c_str(), window->mouse_passthrough);
    return NK_OK;
}

nk_result NK_CALL nk_window_get_hovered(nk_handle handle, nk_bool *out_hovered) {
    if (const auto result = nk::core::require_ui_thread(); result != NK_OK)
        return result;
    if (!out_hovered)
        return invalid_argument("invalid web hovered output");
    auto window = get_window(handle);
    if (!window)
        return invalid_handle("invalid web window handle");
    *out_hovered = window->hovered ? 1u : 0u;
    return NK_OK;
}

} // extern "C"
