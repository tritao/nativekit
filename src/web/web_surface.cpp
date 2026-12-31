#include "web/web_internal.h"
#include "core/frame_backend.hpp"
#include "core/graphics_frame_target.hpp"
#include "core/graphics_image_registry.h"

namespace nk::web_backend {

static EM_BOOL frame_loop(double, void *user_data) {
    const auto handle = static_cast<nk_handle>(reinterpret_cast<uintptr_t>(user_data));
    auto surface = get_surface(handle);
    if (!surface || !nk::core::is_runtime_generation(surface->generation) ||
        !surface->frame_callback)
        return EM_FALSE;
    if (surface->context_lost)
        return EM_TRUE;
    if (!surface->frame_requests.should_draw())
        return EM_FALSE;
    // Keep the request until the frame before it ends: a surface has one open frame at a time.
    if (nk::core::surface_has_open_frame(handle))
        return EM_TRUE;
    auto window = get_window(surface->parent);
    if (!window || !nk::web::make_context_current(surface->context()))
        return EM_FALSE;
    sync_canvas_size(*window);
    surface->frame_requests.begin_frame();
    // TODO(trace): draw through nk::core::run_surface_frame (core/surface_frame.hpp), as Windows
    // and GTK do, so each drawn frame is an nk.frame zone.
    nk::core::callback_boundary([&] {
        if (surface->frame_callback)
            surface->frame_callback(surface->handle, surface->framebuffer_width,
                                    surface->framebuffer_height, surface->frame_user_data);
    });
    nk::web::wake_app();
    return surface->frame_callback && surface->frame_requests.should_draw() ? EM_TRUE : EM_FALSE;
}

static nk_result arm_surface_frames(const std::shared_ptr<WebSurfaceResource> &surface) {
    if (!surface || !surface->frame_callback)
        return NK_OK;
    const auto frame_user_data = reinterpret_cast<void *>(static_cast<uintptr_t>(surface->handle));
    if (!nk::web::start_frame_loop(frame_loop, frame_user_data)) {
        nk::core::set_error("could not start the browser animation-frame loop");
        return NK_ERROR_UNKNOWN;
    }
    return NK_OK;
}

static void disarm_surface_frames(const std::shared_ptr<WebSurfaceResource> &surface) {
    if (!surface)
        return;
    const auto frame_user_data = reinterpret_cast<void *>(static_cast<uintptr_t>(surface->handle));
    nk::web::stop_frame_loop(frame_loop, frame_user_data);
}

static void remove_surface_from_window(WebSurfaceResource &surface) {
    auto window = get_window(surface.parent);
    if (!window)
        return;
    window->surfaces.erase(
        std::remove(window->surfaces.begin(), window->surfaces.end(), surface.handle),
        window->surfaces.end());
}

} // namespace nk::web_backend

using namespace nk::web_backend;

extern "C" {

nk_result NK_CALL nk_surface_create(nk_handle window_handle, const nk_surface_options *options,
                                    nk_handle *out_surface) {
    return nk::core::result_boundary(
        "unexpected error while creating web surface", [&]() -> nk_result {
            if (const auto result = nk::core::require_ui_thread(); result != NK_OK)
                return result;
            if (!options || options->struct_size < sizeof(nk_surface_options) || !out_surface ||
                options->width <= 0 || options->height <= 0)
                return invalid_argument("invalid web surface options");
            if (options->api != NK_GRAPHICS_OPENGL && options->api != NK_GRAPHICS_OPENGL_ES)
                return unsupported("the first web backend supports WebGL2 only");
            auto window = get_window(window_handle);
            if (!window)
                return invalid_handle("invalid web surface parent window");
            if (!nk::web::set_canvas_size(window->selector.c_str(), options->width,
                                          options->height))
                return NK_ERROR_UNKNOWN;
            nk::web::WebGLContextOptions context_options{};
            context_options.alpha = (options->flags & NK_SURFACE_ALPHA) != 0;
            context_options.depth = (options->flags & NK_SURFACE_DEPTH) != 0;
            context_options.stencil = (options->flags & NK_SURFACE_STENCIL) != 0;
            std::shared_ptr<WebGLContextResource> graphics = window->graphics;
            if (options->share_surface != NK_INVALID_HANDLE) {
                auto shared_surface = get_surface(options->share_surface);
                if (!shared_surface)
                    return invalid_handle("invalid shared web surface handle");
                if (shared_surface->parent != window_handle || !shared_surface->graphics)
                    return invalid_argument("shared web surface belongs to another window");
                graphics = shared_surface->graphics;
            }
            if (!graphics) {
                EMSCRIPTEN_WEBGL_CONTEXT_HANDLE context = 0;
                if (!nk::web::create_webgl_context(window->selector.c_str(), context_options,
                                                   &context)) {
                    nk::core::set_error(
                        "could not create a WebGL2 context for the NativeKit canvas");
                    return NK_ERROR_UNKNOWN;
                }
                graphics = std::make_shared<WebGLContextResource>();
                graphics->context = context;
                window->graphics = graphics;
            }
            auto surface = std::make_shared<WebSurfaceResource>();
            surface->parent = window_handle;
            surface->generation = nk::core::runtime_generation();
            surface->graphics = std::move(graphics);
            const auto handle =
                nk::core::handles().insert(nk::core::ResourceType::surface, surface);
            if (handle == NK_INVALID_HANDLE) {
                return NK_ERROR_OUT_OF_MEMORY;
            }
            surface->handle = handle;
            window->surfaces.push_back(handle);
            sync_canvas_size(*window);
            surface->width = window->width;
            surface->height = window->height;
            surface->framebuffer_width = window->framebuffer_width;
            surface->framebuffer_height = window->framebuffer_height;
            surface->visible = (options->flags & NK_SURFACE_HIDDEN) == 0;
            update_canvas_visibility(*window);
            if (nk::web_hooks::accessibility_publish)
                nk::web_hooks::accessibility_publish(surface.get(), nullptr, {});
            nk::core::QueuedEvent event;
            event.kind = NK_EVENT_SURFACE_READY;
            event.source = handle;
            nk::core::push_event(std::move(event));
            *out_surface = handle;
            return NK_OK;
        });
}

nk_result NK_CALL nk_surface_destroy(nk_handle handle) {
    if (const auto result = nk::core::require_ui_thread(); result != NK_OK)
        return result;
    auto surface = get_surface(handle);
    if (!surface)
        return invalid_handle("invalid web surface handle");
    if (nk_core_graphics_device_has_references(nk_graphics_device{handle}))
        return NK_ERROR_INVALID_REQUEST;
    if (surface->text_input_active) {
        if (auto window = get_window(surface->parent)) {
            if (window->text_input_surface == surface->handle) {
                window->text_input_surface = NK_INVALID_HANDLE;
                surface->text_input_active = false;
                configure_text_input(*surface);
            }
        }
    }
    const auto frame_user_data = reinterpret_cast<void *>(static_cast<uintptr_t>(surface->handle));
    if (surface->frame_callback)
        nk::web::stop_frame_loop(frame_loop, frame_user_data);
    surface->frame_callback = nullptr;
    surface->frame_user_data = nullptr;
    if (nk::web_hooks::accessibility_clear && surface->accessibility_shown)
        nk::web_hooks::accessibility_clear(surface->handle);
    auto window = get_window(surface->parent);
    remove_surface_from_window(*surface);
    if (window)
        update_canvas_visibility(*window);
    return nk::core::handles().erase(handle, nk::core::ResourceType::surface)
               ? NK_OK
               : invalid_handle("web surface was already destroyed");
}

nk_result NK_CALL nk_surface_show(nk_handle handle, nk_bool visible) {
    if (const auto result = nk::core::require_ui_thread(); result != NK_OK)
        return result;
    auto surface = get_surface(handle);
    if (!surface)
        return invalid_handle("invalid web surface handle");
    surface->visible = visible != 0;
    auto window = get_window(surface->parent);
    if (window) {
        update_canvas_visibility(*window);
        if (nk::web_hooks::accessibility_visible)
            nk::web_hooks::accessibility_visible(surface->handle,
                                                 surface->visible && window->visible);
    }
    return NK_OK;
}

nk_result NK_CALL nk_surface_set_bounds(nk_handle handle, int32_t x, int32_t y, int32_t width,
                                        int32_t height) {
    if (const auto result = nk::core::require_ui_thread(); result != NK_OK)
        return result;
    if (x != 0 || y != 0 || width <= 0 || height <= 0)
        return invalid_argument("browser surface bounds must be positive and start at zero");
    auto surface = get_surface(handle);
    if (!surface)
        return invalid_handle("invalid web surface handle");
    auto window = get_window(surface->parent);
    if (!window)
        return invalid_handle("invalid web surface parent window");
    if (!nk::web::set_canvas_size(window->selector.c_str(), width, height))
        return NK_ERROR_UNKNOWN;
    sync_canvas_size(*window);
    return NK_OK;
}

nk_result NK_CALL nk_surface_make_current(nk_handle handle) {
    if (const auto result = nk::core::require_ui_thread(); result != NK_OK)
        return result;
    auto surface = get_surface(handle);
    if (!surface)
        return invalid_handle("invalid web surface handle");
    return nk::web::make_context_current(surface->context()) ? NK_OK : NK_ERROR_UNKNOWN;
}

nk_result NK_CALL nk_surface_present(nk_handle handle) {
    if (const auto result = nk::core::require_ui_thread(); result != NK_OK)
        return result;
    auto surface = get_surface(handle);
    if (!surface)
        return invalid_handle("invalid web surface handle");
    if (surface->context_lost)
        return NK_ERROR_SURFACE_LOST;
    /* WebGL's default framebuffer is presented by the browser's compositor. */
    return NK_OK;
}

nk_result NK_CALL nk_surface_set_frame_callback(nk_handle handle,
                                                nk_surface_frame_callback callback,
                                                void *user_data) {
    if (const auto result = nk::core::require_ui_thread(); result != NK_OK)
        return result;
    auto surface = get_surface(handle);
    if (!surface)
        return invalid_handle("invalid web surface handle");
    surface->frame_callback = callback;
    surface->frame_user_data = callback ? user_data : nullptr;
    if (!callback) {
        disarm_surface_frames(surface);
        return NK_OK;
    }
    if (!surface->frame_requests.continuous() && !surface->frame_requests.pending())
        return NK_OK;
    const auto result = arm_surface_frames(surface);
    if (result != NK_OK) {
        surface->frame_callback = nullptr;
        surface->frame_user_data = nullptr;
        return result;
    }
    return NK_OK;
}

nk_result NK_CALL nk_surface_set_frame_mode(nk_handle handle, nk_surface_frame_mode mode) {
    if (const auto result = nk::core::require_ui_thread(); result != NK_OK)
        return result;
    if (mode != NK_SURFACE_FRAME_CONTINUOUS && mode != NK_SURFACE_FRAME_ON_DEMAND)
        return invalid_argument("unknown graphics surface frame mode");
    auto surface = get_surface(handle);
    if (!surface)
        return invalid_handle("invalid web surface handle");
    surface->frame_requests.set_continuous(mode == NK_SURFACE_FRAME_CONTINUOUS);
    if (surface->frame_requests.continuous() || surface->frame_requests.pending())
        return arm_surface_frames(surface);
    disarm_surface_frames(surface);
    return NK_OK;
}

/* A hint for backends that can show one frame while drawing the next; this one does not. */
nk_result NK_CALL nk_surface_set_frame_overlap(nk_handle handle, nk_bool) {
    if (const auto result = nk::core::require_ui_thread(); result != NK_OK)
        return result;
    if (!get_surface(handle))
        return invalid_handle("invalid web surface handle");
    return NK_OK;
}

nk_result NK_CALL nk_surface_request_frame(nk_handle handle) {
    if (const auto result = nk::core::require_ui_thread(); result != NK_OK)
        return result;
    auto surface = get_surface(handle);
    if (!surface)
        return invalid_handle("invalid web surface handle");
    surface->frame_requests.request();
    if (surface->frame_requests.continuous())
        return NK_OK;
    return arm_surface_frames(surface);
}

nk_result NK_CALL nk_surface_get_framebuffer_size(nk_handle handle, int32_t *out_width,
                                                  int32_t *out_height) {
    if (const auto result = nk::core::require_ui_thread(); result != NK_OK)
        return result;
    if (!out_width || !out_height)
        return invalid_argument("web surface framebuffer output is null");
    auto surface = get_surface(handle);
    if (!surface)
        return invalid_handle("invalid web surface handle");
    if (auto window = get_window(surface->parent))
        sync_canvas_size(*window);
    *out_width = surface->framebuffer_width;
    *out_height = surface->framebuffer_height;
    return NK_OK;
}

nk_result NK_CALL nk_surface_get_frame_target(nk_handle handle,
                                              nk_surface_frame_target *out_target) {
    if (const auto result = nk::core::require_ui_thread(); result != NK_OK)
        return result;
    if (!nk::core::surface_frame_target_output_valid(out_target))
        return invalid_argument("invalid web surface frame target output");
    auto surface = get_surface(handle);
    if (!surface)
        return invalid_handle("invalid web surface handle");
    nk_surface_frame_target target{};
    target.struct_size = out_target->struct_size;
    target.api = NK_GRAPHICS_OPENGL_ES;
    target.width = surface->framebuffer_width;
    target.height = surface->framebuffer_height;
    target.device.id = surface->handle;
    nk::core::write_surface_frame_target(out_target, target);
    return NK_OK;
}

nk_result NK_CALL nk_surface_get_proc_address(nk_handle, const char *, nk_graphics_proc *) {
    return unsupported("WebGL functions are linked by Emscripten and have no proc-address table");
}

nk_result NK_CALL nk_graphics_bind_frame_target(const nk_surface_frame_target *) {
    return NK_OK;
}

nk_result NK_CALL nk_graphics_unbind_frame_target(const nk_surface_frame_target *) {
    return NK_OK;
}

nk_result NK_CALL nk_frame_backend_submit(const nk_surface_frame_target *) {
    return NK_OK;
}

nk_result NK_CALL nk_frame_backend_finish(nk_handle handle, const nk_surface_frame_target *) {
    return nk_surface_present(handle);
}

} // extern "C"
