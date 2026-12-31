#include "web/web_internal.h"
#include "nativekit_webview.h"
#include <unordered_map>

namespace nk::web_backend {

struct WebViewResource final : nk::core::Resource {
    nk_handle handle = NK_INVALID_HANDLE;
    nk_handle parent = NK_INVALID_HANDLE;
    uint64_t generation = 0;
    int32_t x = 0;
    int32_t y = 0;
    int32_t width = 0;
    int32_t height = 0;
    bool visible = true;
    std::unordered_set<nk_request_id> pending_evals;
};

static std::unordered_map<nk_handle, std::shared_ptr<WebViewResource>> web_webviews;

static std::shared_ptr<WebViewResource> get_webview(nk_handle handle) {
    return std::static_pointer_cast<WebViewResource>(
        nk::core::handles().get(handle, nk::core::ResourceType::webview));
}

static std::vector<std::byte> bytes_of_utf8(const char *text) {
    if (!text)
        return {};
    const auto length = std::strlen(text);
    const auto *first = reinterpret_cast<const std::byte *>(text);
    return {first, first + length};
}

void shutdown_webviews() {
    for (const auto &entry : web_webviews)
        nk::web::webview_destroy(static_cast<uint32_t>(entry.first));
    web_webviews.clear();
}

void destroy_child_webviews(nk_handle handle) {
    std::vector<nk_handle> child_webviews;
    for (const auto &entry : web_webviews) {
        if (entry.second && entry.second->parent == handle)
            child_webviews.push_back(entry.first);
    }
    for (const auto child : child_webviews)
        nk_webview_destroy(child);
}

} // namespace nk::web_backend

using namespace nk::web_backend;

extern "C" {

EMSCRIPTEN_KEEPALIVE void nk_web_host_webview_message(uint32_t id, int32_t status,
                                                      const char *payload) {
    auto view = get_webview(static_cast<nk_handle>(id));
    if (!view || !nk::core::is_runtime_generation(view->generation))
        return;
    nk::core::QueuedEvent event;
    event.kind = NK_EVENT_WEBVIEW_MESSAGE;
    event.source = view->handle;
    event.result = status == 0 ? NK_OK : static_cast<nk_result>(status);
    event.data = bytes_of_utf8(payload);
    (void)nk::core::push_event(std::move(event));
}

EMSCRIPTEN_KEEPALIVE void nk_web_host_webview_navigated(uint32_t id, const char *url) {
    auto view = get_webview(static_cast<nk_handle>(id));
    if (!view || !nk::core::is_runtime_generation(view->generation))
        return;
    nk::core::QueuedEvent event;
    event.kind = NK_EVENT_WEBVIEW_NAVIGATED;
    event.source = view->handle;
    event.data = bytes_of_utf8(url);
    (void)nk::core::push_event(std::move(event));
}

EMSCRIPTEN_KEEPALIVE void nk_web_host_webview_title(uint32_t id, const char *title) {
    auto view = get_webview(static_cast<nk_handle>(id));
    if (!view || !nk::core::is_runtime_generation(view->generation))
        return;
    nk::core::QueuedEvent event;
    event.kind = NK_EVENT_WEBVIEW_TITLE_CHANGED;
    event.source = view->handle;
    event.data = bytes_of_utf8(title);
    (void)nk::core::push_event(std::move(event));
}

EMSCRIPTEN_KEEPALIVE void nk_web_host_webview_eval_complete(uint32_t id, uint32_t request,
                                                            int32_t status, const char *payload) {
    auto view = get_webview(static_cast<nk_handle>(id));
    if (!view || !nk::core::is_runtime_generation(view->generation))
        return;
    const auto req = static_cast<nk_request_id>(request);
    if (view->pending_evals.erase(req) == 0)
        return;
    nk::core::QueuedEvent event;
    event.kind = NK_EVENT_WEBVIEW_EVAL_COMPLETE;
    event.source = view->handle;
    event.request_id = req;
    event.result = status == 0 ? NK_OK : static_cast<nk_result>(status);
    event.data = bytes_of_utf8(payload);
    (void)nk::core::push_event(std::move(event));
}

nk_result NK_CALL nk_webview_create(nk_handle parent, const nk_webview_options *options,
                                    nk_webview *out_webview) {
    return nk::core::result_boundary(
        "unexpected error while creating web WebView", [&]() -> nk_result {
            if (const auto result = nk::core::require_ui_thread(); result != NK_OK)
                return result;
            if (!out_webview || !options || options->struct_size != sizeof(nk_webview_options))
                return invalid_argument("invalid web WebView options");
            if (options->width <= 0 || options->height <= 0)
                return invalid_argument("web WebView dimensions must be positive");
            const char *selector = "";
            if (parent != NK_INVALID_HANDLE) {
                auto window = get_window(parent);
                if (!window)
                    return invalid_handle("invalid parent window for web WebView");
                selector = window->selector.c_str();
            }
            auto resource = std::make_shared<WebViewResource>();
            resource->parent = parent;
            resource->generation = nk::core::runtime_generation();
            resource->x = options->x;
            resource->y = options->y;
            resource->width = options->width;
            resource->height = options->height;
            resource->visible = (options->flags & NK_WEBVIEW_HIDDEN) == 0;
            const auto handle =
                nk::core::handles().insert(nk::core::ResourceType::webview, resource);
            resource->handle = handle;
            if (!nk::web::webview_create(static_cast<uint32_t>(handle), selector, resource->x,
                                         resource->y, resource->width, resource->height,
                                         resource->visible, options->flags, options->initial_url)) {
                nk::core::handles().erase(handle, nk::core::ResourceType::webview);
                return unsupported("browser DOM is unavailable for WebView");
            }
            web_webviews.emplace(handle, resource);
            nk::core::QueuedEvent ready;
            ready.kind = NK_EVENT_WEBVIEW_READY;
            ready.source = handle;
            (void)nk::core::push_event(std::move(ready));
            *out_webview = handle;
            return NK_OK;
        });
}

nk_result NK_CALL nk_webview_destroy(nk_webview webview) {
    return nk::core::result_boundary(
        "unexpected error while destroying web WebView", [&]() -> nk_result {
            if (const auto result = nk::core::require_ui_thread(); result != NK_OK)
                return result;
            auto view = get_webview(webview);
            if (!view)
                return invalid_handle("invalid web WebView handle");
            for (const auto req : view->pending_evals) {
                nk::core::QueuedEvent cancelled;
                cancelled.kind = NK_EVENT_WEBVIEW_EVAL_COMPLETE;
                cancelled.source = view->handle;
                cancelled.request_id = req;
                cancelled.result = NK_ERROR_INVALID_REQUEST;
                (void)nk::core::push_event(std::move(cancelled));
            }
            view->pending_evals.clear();
            nk::web::webview_destroy(static_cast<uint32_t>(webview));
            web_webviews.erase(webview);
            if (!nk::core::handles().erase(webview, nk::core::ResourceType::webview))
                return invalid_handle("web WebView was already destroyed");
            return NK_OK;
        });
}

nk_result NK_CALL nk_webview_show(nk_webview webview, nk_bool visible) {
    if (const auto result = nk::core::require_ui_thread(); result != NK_OK)
        return result;
    auto view = get_webview(webview);
    if (!view)
        return invalid_handle("invalid web WebView handle");
    view->visible = visible != 0;
    nk::web::webview_show(static_cast<uint32_t>(webview), view->visible);
    return NK_OK;
}

nk_result NK_CALL nk_webview_set_bounds(nk_webview webview, int32_t x, int32_t y, int32_t width,
                                        int32_t height) {
    if (const auto result = nk::core::require_ui_thread(); result != NK_OK)
        return result;
    if (width <= 0 || height <= 0)
        return invalid_argument("web WebView dimensions must be positive");
    auto view = get_webview(webview);
    if (!view)
        return invalid_handle("invalid web WebView handle");
    view->x = x;
    view->y = y;
    view->width = width;
    view->height = height;
    nk::web::webview_set_bounds(static_cast<uint32_t>(webview), x, y, width, height);
    return NK_OK;
}

nk_result NK_CALL nk_webview_navigate(nk_webview webview, const char *url) {
    if (const auto result = nk::core::require_ui_thread(); result != NK_OK)
        return result;
    if (!url || !*url)
        return invalid_argument("web WebView URL must not be empty");
    auto view = get_webview(webview);
    if (!view)
        return invalid_handle("invalid web WebView handle");
    return nk::web::webview_navigate(static_cast<uint32_t>(webview), url)
               ? NK_OK
               : unsupported("web WebView navigate failed");
}

nk_result NK_CALL nk_webview_set_html(nk_webview webview, const char *html, const char *base_url) {
    if (const auto result = nk::core::require_ui_thread(); result != NK_OK)
        return result;
    if (!html)
        return invalid_argument("web WebView HTML must not be null");
    auto view = get_webview(webview);
    if (!view)
        return invalid_handle("invalid web WebView handle");
    return nk::web::webview_set_html(static_cast<uint32_t>(webview), html, base_url)
               ? NK_OK
               : unsupported("web WebView setHtml failed");
}

nk_result NK_CALL nk_webview_can_go_back(nk_webview webview, nk_bool *out_can_go_back) {
    if (const auto result = nk::core::require_ui_thread(); result != NK_OK)
        return result;
    if (!out_can_go_back)
        return invalid_argument("invalid web WebView can_go_back output");
    if (!get_webview(webview))
        return invalid_handle("invalid web WebView handle");
    *out_can_go_back = 0;
    return NK_OK;
}

nk_result NK_CALL nk_webview_can_go_forward(nk_webview webview, nk_bool *out_can_go_forward) {
    if (const auto result = nk::core::require_ui_thread(); result != NK_OK)
        return result;
    if (!out_can_go_forward)
        return invalid_argument("invalid web WebView can_go_forward output");
    if (!get_webview(webview))
        return invalid_handle("invalid web WebView handle");
    *out_can_go_forward = 0;
    return NK_OK;
}

nk_result NK_CALL nk_webview_go_back(nk_webview webview) {
    if (const auto result = nk::core::require_ui_thread(); result != NK_OK)
        return result;
    if (!get_webview(webview))
        return invalid_handle("invalid web WebView handle");
    nk::web::webview_go_back(static_cast<uint32_t>(webview));
    return NK_OK;
}

nk_result NK_CALL nk_webview_go_forward(nk_webview webview) {
    if (const auto result = nk::core::require_ui_thread(); result != NK_OK)
        return result;
    if (!get_webview(webview))
        return invalid_handle("invalid web WebView handle");
    nk::web::webview_go_forward(static_cast<uint32_t>(webview));
    return NK_OK;
}

nk_result NK_CALL nk_webview_reload(nk_webview webview) {
    if (const auto result = nk::core::require_ui_thread(); result != NK_OK)
        return result;
    if (!get_webview(webview))
        return invalid_handle("invalid web WebView handle");
    nk::web::webview_reload(static_cast<uint32_t>(webview));
    return NK_OK;
}

nk_result NK_CALL nk_webview_stop(nk_webview webview) {
    if (const auto result = nk::core::require_ui_thread(); result != NK_OK)
        return result;
    if (!get_webview(webview))
        return invalid_handle("invalid web WebView handle");
    nk::web::webview_stop(static_cast<uint32_t>(webview));
    return NK_OK;
}

nk_result NK_CALL nk_webview_eval(nk_webview webview, const char *script,
                                  nk_request_id *out_request) {
    if (const auto result = nk::core::require_ui_thread(); result != NK_OK)
        return result;
    if (!script || !out_request)
        return invalid_argument("invalid web WebView eval arguments");
    auto view = get_webview(webview);
    if (!view)
        return invalid_handle("invalid web WebView handle");
    const auto request = nk::core::next_request_id();
    view->pending_evals.insert(request);
    if (!nk::web::webview_eval(static_cast<uint32_t>(webview), static_cast<uint32_t>(request),
                               script)) {
        view->pending_evals.erase(request);
        return unsupported("web WebView eval failed");
    }
    *out_request = request;
    return NK_OK;
}

nk_result NK_CALL nk_webview_navigation_decide(nk_request_id, nk_bool) {
    if (const auto result = nk::core::require_ui_thread(); result != NK_OK)
        return result;
    return invalid_argument("no pending web WebView navigation request");
}

} // extern "C"
