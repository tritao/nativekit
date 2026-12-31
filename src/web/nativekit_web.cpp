#include "web/web_internal.h"
#include "core/task.hpp"

namespace nk::web_backend {

std::unordered_set<nk_handle> web_windows;

nk_result invalid_argument(const char *message) {
    nk::core::clear_error();
    nk::core::set_error(message);
    return NK_ERROR_INVALID_ARGUMENT;
}

nk_result invalid_handle(const char *message) {
    nk::core::clear_error();
    nk::core::set_error(message);
    return NK_ERROR_INVALID_HANDLE;
}

nk_result unsupported(const char *message) {
    nk::core::clear_error();
    if (const auto result = nk::core::require_ui_thread(); result != NK_OK)
        return result;
    nk::core::set_error(message);
    return NK_ERROR_UNSUPPORTED;
}

std::shared_ptr<WebWindowResource> get_window(nk_handle handle) {
    return get_resource<WebWindowResource>(handle, nk::core::ResourceType::window,
                                           "invalid web window handle");
}

std::shared_ptr<WebWindowResource> first_window() {
    for (const auto handle : web_windows) {
        if (auto window = get_window(handle))
            return window;
    }
    return {};
}

std::shared_ptr<WebSurfaceResource> get_surface(nk_handle handle) {
    return get_resource<WebSurfaceResource>(handle, nk::core::ResourceType::surface,
                                            "invalid web surface handle");
}

nk_result copy_web_string(const std::string &value, char *buffer, uint32_t *inout_size) {
    if (!inout_size)
        return invalid_argument("web string size output is null");
    const auto required = static_cast<uint32_t>(value.size() + 1);
    if (!buffer || *inout_size < required) {
        *inout_size = required;
        return NK_ERROR_BUFFER_TOO_SMALL;
    }
    std::memcpy(buffer, value.c_str(), required);
    *inout_size = required;
    return NK_OK;
}

static EM_BOOL cooperative_task_frame_loop(double, void *) {
    nk::core::run_cooperative_tasks();
    return nk::core::cooperative_tasks_pending() ? EM_TRUE : EM_FALSE;
}

void shutdown_web() noexcept {
    nk::web::stop_frame_loop();
    flush_web_resource_writes();
    nk::web::remove_callbacks();
    if (nk::web_hooks::gamepad_shutdown)
        nk::web_hooks::gamepad_shutdown();
    reset_resources();
    reset_platform();
    shutdown_webviews();
    web_windows.clear();
}

} // namespace nk::web_backend

using namespace nk::web_backend;

namespace nk::web_hooks {

PublishWebAccessibilityFn accessibility_publish = nullptr;
ClearWebAccessibilityFn accessibility_clear = nullptr;
SetWebAccessibilityVisibleFn accessibility_visible = nullptr;
void (*sensor_shutdown)() noexcept = nullptr;
void (*haptics_shutdown)() noexcept = nullptr;
void (*gamepad_poll)() noexcept = nullptr;
void (*gamepad_shutdown)() noexcept = nullptr;
void (*gamepad_event)(const nk::web::GamepadStateEvent &) = nullptr;
} // namespace nk::web_hooks

namespace nk::backend {

void schedule_cooperative_tasks() noexcept {
    (void)nk::web::start_frame_loop(cooperative_task_frame_loop, nullptr);
}

void stop_cooperative_tasks() noexcept {
    nk::web::stop_frame_loop(cooperative_task_frame_loop, nullptr);
}

void pump_events() noexcept {
    const auto windows = web_windows;
    for (const auto handle : windows)
        if (auto window = get_window(handle))
            sync_canvas_size(*window);
    flush_web_resource_writes();
    if (nk::web_hooks::gamepad_poll)
        nk::web_hooks::gamepad_poll();
}

void shutdown() noexcept {
    if (nk::web_hooks::sensor_shutdown)
        nk::web_hooks::sensor_shutdown();
    if (nk::web_hooks::haptics_shutdown)
        nk::web_hooks::haptics_shutdown();
    shutdown_web();
}

nk_result load_resource_async(const struct nk_resource *resource, nk_request_id request) noexcept {
    if (!nk::web::fetch_resource(resource->uri, request)) {
        nk::core::set_error("browser resource fetch is unavailable");
        return NK_ERROR_UNSUPPORTED;
    }
    return NK_OK;
}

nk_result cancel_resource_load(nk_request_id request) noexcept {
    if (!nk::web::cancel_resource_fetch(request)) {
        nk::core::set_error("browser resource fetch cannot be cancelled");
        return NK_ERROR_UNSUPPORTED;
    }
    return NK_OK;
}

} // namespace nk::backend

extern "C" {

EMSCRIPTEN_KEEPALIVE void nk_web_host_lifecycle(int type, uint32_t flags) {
    nk::core::QueuedEvent event;
    event.kind = type == 0   ? NK_EVENT_APPLICATION_VISIBILITY_CHANGED
                 : type == 1 ? NK_EVENT_APPLICATION_SUSPENDED
                             : NK_EVENT_APPLICATION_RESUMED;
    event.flags = flags;
    (void)nk::core::push_event(std::move(event));
}

} // extern "C"
