#include "web/web_internal.h"
#include "nativekit_clipboard.h"
#include "core/clipboard_image.hpp"
#include "nativekit_notification.h"
#include "nativekit_system.h"
#include "nativekit_sensor.h"
#include "core/sensor_internal.hpp"
#include "core/resource_events.hpp"

namespace nk::web_backend {

static std::unordered_set<nk_request_id> pending_notifications;
static std::unordered_set<nk_request_id> pending_device_orientation_requests;
static std::unordered_set<nk_request_id> pending_sensor_permission_requests;
static nk::core::SensorPublishFn web_sensor_publish = nullptr;
static nk::core::SensorPermissionCompleteFn web_sensor_permission_complete = nullptr;

static nk_orientation last_device_orientation = NK_ORIENTATION_UNKNOWN;

static bool valid_web_uri(const char *uri) {
    if (!uri || !*uri || !nk::platform::valid_utf8(uri))
        return false;
    const auto scheme_end = std::strchr(uri, ':');
    return scheme_end && scheme_end != uri;
}

void on_device_orientation(nk_orientation orientation, void *) {
    nk::core::callback_boundary([&] {
        if (orientation == NK_ORIENTATION_UNKNOWN || orientation == last_device_orientation)
            return;
        last_device_orientation = orientation;
        const nk_orientation_event payload{sizeof(payload), orientation, 0, {0, 0}};
        nk::core::QueuedEvent event;
        event.kind = NK_EVENT_DEVICE_ORIENTATION_CHANGED;
        event.source = NK_INVALID_HANDLE;
        event.data = bytes_of(payload);
        nk::core::push_event(std::move(event));
    });
}

void on_notification(const nk::web::NotificationEvent &event, void *user_data) {
    nk::core::callback_boundary([&] {
        auto *window = static_cast<WebWindowResource *>(user_data);
        if (!window || !nk::core::is_runtime_generation(window->generation) ||
            pending_notifications.find(event.request) == pending_notifications.end())
            return;
        if (event.kind == NK_EVENT_NOTIFICATION_DISMISSED ||
            event.kind == NK_EVENT_NOTIFICATION_FAILED)
            pending_notifications.erase(event.request);
        nk::core::QueuedEvent queued;
        queued.kind = event.kind;
        queued.source = NK_INVALID_HANDLE;
        queued.request_id = event.request;
        queued.result = event.result;
        nk::core::push_event(std::move(queued));
    });
}

void reset_platform() {
    pending_notifications.clear();
    pending_device_orientation_requests.clear();
    pending_sensor_permission_requests.clear();
    last_device_orientation = NK_ORIENTATION_UNKNOWN;
}

} // namespace nk::web_backend

using namespace nk::web_backend;

namespace nk::core::sensor_backend {

nk_result list(std::vector<SensorBackendDescriptor> &out) noexcept {
    if (!nk::web::sensors_supported())
        return NK_ERROR_UNSUPPORTED;
    out = {{NK_SENSOR_ACCELEROMETER, 3, 1000000ULL, 0, 100.0f},
           {NK_SENSOR_GYROSCOPE, 3, 1000000ULL, 0, 100.0f},
           {NK_SENSOR_LINEAR_ACCELERATION, 3, 1000000ULL, 0, 100.0f}};
    return NK_OK;
}

nk_result start(nk_sensor sensor, nk_sensor_type type, const nk_sensor_options &options) noexcept {
    nk::web_hooks::sensor_shutdown = &shutdown;
    return nk::web::start_sensor(sensor, type, options.sample_interval_ns,
                                 options.maximum_batch_latency_ns)
               ? NK_OK
               : NK_ERROR_UNSUPPORTED;
}

nk_result stop(nk_sensor sensor) noexcept {
    return nk::web::stop_sensor(sensor) ? NK_OK : NK_ERROR_UNSUPPORTED;
}

nk_result request_permission(nk_request_id request) noexcept {
    pending_sensor_permission_requests.insert(request);
    if (nk::web::request_sensor_permission(request))
        return NK_OK;
    pending_sensor_permission_requests.erase(request);
    return NK_ERROR_UNSUPPORTED;
}

void shutdown() noexcept {
    pending_sensor_permission_requests.clear();
    nk::web::stop_all_sensors();
}

void register_callbacks(SensorPublishFn publish,
                        SensorPermissionCompleteFn permission_complete) noexcept {
    web_sensor_publish = publish;
    web_sensor_permission_complete = permission_complete;
}

} // namespace nk::core::sensor_backend

namespace nk::core::system_backend {

nk_result keep_awake_apply(bool enabled) noexcept {
    if (!nk::web::keep_awake_apply(enabled)) {
        nk::core::set_error("browser Screen Wake Lock is unavailable");
        return NK_ERROR_UNSUPPORTED;
    }
    return NK_OK;
}

nk_result get_orientation(nk_system_orientation &out_orientation) noexcept {
    const auto size = out_orientation.struct_size;
    out_orientation = {};
    out_orientation.struct_size = size;
    const bool device_supported = nk::web::device_orientation_supported();
    const bool display_supported = nk::web::display_orientation_supported();
    if (!device_supported && !display_supported) {
        nk::core::set_error("browser orientation APIs are unavailable");
        return NK_ERROR_UNSUPPORTED;
    }
    if (device_supported)
        out_orientation.device = nk::web::device_orientation();
    if (display_supported)
        out_orientation.display = nk::web::display_orientation();
    return NK_OK;
}

nk_result request_device_orientation(nk_request_id request) noexcept {
    pending_device_orientation_requests.insert(request);
    if (nk::web::request_device_orientation(request))
        return NK_OK;
    pending_device_orientation_requests.erase(request);
    nk::core::set_error("browser Device Orientation API is unavailable");
    return NK_ERROR_UNSUPPORTED;
}

nk_result get_string(nk_system_string_kind kind, std::string &out_value) {
    if (kind != NK_SYSTEM_STRING_PLATFORM_VERSION)
        return NK_ERROR_UNSUPPORTED;
    uint32_t size = 0;
    if (nk::web::copy_user_agent(nullptr, &size) != NK_ERROR_BUFFER_TOO_SMALL || !size)
        return NK_ERROR_UNSUPPORTED;
    std::string value(size, '\0');
    auto capacity = size;
    if (nk::web::copy_user_agent(value.data(), &capacity) != NK_OK)
        return NK_ERROR_UNSUPPORTED;
    value.resize(std::strlen(value.c_str()));
    out_value = std::move(value);
    return out_value.empty() ? NK_ERROR_UNSUPPORTED : NK_OK;
}

} // namespace nk::core::system_backend

extern "C" {

nk_capabilities NK_CALL nk_get_capabilities(void) {
    auto capabilities = NK_CAP_WINDOW | NK_CAP_INPUT | NK_CAP_OPENGL_ES_SURFACE | NK_CAP_CURSOR |
                        NK_CAP_POINTER_CAPTURE | NK_CAP_CLIPBOARD | NK_CAP_WINDOW_GEOMETRY |
                        NK_CAP_WINDOW_STYLING | NK_CAP_DRAG_DROP | NK_CAP_SHELL |
                        NK_CAP_RESOURCE_SHARING | NK_CAP_RESOURCE_IO | NK_CAP_SYSTEM_INFO |
                        NK_CAP_ACCESSIBILITY | NK_CAP_SURFACE_FRAME_CALLBACK | NK_CAP_WEBVIEW |
                        nk::core::optional_capabilities();
    if (nk::web::appearance_supported())
        capabilities |= NK_CAP_SYSTEM_APPEARANCE;
    if (nk::web::keep_awake_supported())
        capabilities |= NK_CAP_KEEP_AWAKE;
    if (nk::web::display_orientation_supported())
        capabilities |= NK_CAP_DISPLAY_ORIENTATION;
    if (nk::web::device_orientation_supported())
        capabilities |= NK_CAP_DEVICE_ORIENTATION;
    if (nk::web::sensors_supported())
        capabilities |= NK_CAP_SENSORS;
    if (nk::web::haptics_supported())
        capabilities |= NK_CAP_HAPTICS;
    if (nk::web::notification_supported())
        capabilities |= NK_CAP_NOTIFICATION;
    if (nk::web::gamepad_supported()) {
        capabilities |= NK_CAP_JOYSTICK;
        capabilities |= NK_CAP_GAMEPAD_RUMBLE;
    }
    return capabilities;
}

nk_result NK_CALL nk_system_directory(nk_system_directory_kind, char *, uint32_t *) {
    return unsupported("browser filesystem paths are unavailable");
}

EMSCRIPTEN_KEEPALIVE void nk_web_host_device_orientation_permission(uint32_t request,
                                                                    nk_result result) {
    if (pending_device_orientation_requests.erase(static_cast<nk_request_id>(request)) == 0)
        return;
    nk::core::QueuedEvent event;
    event.kind = NK_EVENT_DEVICE_ORIENTATION_PERMISSION_COMPLETE;
    event.source = NK_INVALID_HANDLE;
    event.request_id = static_cast<nk_request_id>(request);
    event.result = result;
    nk::core::push_event(std::move(event));
}

EMSCRIPTEN_KEEPALIVE void nk_web_host_sensor_permission(uint32_t request, nk_result result) {
    if (pending_sensor_permission_requests.erase(static_cast<nk_request_id>(request)) == 0)
        return;
    const auto status = result == NK_OK                  ? NK_SENSOR_PERMISSION_GRANTED
                        : result == NK_ERROR_UNSUPPORTED ? NK_SENSOR_PERMISSION_DENIED
                                                         : NK_SENSOR_PERMISSION_UNAVAILABLE;
    if (web_sensor_permission_complete)
        web_sensor_permission_complete(static_cast<nk_request_id>(request), result, status);
}

EMSCRIPTEN_KEEPALIVE void nk_web_host_sensor_update(uint32_t sensor, uint32_t type, float x,
                                                    float y, float z, float w, int accuracy) {
    switch (type) {
    case NK_SENSOR_ACCELEROMETER:
    case NK_SENSOR_GYROSCOPE:
    case NK_SENSOR_LINEAR_ACCELERATION:
        break;
    default:
        return;
    }
    const float values[4] = {x, y, z, w};
    const auto status = accuracy <= 0   ? NK_SENSOR_ACCURACY_UNAVAILABLE
                        : accuracy == 1 ? NK_SENSOR_ACCURACY_LOW
                        : accuracy == 2 ? NK_SENSOR_ACCURACY_MEDIUM
                                        : NK_SENSOR_ACCURACY_HIGH;
    if (web_sensor_publish)
        web_sensor_publish(static_cast<nk_sensor>(sensor), static_cast<nk_sensor_type>(type),
                           values, status);
}

nk_result NK_CALL nk_system_locale(char *buffer, uint32_t *inout_size) {
    if (const auto result = nk::core::require_ui_thread(); result != NK_OK)
        return result;
    nk::core::clear_error();
    const auto result = nk::web::copy_locale(buffer, inout_size);
    if (result == NK_ERROR_INVALID_ARGUMENT)
        nk::core::set_error("browser locale size output is null");
    else if (result == NK_ERROR_BUFFER_TOO_SMALL)
        nk::core::set_error("browser locale output buffer is too small");
    else if (result == NK_ERROR_UNSUPPORTED)
        nk::core::set_error("browser locale is unavailable");
    return result;
}

nk_result NK_CALL nk_system_get_appearance(nk_system_appearance *appearance) {
    if (const auto result = nk::core::require_ui_thread(); result != NK_OK)
        return result;
    nk::core::clear_error();
    if (!appearance || appearance->struct_size < sizeof(*appearance))
        return invalid_argument("invalid browser appearance output");
    const auto size = appearance->struct_size;
    *appearance = {};
    appearance->struct_size = size;
    if (!nk::web::get_appearance(appearance))
        return unsupported("browser appearance queries are unavailable");
    return NK_OK;
}

nk_result NK_CALL nk_clipboard_set_text(const char *text) {
    if (const auto result = nk::core::require_ui_thread(); result != NK_OK)
        return result;
    if (!text)
        return invalid_argument("web clipboard text is null");
    if (!nk::web::set_clipboard_text(text))
        return unsupported("browser clipboard write is unavailable");
    return NK_OK;
}

nk_result NK_CALL nk_clipboard_read_text(nk_request_id *out_request) {
    if (const auto result = nk::core::require_ui_thread(); result != NK_OK)
        return result;
    if (!out_request)
        return invalid_argument("web clipboard request output is null");
    *out_request = NK_INVALID_REQUEST_ID;
    const auto request = nk::core::next_request_id();
    if (!nk::web::read_clipboard_text(request))
        return unsupported("browser clipboard read is unavailable");
    *out_request = request;
    return NK_OK;
}

nk_result NK_CALL nk_clipboard_set_resources(const nk_resource *resources,
                                             uint32_t resource_count) {
    if (const auto result = nk::core::require_ui_thread(); result != NK_OK)
        return result;
    if (const auto result = nk::platform::validate_resources(resources, resource_count, false);
        result != NK_OK)
        return result;
    std::string uris;
    for (uint32_t index = 0; index < resource_count; ++index) {
        if (!uris.empty())
            uris += "\r\n";
        uris += resources[index].uri;
    }
    if (!nk::web::set_clipboard_resources(uris.c_str()))
        return unsupported("browser resource clipboard write is unavailable");
    return NK_OK;
}

nk_result NK_CALL nk_clipboard_read_resources(nk_request_id *out_request) {
    if (const auto result = nk::core::require_ui_thread(); result != NK_OK)
        return result;
    if (!out_request)
        return invalid_argument("web resource clipboard request output is null");
    *out_request = NK_INVALID_REQUEST_ID;
    const auto request = nk::core::next_request_id();
    if (!nk::web::read_clipboard_resources(request))
        return unsupported("browser resource clipboard read is unavailable");
    *out_request = request;
    return NK_OK;
}

nk_result NK_CALL nk_clipboard_set_image(uint32_t width, uint32_t height, const uint8_t *pixels,
                                         uint32_t pixel_bytes) {
    if (const auto result = nk::core::require_ui_thread(); result != NK_OK)
        return result;
    if (const auto valid =
            nk::platform::validate_clipboard_image_input(width, height, pixels, pixel_bytes);
        valid != NK_OK)
        return valid;
    if (!nk::web::set_clipboard_image(width, height, pixels, pixel_bytes))
        return unsupported("browser clipboard image write is unavailable");
    return NK_OK;
}

nk_result NK_CALL nk_clipboard_formats(nk_clipboard_format_flags *out_formats) {
    if (const auto result = nk::core::require_ui_thread(); result != NK_OK)
        return result;
    if (!out_formats)
        return invalid_argument("web clipboard formats output is null");
    *out_formats = 0;
    return unsupported("browser synchronous clipboard format inspection is unavailable");
}

nk_result NK_CALL nk_clipboard_read_image(nk_request_id *out_request) {
    if (const auto result = nk::core::require_ui_thread(); result != NK_OK)
        return result;
    if (!out_request)
        return invalid_argument("web clipboard image request output is null");
    *out_request = NK_INVALID_REQUEST_ID;
    const auto request = nk::core::next_request_id();
    if (!nk::web::read_clipboard_image(request))
        return unsupported("browser clipboard image read is unavailable");
    *out_request = request;
    return NK_OK;
}

nk_result NK_CALL nk_share(const nk_share_options *options) {
    if (const auto result = nk::core::require_ui_thread(); result != NK_OK)
        return result;
    if (!options || options->struct_size < sizeof(*options) || options->flags != 0 ||
        (!options->text && options->resource_count == 0))
        return invalid_argument("invalid or empty web share options");
    if (const auto result =
            nk::platform::validate_resources(options->resources, options->resource_count, true);
        result != NK_OK)
        return result;
    std::string uris;
    for (uint32_t index = 0; index < options->resource_count; ++index) {
        if (!uris.empty())
            uris += "\r\n";
        uris += options->resources[index].uri;
    }
    if (!nk::web::share(options->title ? options->title : "", options->text ? options->text : "",
                        uris.c_str()))
        return unsupported("browser Web Share API is unavailable or requires a user gesture");
    return NK_OK;
}

nk_result NK_CALL nk_shell_open_url(const char *url) {
    if (const auto result = nk::core::require_ui_thread(); result != NK_OK)
        return result;
    if (!valid_web_uri(url))
        return invalid_argument("web shell URL is invalid");
    if (!nk::web::open_url(url))
        return unsupported("browser URL opening is unavailable");
    return NK_OK;
}

nk_result NK_CALL nk_shell_open_resource(const nk_resource *resource) {
    if (const auto result = nk::core::require_ui_thread(); result != NK_OK)
        return result;
    if (!resource || resource->struct_size < sizeof(*resource) || !valid_web_uri(resource->uri) ||
        !nk::platform::valid_utf8(resource->mime_type) ||
        !nk::platform::valid_utf8(resource->display_name))
        return invalid_argument("web resource shell arguments are invalid");
    if (!nk::web::open_url(resource->uri))
        return unsupported("browser resource opening is unavailable");
    return NK_OK;
}

nk_result NK_CALL nk_notification_show(const nk_notification_options *options,
                                       nk_request_id *out_request) {
    if (const auto result = nk::core::require_ui_thread(); result != NK_OK)
        return result;
    if (!options || options->struct_size < sizeof(*options) || !out_request || !options->title ||
        !*options->title || (options->flags & ~NK_NOTIFICATION_SILENT) || options->reserved != 0 ||
        !nk::platform::valid_utf8(options->title) || !nk::platform::valid_utf8(options->body) ||
        !nk::platform::valid_utf8(options->icon))
        return invalid_argument("invalid web notification options");
    *out_request = NK_INVALID_REQUEST_ID;
    const auto request = nk::core::next_request_id();
    pending_notifications.insert(request);
    if (!nk::web::show_notification(request, options->title, options->body ? options->body : "",
                                    options->icon ? options->icon : "",
                                    (options->flags & NK_NOTIFICATION_SILENT) != 0)) {
        pending_notifications.erase(request);
        return unsupported("browser notifications are unavailable");
    }
    *out_request = request;
    return NK_OK;
}

nk_result NK_CALL nk_notification_close(nk_request_id request) {
    if (const auto result = nk::core::require_ui_thread(); result != NK_OK)
        return result;
    if (!request || pending_notifications.find(request) == pending_notifications.end()) {
        nk::core::set_error("invalid or completed web notification request");
        return NK_ERROR_INVALID_REQUEST;
    }
    if (!nk::web::close_notification(request)) {
        nk::core::set_error("web notification is no longer active");
        return NK_ERROR_INVALID_REQUEST;
    }
    pending_notifications.erase(request);
    nk::core::QueuedEvent event;
    event.kind = NK_EVENT_NOTIFICATION_DISMISSED;
    event.request_id = request;
    return nk::core::push_event(std::move(event));
}

} // extern "C"
