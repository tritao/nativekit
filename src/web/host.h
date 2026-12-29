#pragma once

#include "nativekit_accessibility.h"
#include "nativekit_dialog.h"
#include "nativekit_input.h"
#include "nativekit_system.h"
#include "nativekit_notification.h"
#include "nativekit_sensor.h"
#include "nativekit_haptics.h"
#include "nativekit_webview.h"

#include <array>
#include <cstdint>
#include <vector>

#include <emscripten/html5.h>
#include <emscripten/html5_webgl.h>

namespace nk::web {

// Wake a managed browser guest when native work becomes available.
void wake_app() noexcept;

struct CanvasSize {
    int32_t width = 0;
    int32_t height = 0;
    int32_t framebuffer_width = 0;
    int32_t framebuffer_height = 0;
    float scale = 1.0f;
};

enum class KeyEventType : uint8_t { down, up, character };

struct KeyEvent {
    KeyEventType type = KeyEventType::down;
    uint32_t key_code = 0;
    uint32_t location = 0;
    uint32_t char_code = 0;
    uint32_t modifiers = 0;
    bool repeat = false;
};

enum class PointerEventType : uint8_t { move, down, up, enter, leave, wheel };

struct PointerEvent {
    PointerEventType type = PointerEventType::move;
    int32_t button = -1;
    uint32_t buttons = 0;
    uint32_t modifiers = 0;
    double x = 0.0;
    double y = 0.0;
    double wheel_x = 0.0;
    double wheel_y = 0.0;
    nk_scroll_source wheel_source = NK_SCROLL_SOURCE_UNKNOWN;
};

enum class TouchEventType : uint8_t { begin, move, end, cancel };

struct TouchEvent {
    TouchEventType type = TouchEventType::move;
    uint32_t identifier = 0;
    nk_touch_tool tool = NK_TOUCH_TOOL_FINGER;
    double x = 0.0;
    double y = 0.0;
    float pressure = 1.0f;
    float tilt_x = 0.0f;
    float tilt_y = 0.0f;
    uint32_t modifiers = 0;
};

enum class TextInputEventType : uint8_t {
    compose,
    commit,
    delete_backward,
    delete_forward,
    finish_composition,
    selection,
    paste
};

struct TextInputEvent {
    TextInputEventType type = TextInputEventType::commit;
    const char *text = nullptr;
    uint32_t selection_start = 0;
    uint32_t selection_end = 0;
};

struct AccessibilityActionEvent {
    nk_handle surface = NK_INVALID_HANDLE;
    nk_accessibility_node_id node = NK_ACCESSIBILITY_ROOT;
    nk_accessibility_action action = 0;
    const char *value = nullptr;
    nk_accessibility_text_position selection_start = NK_ACCESSIBILITY_TEXT_POSITION_NONE;
    nk_accessibility_text_position selection_end = NK_ACCESSIBILITY_TEXT_POSITION_NONE;
    nk_accessibility_text_granularity granularity = 0;
};

struct ResourceDropEvent {
    float x = 0.0f;
    float y = 0.0f;
    const char *uris = nullptr;
    const char *text = nullptr;
};

struct ResourceDialogEvent {
    nk_request_id request = NK_INVALID_REQUEST_ID;
    uint32_t kind = 0;
    nk_result result = NK_OK;
    bool accepted = false;
    const char *uris = nullptr;
};

struct NotificationEvent {
    nk_request_id request = NK_INVALID_REQUEST_ID;
    nk_event_kind kind = NK_EVENT_NOTIFICATION_FAILED;
    nk_result result = NK_ERROR_UNKNOWN;
};

struct GamepadStateEvent {
    int32_t index = -1;
    bool connected = false;
    bool standard = false;
    const char *id = nullptr;
    std::array<float, 6> axes{};
    std::array<uint8_t, 17> buttons{};
};

struct TextInputConfig {
    bool active = false;
    uint32_t flags = 0;
    uint32_t input_type = 0;
    uint32_t action = 0;
    const char *text = "";
    uint32_t text_start = 0;
    uint32_t document_length = 0;
    uint32_t selection_start = 0;
    uint32_t selection_end = 0;
    uint32_t composition_start = NK_TEXT_POSITION_NONE;
    uint32_t composition_end = NK_TEXT_POSITION_NONE;
    float cursor_x = 0.0f;
    float cursor_y = 0.0f;
    float cursor_width = 0.0f;
    float cursor_height = 0.0f;
};

struct HostCallbacks {
    void (*resize)(const CanvasSize &, void *) = nullptr;
    void (*key)(const KeyEvent &, void *) = nullptr;
    void (*pointer)(const PointerEvent &, void *) = nullptr;
    void (*touch)(const TouchEvent &, void *) = nullptr;
    void (*text_input)(const TextInputEvent &, void *) = nullptr;
    void (*focus)(bool focused, void *) = nullptr;
    void (*context)(bool restored, void *) = nullptr;
    void (*pointer_lock)(bool active, void *) = nullptr;
    void (*device_orientation)(nk_orientation orientation, void *) = nullptr;
    void (*display_orientation)(nk_orientation orientation, void *) = nullptr;
    void (*drop)(const ResourceDropEvent &, void *) = nullptr;
    void (*resource_dialog)(const ResourceDialogEvent &, void *) = nullptr;
    void (*notification)(const NotificationEvent &, void *) = nullptr;
    void (*gamepad)(const GamepadStateEvent &, void *) = nullptr;
    void (*accessibility_action)(const AccessibilityActionEvent &, void *) = nullptr;
};

struct WebGLContextOptions {
    bool alpha = false;
    bool depth = false;
    bool stencil = false;
    bool debug = false;
};

const char *canvas_selector() noexcept;
bool create_canvas(const char *selector, bool owned, int32_t width, int32_t height) noexcept;
void destroy_canvas(const char *selector, bool owned) noexcept;
bool canvas_size(const char *selector, CanvasSize *out_size) noexcept;
bool set_canvas_framebuffer_size(const char *selector, const CanvasSize &size) noexcept;
// CSS-owned canvases retain page layout; native-owned canvases take the requested
// CSS size. Both synchronize the framebuffer to the measured canvas bounds.
bool set_canvas_size(const char *selector, int32_t width, int32_t height) noexcept;
void set_canvas_size_limits(const char *selector, int32_t min_width, int32_t min_height,
                            int32_t max_width, int32_t max_height) noexcept;
void set_canvas_aspect_ratio(const char *selector, int32_t numerator, int32_t denominator) noexcept;
void set_canvas_resizable(const char *selector, bool enabled) noexcept;
void set_canvas_opacity(const char *selector, float opacity) noexcept;
void set_canvas_mouse_passthrough(const char *selector, bool enabled) noexcept;
bool set_canvas_visible(const char *selector, bool visible) noexcept;
bool set_title(const char *title) noexcept;
bool set_cursor(const char *selector, const char *cursor) noexcept;
bool open_url(const char *url) noexcept;
void configure_text_input(const char *selector, uint32_t route,
                          const TextInputConfig &config) noexcept;

struct WebAccessibilityTextRange {
    nk_accessibility_text_position start = 0;
    nk_accessibility_text_position end = 0;
    float x = 0;
    float y = 0;
    float width = 0;
    float height = 0;
};

struct AccessibilityFields {
    nk_accessibility_node_id id = NK_ACCESSIBILITY_ROOT;
    nk_accessibility_node_id parent = NK_ACCESSIBILITY_ROOT;
    uint32_t child_index = 0;
    nk_accessibility_role role = NK_ACCESSIBILITY_GROUP;
    nk_accessibility_states states = 0;
    nk_accessibility_actions actions = 0;
    nk_accessibility_node_flags flags = 0;
    float x = 0;
    float y = 0;
    float width = 0;
    float height = 0;
    double numeric_value = 0;
    double numeric_minimum = 0;
    double numeric_maximum = 0;
    nk_accessibility_text_position text_start = 0;
    nk_accessibility_text_position document_length = 0;
    nk_accessibility_text_position selection_start = NK_ACCESSIBILITY_TEXT_POSITION_NONE;
    nk_accessibility_text_position selection_end = NK_ACCESSIBILITY_TEXT_POSITION_NONE;
    uint32_t set_size = 0;
    uint32_t position_in_set = 0;
    uint32_t row_count = 0;
    uint32_t column_count = 0;
    uint32_t row_index = NK_ACCESSIBILITY_INDEX_NONE;
    uint32_t column_index = NK_ACCESSIBILITY_INDEX_NONE;
    uint32_t row_span = 0;
    uint32_t column_span = 0;
    uint32_t hierarchy_level = 0;
    nk_accessibility_orientation orientation = NK_ACCESSIBILITY_ORIENTATION_UNSPECIFIED;
    float clip_x = 0;
    float clip_y = 0;
    float clip_width = 0;
    float clip_height = 0;
};

struct WebAccessibilityActionSpec {
    nk_accessibility_action action;
    nk_accessibility_actions bit;
    const char *name;
};

// Borrowed for set_accessibility_tree only. The host copies every retained value
// before touching the DOM, which can synchronously re-enter the application.
struct AccessibilityNodeView {
    const AccessibilityFields *fields;
    const char *role;
    const char *label;
    const char *value;
    const char *orientation;
    const WebAccessibilityTextRange *ranges;
    uint32_t range_count;
};

struct AccessibilityOrder {
    nk_accessibility_node_id parent;
    const nk_accessibility_node_id *children;
    uint32_t count;
};

void set_accessibility_tree(const char *selector, uint32_t route, nk_handle surface, int32_t width,
                            int32_t height, bool visible, nk_accessibility_node_id focus,
                            bool reset, const std::vector<AccessibilityNodeView> &nodes,
                            const std::vector<AccessibilityOrder> &order,
                            const std::vector<nk_accessibility_node_id> *removed,
                            const WebAccessibilityActionSpec *actions,
                            uint32_t action_count) noexcept;
void clear_accessibility_tree(nk_handle surface) noexcept;
void set_accessibility_visible(nk_handle surface, bool visible) noexcept;
bool set_clipboard_text(const char *text) noexcept;
bool set_clipboard_resources(const char *uris) noexcept;
bool set_clipboard_image(uint32_t width, uint32_t height, const uint8_t *pixels,
                         uint32_t pixel_bytes) noexcept;
bool read_clipboard_text(nk_request_id request) noexcept;
bool read_clipboard_resources(nk_request_id request) noexcept;
bool read_clipboard_image(nk_request_id request) noexcept;
bool share(const char *title, const char *text, const char *uris) noexcept;
bool pick_resources(const char *selector, uint32_t route, nk_request_id request, uint32_t kind,
                    bool multiple, const char *title, const char *accept,
                    const char *suggested_name) noexcept;
bool has_resource_handle(const char *uri) noexcept;
bool write_resource(const char *uri, const void *data, uint32_t size) noexcept;
bool commit_resource(const char *uri, const void *data, uint32_t size,
                     nk_request_id request) noexcept;
bool show_notification(nk_request_id request, const char *title, const char *body, const char *icon,
                       bool silent) noexcept;
bool close_notification(nk_request_id request) noexcept;
bool poll_gamepads() noexcept;
bool fetch_resource(const char *uri, nk_request_id request) noexcept;
bool cancel_resource_fetch(nk_request_id request) noexcept;

bool create_webgl_context(const char *selector, const WebGLContextOptions &options,
                          EMSCRIPTEN_WEBGL_CONTEXT_HANDLE *out_context) noexcept;
void destroy_webgl_context(EMSCRIPTEN_WEBGL_CONTEXT_HANDLE context) noexcept;
bool make_context_current(EMSCRIPTEN_WEBGL_CONTEXT_HANDLE context) noexcept;

bool request_fullscreen(const char *selector) noexcept;
bool exit_fullscreen() noexcept;
bool request_pointer_lock(const char *selector) noexcept;
bool exit_pointer_lock() noexcept;
// Keeps pointer events on the element while a press drags outside it (NK_CURSOR_MODE_CAPTURED).
bool set_pointer_capture(const char *selector, bool captured) noexcept;

bool device_orientation_supported() noexcept;
nk_orientation device_orientation() noexcept;
bool request_device_orientation(nk_request_id request) noexcept;
bool display_orientation_supported() noexcept;
nk_orientation display_orientation() noexcept;
nk_result copy_locale(char *buffer, uint32_t *inout_size) noexcept;
nk_result copy_user_agent(char *buffer, uint32_t *inout_size) noexcept;
bool appearance_supported() noexcept;
bool get_appearance(nk_system_appearance *out_appearance) noexcept;
bool notification_supported() noexcept;
bool gamepad_supported() noexcept;
bool sensors_supported() noexcept;
bool start_sensor(nk_sensor sensor, nk_sensor_type type, std::uint64_t interval_ns,
                  std::uint64_t latency_ns) noexcept;
bool stop_sensor(nk_sensor sensor) noexcept;
void stop_all_sensors() noexcept;
bool request_sensor_permission(nk_request_id request) noexcept;
bool haptics_supported() noexcept;
bool vibrate(std::uint32_t period_ms, std::uint32_t duration_ms, float intensity) noexcept;
bool stop_vibration() noexcept;
bool gamepad_rumble(std::int32_t index, float low, float high, std::uint32_t duration_ms) noexcept;
bool stop_gamepad_rumble(std::int32_t index) noexcept;
bool keep_awake_supported() noexcept;
bool keep_awake_apply(bool enabled) noexcept;

bool install_callbacks(const char *selector, uint32_t route, const HostCallbacks &callbacks,
                       void *user_data) noexcept;
void set_drop_handlers(const char *selector, uint32_t route, bool enabled) noexcept;
void remove_callbacks(const char *selector, uint32_t route) noexcept;
void remove_callbacks() noexcept;

using FrameCallback = EM_BOOL (*)(double time, void *user_data);
bool start_frame_loop(FrameCallback callback, void *user_data) noexcept;
void stop_frame_loop(FrameCallback callback, void *user_data) noexcept;
void stop_frame_loop() noexcept;

bool webview_create(uint32_t id, const char *selector, int32_t x, int32_t y, int32_t width,
                    int32_t height, bool visible, nk_webview_flags flags,
                    const char *initial_url) noexcept;
void webview_destroy(uint32_t id) noexcept;
bool webview_show(uint32_t id, bool visible) noexcept;
bool webview_set_bounds(uint32_t id, int32_t x, int32_t y, int32_t width, int32_t height) noexcept;
bool webview_navigate(uint32_t id, const char *url) noexcept;
bool webview_set_html(uint32_t id, const char *html, const char *base_url) noexcept;
bool webview_go_back(uint32_t id) noexcept;
bool webview_go_forward(uint32_t id) noexcept;
bool webview_reload(uint32_t id) noexcept;
bool webview_stop(uint32_t id) noexcept;
bool webview_eval(uint32_t id, uint32_t request, const char *script) noexcept;

} // namespace nk::web
