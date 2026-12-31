#include "web/host_internal.h"

#include "nativekit_web_config.h"
#include "nativekit_system.h"

#include <emscripten/emscripten.h>

#include <utility>

namespace nk::web_host_hooks {
void (*remove_drop_handlers)(const char *) noexcept = nullptr;
void (*remove_device_orientation)() noexcept = nullptr;
} // namespace nk::web_host_hooks

// The JavaScript of the host calls back into EMSCRIPTEN_KEEPALIVE functions through ccall.
// Declaring it as a dependency links it into every host without asking applications to export it,
// which would override the runtime methods they export themselves. Every host translation unit
// needs this one, so it is always linked with them.
EM_JS_DEPS(nativekit_web_host, "$ccall");

// clang-format off
EM_JS(int, nk_web_in_worker, (), { return typeof document === "undefined" ? 1 : 0; });
// clang-format on

// clang-format off
// What a worker host asks of its page: the cursor to show, and text to put on the clipboard.
EM_JS(int, nk_web_tell_page, (const char *hook, const char *value), {
    const callback = Module[UTF8ToString(hook)];
    if (typeof callback !== "function")
        return 0;
    callback(UTF8ToString(value));
    return 1;
});

EM_JS(int, nk_web_open_url, (const char *url), {
    const value = UTF8ToString(url);
    if (!value)
        return 0;
    try {
        const opened = window.open(value, "_blank", "noopener,noreferrer");
        if (!opened)
            window.location.assign(value);
        return 1;
    } catch (error) {
        return 0;
    }
});

EM_JS(int, nk_web_show_notification,
      (double request, const char *title, const char *body, const char *icon, int silent,
       int event_delivered, int event_activated, int event_dismissed, int event_failed,
       int result_ok, int result_unsupported, int result_unknown), {
          if (typeof Notification === "undefined")
              return 0;
          const requestKey = String(request);
          const titleValue = UTF8ToString(title);
          const bodyValue = body ? UTF8ToString(body) : "";
          const iconValue = icon ? UTF8ToString(icon) : "";
          const options = {body: bodyValue, silent: !!silent};
          if (iconValue)
              options.icon = iconValue;
          const complete = (kind, result) => {
              ccall("nk_web_host_notification_event", null,
                    ["number", "number", "number"], [request, kind, result]);
          };
          const show = () => {
              try {
                  const notification = new Notification(titleValue, options);
                  Module._nkNativeKitNotifications = Module._nkNativeKitNotifications || {};
                  Module._nkNativeKitNotifications[requestKey] = notification;
                  notification.onclick = () => complete(event_activated, result_ok);
                  notification.onclose = () => {
                      if (Module._nkNativeKitNotifications[requestKey] !== notification)
                          return;
                      delete Module._nkNativeKitNotifications[requestKey];
                      complete(event_dismissed, result_ok);
                  };
                  notification.onerror = () => {
                      if (Module._nkNativeKitNotifications[requestKey] === notification)
                          delete Module._nkNativeKitNotifications[requestKey];
                      complete(event_failed, result_unknown);
                  };
                  complete(event_delivered, result_ok);
              } catch (error) {
                  complete(event_failed, result_unknown);
              }
          };
          if (Notification.permission === "granted")
              show();
          else if (Notification.permission === "default")
              Notification.requestPermission().then(permission => {
                  if (permission === "granted")
                      show();
                  else
                      complete(event_failed, result_unsupported);
              }).catch(() => complete(event_failed, result_unknown));
          else
              complete(event_failed, result_unsupported);
          return 1;
      });

EM_JS(int, nk_web_notification_supported, (), {
    return typeof Notification !== "undefined" ? 1 : 0;
});

EM_JS(int, nk_web_close_notification, (double request), {
    const key = String(request);
    const notifications = Module._nkNativeKitNotifications || {};
    const notification = notifications[key];
    if (!notification)
        return 0;
    delete notifications[key];
    notification.close();
    return 1;
});

EM_JS(void, nk_web_install_lifecycle_handlers, (), {
    if (Module._nkNativeKitLifecycleInstalled) return;
    Module._nkNativeKitLifecycleInstalled = true;
    document.addEventListener('visibilitychange', () =>
        _nk_web_host_lifecycle(0, document.visibilityState === 'visible' ? 1 : 0));
    window.addEventListener('pagehide', () => _nk_web_host_lifecycle(1, 0));
    window.addEventListener('pageshow', event => {
        if (event.persisted) _nk_web_host_lifecycle(2, 0);
    });
});
// clang-format on

namespace nk::web::detail {

std::unordered_map<uint32_t, std::unique_ptr<HostState>> host_states;
std::unordered_map<std::string, HostState *> host_states_by_selector;

bool headless() noexcept {
    static const bool value = nk_web_in_worker() != 0;
    return value;
}

HostState *state_for_route(uint32_t route) {
    const auto found = host_states.find(route);
    return found == host_states.end() ? nullptr : found->second.get();
}

HostState *state_for_selector(const char *selector) {
    if (!selector)
        return nullptr;
    const auto found = host_states_by_selector.find(selector);
    return found == host_states_by_selector.end() ? nullptr : found->second;
}

HostState *primary_state() {
    return host_states.empty() ? nullptr : host_states.begin()->second.get();
}

bool tell_page(const char *hook, const char *value) noexcept {
    return nk_web_tell_page(hook, value) != 0;
}

} // namespace nk::web::detail

using namespace nk::web::detail;

extern "C" EMSCRIPTEN_KEEPALIVE void
nk_web_host_notification_event(uint32_t request, nk_event_kind kind, nk_result result) {
    auto *state = primary_state();
    if (!state || !state->callbacks.notification)
        return;
    nk::web::NotificationEvent event{};
    event.request = static_cast<nk_request_id>(request);
    event.kind = kind;
    event.result = result;
    state->callbacks.notification(event, state->user_data);
}

namespace nk::web {

bool open_url(const char *url) noexcept {
    if (headless())
        return false;
    return url && nk_web_open_url(url) != 0;
}

bool show_notification(nk_request_id request, const char *title, const char *body, const char *icon,
                       bool silent) noexcept {
    if (headless())
        return false;
    if (!title || !body || !icon || request == NK_INVALID_REQUEST_ID)
        return false;
    return nk_web_show_notification(static_cast<double>(request), title, body, icon, silent ? 1 : 0,
                                    NK_EVENT_NOTIFICATION_DELIVERED,
                                    NK_EVENT_NOTIFICATION_ACTIVATED,
                                    NK_EVENT_NOTIFICATION_DISMISSED, NK_EVENT_NOTIFICATION_FAILED,
                                    NK_OK, NK_ERROR_UNSUPPORTED, NK_ERROR_UNKNOWN) != 0;
}

bool close_notification(nk_request_id request) noexcept {
    return request != NK_INVALID_REQUEST_ID &&
           nk_web_close_notification(static_cast<double>(request)) != 0;
}

bool notification_supported() noexcept {
    return nk_web_notification_supported() != 0;
}

bool install_callbacks(const char *selector, uint32_t route, const HostCallbacks &callbacks,
                       void *user_data) noexcept {
    if (!selector || !*selector || route == 0 || host_states.find(route) != host_states.end() ||
        state_for_selector(selector))
        return false;
    auto state = std::make_unique<HostState>();
    state->selector = selector;
    state->route = route;
    state->callbacks = callbacks;
    state->user_data = user_data;
    state->installed = true;
    auto *state_ptr = state.get();
    host_states.emplace(route, std::move(state));
    host_states_by_selector.emplace(state_ptr->selector, state_ptr);

    if (headless()) {
        install_context_handlers(*state_ptr, selector);
        install_worker_input(route);
        return true;
    }
    install_canvas_handlers(*state_ptr);
    install_input_handlers(*state_ptr, selector);
    install_orientation_handlers(callbacks);
    nk_web_install_lifecycle_handlers();
    return true;
}

void remove_callbacks(const char *selector, uint32_t route) noexcept {
    auto found = host_states.find(route);
    if (found == host_states.end())
        return;
    auto *state = found->second.get();
    const char *target = selector && *selector ? selector : state->selector.c_str();
    if (headless()) {
        host_states_by_selector.erase(state->selector);
        host_states.erase(found);
        return;
    }
    remove_input_handlers(*state, target);
    remove_canvas_handlers(*state, target);
    if (nk::web_host_hooks::remove_drop_handlers)
        nk::web_host_hooks::remove_drop_handlers(target);
    host_states_by_selector.erase(state->selector);
    host_states.erase(found);
    if (host_states.empty()) {
        remove_input_window_handlers();
        remove_canvas_window_handlers();
        remove_orientation_handlers();
    }
}

void remove_callbacks() noexcept {
    while (!host_states.empty()) {
        const auto route = host_states.begin()->first;
        remove_callbacks(nullptr, route);
    }
}

} // namespace nk::web
