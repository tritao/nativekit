#include "web/web_internal.h"
#include <cstdio>
#include <string_view>

namespace nk::web_backend {

static const char *cursor_name(nk_cursor_shape shape) {
    switch (shape) {
    case NK_CURSOR_ARROW:
        return "default";
    case NK_CURSOR_IBEAM:
        return "text";
    case NK_CURSOR_CROSSHAIR:
        return "crosshair";
    case NK_CURSOR_HAND:
        return "pointer";
    case NK_CURSOR_HORIZONTAL_RESIZE:
        return "ew-resize";
    case NK_CURSOR_VERTICAL_RESIZE:
        return "ns-resize";
    case NK_CURSOR_NWSE_RESIZE:
        return "nwse-resize";
    case NK_CURSOR_NESW_RESIZE:
        return "nesw-resize";
    case NK_CURSOR_MOVE:
        return "move";
    case NK_CURSOR_NOT_ALLOWED:
        return "not-allowed";
    default:
        return nullptr;
    }
}

static std::string base64(std::string_view value) {
    constexpr char alphabet[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string result;
    result.reserve((value.size() + 2) / 3 * 4);
    for (std::size_t index = 0; index < value.size(); index += 3) {
        const auto first = static_cast<unsigned char>(value[index]);
        const auto second = index + 1 < value.size() ? static_cast<unsigned char>(value[index + 1])
                                                     : static_cast<unsigned char>(0);
        const auto third = index + 2 < value.size() ? static_cast<unsigned char>(value[index + 2])
                                                    : static_cast<unsigned char>(0);
        result.push_back(alphabet[first >> 2]);
        result.push_back(alphabet[((first & 0x03) << 4) | (second >> 4)]);
        result.push_back(index + 1 < value.size() ? alphabet[((second & 0x0f) << 2) | (third >> 6)]
                                                  : '=');
        result.push_back(index + 2 < value.size() ? alphabet[third & 0x3f] : '=');
    }
    return result;
}

static std::string custom_cursor_css(const nk_cursor_image &image) {
    std::string svg;
    svg.reserve(static_cast<std::size_t>(image.width) * image.height * 32);
    svg += "<svg xmlns=\"http://www.w3.org/2000/svg\" width=\"";
    svg += std::to_string(image.width);
    svg += "\" height=\"";
    svg += std::to_string(image.height);
    svg += "\" shape-rendering=\"crispEdges\"><g>";
    const auto *pixels = static_cast<const unsigned char *>(image.rgba);
    for (int32_t y = 0; y < image.height; ++y) {
        const auto *row = pixels + static_cast<std::size_t>(y) * image.stride;
        for (int32_t x = 0; x < image.width; ++x) {
            const auto *pixel = row + static_cast<std::size_t>(x) * 4;
            if (pixel[3] == 0)
                continue;
            char color[8]{};
            std::snprintf(color, sizeof(color), "#%02x%02x%02x", pixel[0], pixel[1], pixel[2]);
            svg += "<rect x=\"";
            svg += std::to_string(x);
            svg += "\" y=\"";
            svg += std::to_string(y);
            svg += "\" width=\"1\" height=\"1\" fill=\"";
            svg += color;
            svg += "\"";
            if (pixel[3] != 255) {
                svg += " fill-opacity=\"";
                svg += std::to_string(static_cast<double>(pixel[3]) / 255.0);
                svg += "\"";
            }
            svg += "/>";
        }
    }
    svg += "</g></svg>";
    return "url(data:image/svg+xml;base64," + base64(svg) + ") " + std::to_string(image.hotspot_x) +
           " " + std::to_string(image.hotspot_y) + ", auto";
}

void apply_cursor(WebWindowResource &window) {
    if (window.cursor_mode != NK_CURSOR_MODE_NORMAL) {
        nk::web::set_cursor(window.selector.c_str(), "none");
        return;
    }
    if (window.cursor && !window.cursor->css.empty())
        nk::web::set_cursor(window.selector.c_str(), window.cursor->css.c_str());
    else
        nk::web::set_cursor(window.selector.c_str(),
                            window.cursor ? cursor_name(window.cursor->shape) : "default");
}

} // namespace nk::web_backend

using namespace nk::web_backend;

extern "C" {

nk_result NK_CALL nk_key_get_state(nk_handle handle, nk_key key, nk_input_action *out_action) {
    if (const auto result = nk::core::require_ui_thread(); result != NK_OK)
        return result;
    if (!out_action || key > NK_KEY_LAST)
        return invalid_argument("invalid web key-state output");
    auto window = get_window(handle);
    if (!window)
        return invalid_handle("invalid web input window handle");
    *out_action = window->keys[key];
    return NK_OK;
}

nk_result NK_CALL nk_pointer_button_get_state(nk_handle handle, nk_pointer_button button,
                                              nk_input_action *out_action) {
    if (const auto result = nk::core::require_ui_thread(); result != NK_OK)
        return result;
    if (!out_action || button > NK_POINTER_BUTTON_LAST)
        return invalid_argument("invalid web pointer-state output");
    auto window = get_window(handle);
    if (!window)
        return invalid_handle("invalid web input window handle");
    *out_action = window->buttons[button];
    return NK_OK;
}

nk_result NK_CALL nk_pointer_get_position(nk_handle handle, double *out_x, double *out_y) {
    if (const auto result = nk::core::require_ui_thread(); result != NK_OK)
        return result;
    if (!out_x || !out_y)
        return invalid_argument("invalid web pointer-position output");
    auto window = get_window(handle);
    if (!window)
        return invalid_handle("invalid web input window handle");
    *out_x = window->pointer_x;
    *out_y = window->pointer_y;
    return NK_OK;
}

nk_result NK_CALL nk_cursor_create_standard(nk_cursor_shape shape, nk_handle *out_cursor) {
    if (const auto result = nk::core::require_ui_thread(); result != NK_OK)
        return result;
    if (!out_cursor)
        return invalid_argument("web cursor output is null");
    *out_cursor = NK_INVALID_HANDLE;
    if (!cursor_name(shape))
        return invalid_argument("invalid standard cursor shape");
    auto cursor = std::make_shared<WebCursorResource>();
    cursor->shape = shape;
    cursor->handle = nk::core::handles().insert(nk::core::ResourceType::cursor, cursor);
    if (cursor->handle == NK_INVALID_HANDLE)
        return invalid_argument("web cursor handle registry is full");
    *out_cursor = cursor->handle;
    return NK_OK;
}
nk_result NK_CALL nk_cursor_create_custom(const nk_cursor_image *image, nk_handle *out_cursor) {
    return nk::core::result_boundary(
        "unexpected error while creating custom Web cursor", [&]() -> nk_result {
            if (const auto result = nk::core::require_ui_thread(); result != NK_OK)
                return result;
            if (!image || image->struct_size < sizeof(*image) || !out_cursor || !image->rgba ||
                image->width <= 0 || image->height <= 0 || image->width > INT32_MAX / 4 ||
                image->stride < image->width * 4 || image->hotspot_x < 0 || image->hotspot_y < 0 ||
                image->hotspot_x >= image->width || image->hotspot_y >= image->height)
                return invalid_argument("invalid custom Web cursor image");
            *out_cursor = NK_INVALID_HANDLE;
            auto cursor = std::make_shared<WebCursorResource>();
            cursor->css = custom_cursor_css(*image);
            cursor->handle = nk::core::handles().insert(nk::core::ResourceType::cursor, cursor);
            if (cursor->handle == NK_INVALID_HANDLE)
                return resource_error(NK_ERROR_OUT_OF_MEMORY, "Web cursor handle registry is full");
            *out_cursor = cursor->handle;
            return NK_OK;
        });
}
nk_result NK_CALL nk_cursor_destroy(nk_handle handle) {
    if (const auto result = nk::core::require_ui_thread(); result != NK_OK)
        return result;
    if (!get_resource<WebCursorResource>(handle, nk::core::ResourceType::cursor,
                                         "invalid web cursor handle"))
        return invalid_handle("invalid web cursor handle");
    return nk::core::handles().erase(handle, nk::core::ResourceType::cursor)
               ? NK_OK
               : NK_ERROR_INVALID_HANDLE;
}
nk_result NK_CALL nk_window_set_cursor(nk_handle window_handle, nk_handle cursor_handle) {
    if (const auto result = nk::core::require_ui_thread(); result != NK_OK)
        return result;
    auto window = get_window(window_handle);
    if (!window)
        return invalid_handle("invalid web window handle");
    std::shared_ptr<WebCursorResource> cursor;
    if (cursor_handle != NK_INVALID_HANDLE) {
        cursor = get_resource<WebCursorResource>(cursor_handle, nk::core::ResourceType::cursor,
                                                 "invalid web cursor handle");
        if (!cursor)
            return invalid_handle("invalid web cursor handle");
    }
    window->cursor = std::move(cursor);
    apply_cursor(*window);
    return NK_OK;
}
nk_result NK_CALL nk_window_set_cursor_mode(nk_handle handle, nk_cursor_mode mode) {
    if (const auto result = nk::core::require_ui_thread(); result != NK_OK)
        return result;
    if (mode > NK_CURSOR_MODE_DISABLED)
        return invalid_argument("invalid web cursor mode");
    auto window = get_window(handle);
    if (!window)
        return invalid_handle("invalid web window handle");
    // Captured keeps a press's pointer events on the canvas, which pointer capture does; only
    // disabled (relative) mode locks the pointer.
    if (window->cursor_mode == NK_CURSOR_MODE_CAPTURED && mode != NK_CURSOR_MODE_CAPTURED)
        nk::web::set_pointer_capture(window->selector.c_str(), false);
    if (window->cursor_mode == NK_CURSOR_MODE_DISABLED && mode != NK_CURSOR_MODE_DISABLED)
        nk::web::exit_pointer_lock();
    if (mode != NK_CURSOR_MODE_DISABLED) {
        // Capture is best effort: without a pressed pointer, events still reach the canvas while
        // over it.
        if (mode == NK_CURSOR_MODE_CAPTURED)
            nk::web::set_pointer_capture(window->selector.c_str(), true);
        window->cursor_mode = mode;
        apply_cursor(*window);
        return NK_OK;
    }
    if (!nk::web::request_pointer_lock(window->selector.c_str()))
        return unsupported("browser pointer lock requires a user gesture and page permission");
    window->cursor_mode = mode;
    apply_cursor(*window);
    return NK_OK;
}
nk_result NK_CALL nk_window_get_cursor_mode(nk_handle handle, nk_cursor_mode *out_mode) {
    if (const auto result = nk::core::require_ui_thread(); result != NK_OK)
        return result;
    if (!out_mode)
        return invalid_argument("web cursor mode output is null");
    auto window = get_window(handle);
    if (!window)
        return invalid_handle("invalid web window handle");
    *out_mode = window->cursor_mode;
    return NK_OK;
}
uint32_t NK_CALL nk_raw_pointer_motion_supported(void) {
    return 0;
}

} // extern "C"
