#pragma once

#include "nativekit_graphics.h"
#include "nativekit_accessibility.h"
#include "nativekit_input.h"
#include "nativekit_resource.h"
#include "nativekit_window.h"

#include "core/accessibility_tree.hpp"
#include "core/boundary.hpp"
#include "core/error.hpp"
#include "core/frame_request.hpp"
#include "core/runtime.hpp"
#include "web/host.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <cmath>
#include <limits>
#include <memory>
#include <string>
#include <initializer_list>
#include <unordered_set>
#include <utility>
#include <vector>

// Optional subsystems register hooks on first use so unused code can be stripped.
namespace nk::web_hooks {

using PublishWebAccessibilityFn = void (*)(void *, const void *,
                                           std::initializer_list<nk_accessibility_node_id>);
using ClearWebAccessibilityFn = void (*)(nk_handle);
using SetWebAccessibilityVisibleFn = void (*)(nk_handle, bool);
extern PublishWebAccessibilityFn accessibility_publish;
extern ClearWebAccessibilityFn accessibility_clear;
extern SetWebAccessibilityVisibleFn accessibility_visible;
extern void (*sensor_shutdown)() noexcept;
extern void (*haptics_shutdown)() noexcept;
extern void (*gamepad_poll)() noexcept;
extern void (*gamepad_shutdown)() noexcept;
extern void (*gamepad_event)(const nk::web::GamepadStateEvent &);

} // namespace nk::web_hooks

namespace nk::web_backend {

struct WebSurfaceResource;
struct WebGLContextResource;

struct WebCursorResource final : nk::core::Resource {
    nk_handle handle = NK_INVALID_HANDLE;
    nk_cursor_shape shape = NK_CURSOR_ARROW;
    std::string css;
};

using nk::web::WebAccessibilityActionSpec;
using nk::web::WebAccessibilityTextRange;

struct WebAccessibilityNode : nk::web::AccessibilityFields {
    std::string label;
    std::string value;
    std::vector<WebAccessibilityTextRange> text_ranges;
};

using WebAccessibilityTree = nk::core::AccessibilityTree<WebAccessibilityNode>;

struct WebGLContextResource {
    EMSCRIPTEN_WEBGL_CONTEXT_HANDLE context = 0;

    ~WebGLContextResource() {
        if (context)
            nk::web::destroy_webgl_context(context);
    }
};

template <typename T> std::vector<std::byte> bytes_of(const T &value) {
    const auto *first = reinterpret_cast<const std::byte *>(&value);
    return {first, first + sizeof(value)};
}

struct WebWindowResource final : nk::core::Resource {
    nk_handle handle = NK_INVALID_HANDLE;
    uint64_t generation = 0;
    std::string title;
    std::string selector;
    bool owned_canvas = false;
    std::vector<nk_handle> surfaces;
    std::array<nk_input_action, NK_KEY_LAST + 1> keys{};
    std::array<nk_input_action, NK_POINTER_BUTTON_LAST + 1> buttons{};
    int32_t x = 0;
    int32_t y = 0;
    int32_t width = 0;
    int32_t height = 0;
    int32_t framebuffer_width = 0;
    int32_t framebuffer_height = 0;
    float scale = 1.0f;
    double pointer_x = 0.0;
    double pointer_y = 0.0;
    bool has_pointer = false;
    bool visible = false;
    bool focused = true;
    bool hovered = false;
    bool resizable = true;
    int32_t min_width = 0;
    int32_t min_height = 0;
    int32_t max_width = 0;
    int32_t max_height = 0;
    int32_t aspect_numerator = 0;
    int32_t aspect_denominator = 0;
    float opacity = 1.0f;
    bool mouse_passthrough = false;
    bool drops_enabled = false;
    bool fullscreen = false;
    nk_orientation last_display_orientation = NK_ORIENTATION_UNKNOWN;
    nk_cursor_mode cursor_mode = NK_CURSOR_MODE_NORMAL;
    std::shared_ptr<WebCursorResource> cursor;
    std::shared_ptr<WebGLContextResource> graphics;
    nk_handle text_input_surface = NK_INVALID_HANDLE;
};

struct WebSurfaceResource final : nk::core::Resource {
    nk_handle handle = NK_INVALID_HANDLE;
    nk_handle parent = NK_INVALID_HANDLE;
    uint64_t generation = 0;
    int32_t width = 0;
    int32_t height = 0;
    int32_t framebuffer_width = 0;
    int32_t framebuffer_height = 0;
    bool visible = true;
    bool context_lost = false;
    std::shared_ptr<WebGLContextResource> graphics;
    nk_surface_frame_callback frame_callback = nullptr;
    void *frame_user_data = nullptr;
    nk::core::FrameRequestState frame_requests;
    bool text_input_active = false;
    bool text_input_state_set = false;
    nk_text_input_state text_input_state{};
    std::string text_input_text;
    std::vector<nk_text_input_rect> text_input_selection_rects;
    std::vector<nk_text_input_rect> text_input_composition_rects;
    std::vector<nk_text_input_range_rect> text_input_selection_range_rects;
    std::vector<nk_text_input_range_rect> text_input_composition_range_rects;
    WebAccessibilityTree accessibility;
    /* Whether the JavaScript host holds the tree, so a patch suffices; it does not before the first
       one or after an empty tree cleared it. */
    bool accessibility_shown = false;
    nk_accessibility_node_id accessibility_focus = NK_ACCESSIBILITY_ROOT;

    EMSCRIPTEN_WEBGL_CONTEXT_HANDLE context() const noexcept {
        return graphics ? graphics->context : 0;
    }
};

template <typename Resource>
std::shared_ptr<Resource> get_resource(nk_handle handle, nk::core::ResourceType type,
                                       const char *message) {
    auto resource = nk::core::handles().get(handle, type);
    if (!resource) {
        nk::core::set_error(message);
        return {};
    }
    return std::static_pointer_cast<Resource>(std::move(resource));
}

extern std::unordered_set<nk_handle> web_windows;
nk_result invalid_argument(const char *message);
nk_result invalid_handle(const char *message);
nk_result unsupported(const char *message);
std::shared_ptr<WebWindowResource> get_window(nk_handle handle);
std::shared_ptr<WebWindowResource> first_window();
std::shared_ptr<WebSurfaceResource> get_surface(nk_handle handle);
nk_result copy_web_string(const std::string &value, char *buffer, uint32_t *inout_size);
void shutdown_web() noexcept;

void shutdown_webviews();
void destroy_child_webviews(nk_handle handle);

void on_device_orientation(nk_orientation orientation, void *);
void on_notification(const nk::web::NotificationEvent &event, void *user_data);
void reset_platform();

nk_result resource_error(nk_result result, const char *message);
void flush_web_resource_writes() noexcept;
void on_resource_dialog(const nk::web::ResourceDialogEvent &event, void *user_data);
void reset_resources();

void on_accessibility_action(const nk::web::AccessibilityActionEvent &event, void *user_data);

void queue_window_state(WebWindowResource &window);
void apply_canvas_size(WebWindowResource &window, const nk::web::CanvasSize &size);
void sync_canvas_size(WebWindowResource &window);
void update_canvas_visibility(WebWindowResource &window);

void apply_cursor(WebWindowResource &window);

void configure_text_input(WebSurfaceResource &surface);
bool install_window_callbacks(WebWindowResource &window);

} // namespace nk::web_backend
