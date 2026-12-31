#include "nativekit_clipboard.h"
#include "nativekit_dialog.h"
#include "nativekit_notification.h"
#include "nativekit_resource.h"
#include "nativekit_system.h"
#include "nativekit_view.h"
#include "nativekit_webview.h"
#include "nativekit_window.h"

#include "core/clipboard_image.hpp"
#include "core/error.hpp"
#include "core/resource_events.hpp"
#include "core/runtime.hpp"

namespace {
nk_result unsupported() {
    const auto thread = nk::core::require_ui_thread();
    if (thread != NK_OK)
        return thread;
    nk::core::set_error("this NativeKit build has no platform window backend");
    return NK_ERROR_UNSUPPORTED;
}

/*
 * A bad argument is reported as such whether or not there is a backend, in the backends' order: the UI thread, then the
 * arguments, then availability. `validate` answers NK_OK for good ones.
 */
template <typename Validate> nk_result unsupported_after(Validate &&validate) {
    nk::core::clear_error();
    if (const auto thread = nk::core::require_ui_thread(); thread != NK_OK)
        return thread;
    if (const nk_result valid = validate(); valid != NK_OK)
        return valid;
    return unsupported();
}

[[maybe_unused]] nk_result unsupported_unless_null(const void *argument, const char *message) {
    return unsupported_after([&]() -> nk_result {
        if (argument)
            return NK_OK;
        nk::core::set_error(message);
        return NK_ERROR_INVALID_ARGUMENT;
    });
}
} // namespace

namespace nk::backend {
#if !defined(NK_STUB_ANDROID) && !defined(NK_BACKEND_WEB) && !defined(NK_BACKEND_IOS)
void pump_events() noexcept {}
void shutdown() noexcept {}
#endif
} // namespace nk::backend

extern "C" {
#if !defined(NK_STUB_ANDROID) && !defined(NK_BACKEND_WEB) && !defined(NK_BACKEND_IOS)
nk_capabilities NK_CALL nk_get_capabilities(void) {
    return NK_CAP_RESOURCE_IO | nk::core::optional_capabilities();
}
#endif
#if !defined(NK_BACKEND_WEB)
nk_result NK_CALL nk_window_create(const nk_window_options *, nk_handle *) {
    return unsupported();
}
nk_result NK_CALL nk_window_destroy(nk_handle) {
    return unsupported();
}
nk_result NK_CALL nk_window_show(nk_handle, uint32_t) {
    return unsupported();
}
nk_result NK_CALL nk_window_set_title(nk_handle, const char *) {
    return unsupported();
}
nk_result NK_CALL nk_window_set_icons(nk_handle, const uint8_t *, uint32_t, const nk_icon_image *,
                                      uint32_t) {
    return unsupported();
}
nk_result NK_CALL nk_window_set_bounds(nk_handle, int32_t, int32_t, int32_t, int32_t) {
    return unsupported();
}
nk_result NK_CALL nk_window_get_scale(nk_handle, float *) {
    return unsupported();
}
nk_result NK_CALL nk_window_get_state(nk_handle, nk_window_state *) {
    return unsupported();
}
nk_result NK_CALL nk_window_is_focused(nk_handle, uint32_t *) {
    return unsupported();
}
nk_result NK_CALL nk_window_is_visible(nk_handle, uint32_t *) {
    return unsupported();
}
nk_result NK_CALL nk_window_minimize(nk_handle) {
    return unsupported();
}
nk_result NK_CALL nk_window_maximize(nk_handle) {
    return unsupported();
}
nk_result NK_CALL nk_window_restore(nk_handle) {
    return unsupported();
}
nk_result NK_CALL nk_window_activate(nk_handle) {
    return unsupported();
}
nk_result NK_CALL nk_window_set_fullscreen(nk_handle, uint32_t) {
    return unsupported();
}
nk_result NK_CALL nk_window_request_attention(nk_handle) {
    return unsupported();
}
nk_result NK_CALL nk_window_set_size_limits(nk_handle, const nk_window_size_limits *) {
    return unsupported();
}
nk_result NK_CALL nk_window_get_native(nk_handle, nk_native_window *) {
    return unsupported();
}
nk_result NK_CALL nk_window_wrap_native(const nk_native_window *, nk_handle *) {
    return unsupported();
}
#endif
#if !defined(NK_STUB_ANDROID) && !defined(NK_BACKEND_IOS) && !defined(NK_BACKEND_WEB)
nk_result NK_CALL nk_webview_create(nk_handle, const nk_webview_options *, nk_handle *) {
    return unsupported();
}
nk_result NK_CALL nk_webview_destroy(nk_handle) {
    return unsupported();
}
nk_result NK_CALL nk_webview_show(nk_handle, uint32_t) {
    return unsupported();
}
nk_result NK_CALL nk_webview_set_bounds(nk_handle, int32_t, int32_t, int32_t, int32_t) {
    return unsupported();
}
nk_result NK_CALL nk_webview_navigate(nk_handle, const char *) {
    return unsupported();
}
nk_result NK_CALL nk_webview_set_html(nk_handle, const char *, const char *) {
    return unsupported();
}
nk_result NK_CALL nk_webview_can_go_back(nk_handle, uint32_t *) {
    return unsupported();
}
nk_result NK_CALL nk_webview_can_go_forward(nk_handle, uint32_t *) {
    return unsupported();
}
nk_result NK_CALL nk_webview_go_back(nk_handle) {
    return unsupported();
}
nk_result NK_CALL nk_webview_go_forward(nk_handle) {
    return unsupported();
}
nk_result NK_CALL nk_webview_reload(nk_handle) {
    return unsupported();
}
nk_result NK_CALL nk_webview_stop(nk_handle) {
    return unsupported();
}
nk_result NK_CALL nk_webview_eval(nk_handle, const char *, nk_request_id *) {
    return unsupported();
}
nk_result NK_CALL nk_webview_navigation_decide(nk_request_id, uint32_t) {
    return unsupported();
}
#endif
/*
 * Native child views are implemented by the GTK backend. Guard these when
 * another backend grows its own implementation, as the WebView stubs above do.
 */
nk_result NK_CALL nk_view_create(nk_handle, const nk_view_options *, nk_view *) {
    return unsupported();
}
nk_result NK_CALL nk_view_destroy(nk_view) {
    return unsupported();
}
nk_result NK_CALL nk_view_get_native(nk_view, nk_native_view *) {
    return unsupported();
}
nk_result NK_CALL nk_view_set_bounds(nk_view, int32_t, int32_t, int32_t, int32_t) {
    return unsupported();
}
nk_result NK_CALL nk_view_set_visible(nk_view, uint32_t) {
    return unsupported();
}
nk_result NK_CALL nk_view_set_clip(nk_view, uint32_t, int32_t, int32_t, int32_t, int32_t) {
    return unsupported();
}
nk_result NK_CALL nk_view_commit(nk_view) {
    return unsupported();
}
nk_result NK_CALL nk_view_commit_parent(nk_handle) {
    return unsupported();
}
nk_result NK_CALL nk_view_get_bounds(nk_view, nk_view_bounds *) {
    return unsupported();
}
#if !defined(NK_BACKEND_IOS)
nk_result NK_CALL nk_dialog_message(nk_handle, const nk_message_dialog_options *, nk_request_id *) {
    return unsupported();
}
#endif
#if !defined(NK_STUB_ANDROID) && !defined(NK_BACKEND_IOS) && !defined(NK_BACKEND_WEB)
nk_result NK_CALL nk_dialog_cancel(nk_request_id) {
    return unsupported();
}
#endif
#if !defined(NK_STUB_ANDROID) && !defined(NK_BACKEND_IOS) && !defined(NK_BACKEND_WEB)
nk_result NK_CALL nk_shell_open_url(const char *) {
    return unsupported();
}
#endif
#if !defined(NK_BACKEND_IOS)
nk_result NK_CALL nk_shell_open_file(const char *) {
    return unsupported();
}
nk_result NK_CALL nk_shell_reveal_file(const char *) {
    return unsupported();
}
#endif
#if !defined(NK_STUB_ANDROID) && !defined(NK_BACKEND_IOS) && !defined(NK_BACKEND_WEB)
nk_result NK_CALL nk_shell_open_resource(const nk_resource *) {
    return unsupported();
}
#endif
#if !defined(NK_STUB_ANDROID) && !defined(NK_BACKEND_IOS) && !defined(NK_BACKEND_WEB)
nk_result NK_CALL nk_share(const nk_share_options *) {
    return unsupported();
}
nk_result NK_CALL nk_clipboard_set_resources(const nk_resource *resources,
                                             uint32_t resource_count) {
    return unsupported_after(
        [&] { return nk::platform::validate_resources(resources, resource_count, false); });
}
nk_result NK_CALL nk_clipboard_read_resources(nk_request_id *out_request) {
    return unsupported_unless_null(out_request, "clipboard request output is null");
}
#endif
#if !defined(NK_STUB_ANDROID) && !defined(NK_BACKEND_IOS) && !defined(NK_BACKEND_WEB)
nk_result NK_CALL nk_dialog_open_resource(nk_handle, const nk_file_dialog_options *,
                                          nk_request_id *) {
    return unsupported();
}
nk_result NK_CALL nk_dialog_save_resource(nk_handle, const nk_file_dialog_options *,
                                          nk_request_id *) {
    return unsupported();
}
nk_result NK_CALL nk_dialog_select_resource_directory(nk_handle, const nk_file_dialog_options *,
                                                      nk_request_id *) {
    return unsupported();
}
#endif
#if !defined(NK_STUB_ANDROID) && !defined(NK_BACKEND_IOS) && !defined(NK_BACKEND_WEB)
nk_result NK_CALL nk_system_directory(nk_system_directory_kind, char *, uint32_t *) {
    return unsupported();
}
nk_result NK_CALL nk_system_locale(char *, uint32_t *) {
    return unsupported();
}
#endif
#if !defined(NK_STUB_ANDROID) && !defined(NK_BACKEND_IOS) && !defined(NK_BACKEND_WEB)
nk_result NK_CALL nk_system_get_appearance(nk_system_appearance *) {
    return unsupported();
}
#endif
#if !defined(NK_STUB_ANDROID) && !defined(NK_BACKEND_WEB) && !defined(NK_BACKEND_IOS)
nk_result NK_CALL nk_clipboard_set_text(const char *text) {
    return unsupported_unless_null(text, "clipboard text must not be null");
}
#endif
#if !defined(NK_BACKEND_IOS)
nk_result NK_CALL nk_clipboard_set_files(const char *const *paths, uint32_t path_count) {
    return unsupported_after([&]() -> nk_result {
        if (!paths || path_count == 0) {
            nk::core::set_error("clipboard file list must not be empty");
            return NK_ERROR_INVALID_ARGUMENT;
        }
        for (uint32_t index = 0; index < path_count; ++index) {
            if (!paths[index] || !*paths[index]) {
                nk::core::set_error("clipboard path must not be empty");
                return NK_ERROR_INVALID_ARGUMENT;
            }
        }
        return NK_OK;
    });
}
#endif
#if !defined(NK_STUB_ANDROID) && !defined(NK_BACKEND_WEB) && !defined(NK_BACKEND_IOS)
nk_result NK_CALL nk_clipboard_read_text(nk_request_id *out_request) {
    return unsupported_unless_null(out_request, "clipboard request output is null");
}
#endif
#if !defined(NK_BACKEND_IOS)
nk_result NK_CALL nk_clipboard_read_files(nk_request_id *out_request) {
    return unsupported_unless_null(out_request, "clipboard request output is null");
}
#endif
#if !defined(NK_BACKEND_IOS) && !defined(NK_BACKEND_WEB)
nk_result NK_CALL nk_clipboard_formats(nk_clipboard_format_flags *out_formats) {
    if (out_formats)
        *out_formats = 0;
    return unsupported_unless_null(out_formats, "clipboard formats output is null");
}
nk_result NK_CALL nk_clipboard_set_image(uint32_t width, uint32_t height, const uint8_t *pixels,
                                         uint32_t pixel_bytes) {
    return unsupported_after([&] {
        return nk::platform::validate_clipboard_image_input(width, height, pixels, pixel_bytes);
    });
}
nk_result NK_CALL nk_clipboard_read_image(nk_request_id *out_request) {
    return unsupported_unless_null(out_request, "clipboard request output is null");
}
#endif
#if !defined(NK_BACKEND_WEB)
nk_result NK_CALL nk_window_set_drop_enabled(nk_handle, uint32_t) {
    return unsupported();
}
#endif
#if !defined(NK_STUB_ANDROID) && !defined(NK_BACKEND_IOS) && !defined(NK_BACKEND_WEB)
nk_result NK_CALL nk_notification_show(const nk_notification_options *, nk_request_id *) {
    return unsupported();
}
nk_result NK_CALL nk_notification_close(nk_request_id) {
    return unsupported();
}
#endif
}
