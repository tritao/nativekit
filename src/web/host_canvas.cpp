#include "web/host_internal.h"

#include <emscripten/emscripten.h>
#include <emscripten/html5.h>
#include <emscripten/html5_webgl.h>
#include <emscripten/threading.h>

#include <algorithm>
#include <cmath>
#include <vector>

#ifndef NK_WEB_CANVAS_SELECTOR
#define NK_WEB_CANVAS_SELECTOR "#canvas"
#endif

// Emscripten finds a canvas by selector in the document; without one, by this table.
// clang-format off
EM_JS(int, nk_web_adopt_worker_canvas, (const char *selector), {
    const canvas = Module["canvas"];
    if (!canvas)
        return 0;
    specialHTMLTargets[UTF8ToString(selector)] = canvas;
    return 1;
});
EM_JS_DEPS(nativekit_web_worker, "$specialHTMLTargets");
// clang-format on

// clang-format off
EM_JS(void, nk_web_set_canvas_css_size, (const char *selector, int width, int height), {
    const canvas = document.querySelector(UTF8ToString(selector));
    if (canvas && canvas.getAttribute("data-nativekit-sizing") === "native") {
        canvas.style.width = width + "px";
        canvas.style.height = height + "px";
    }
});

EM_JS(int, nk_web_create_canvas, (const char *selector, int width, int height, int owned), {
    const value = UTF8ToString(selector);
    let canvas = document.querySelector(value);
    let created = false;
    if (!canvas && value.startsWith("#")) {
        canvas = document.createElement("canvas");
        created = true;
        canvas.id = value.slice(1);
        canvas.setAttribute("data-nativekit-owned", owned ? "1" : "0");
        (document.body || document.documentElement).appendChild(canvas);
    }
    if (!canvas || canvas.tagName !== "CANVAS")
        return 0;
    // Existing canvases belong to the embedding page's CSS layout. Hosts can
    // explicitly opt into NativeKit sizing with data-nativekit-sizing="native".
    if (!canvas.getAttribute("data-nativekit-sizing"))
        canvas.setAttribute("data-nativekit-sizing", created ? "native" : "css");
    if (canvas.getAttribute("data-nativekit-sizing") === "native") {
        if (width > 0)
            canvas.style.width = width + "px";
        if (height > 0)
            canvas.style.height = height + "px";
    }
    canvas.tabIndex = 0;
    canvas.setAttribute("aria-label", canvas.getAttribute("aria-label") || "NativeKit canvas");
    return 1;
});

EM_JS(void, nk_web_destroy_canvas, (const char *selector, int owned), {
    if (!owned)
        return;
    const canvas = document.querySelector(UTF8ToString(selector));
    if (canvas && canvas.getAttribute("data-nativekit-owned") === "1")
        canvas.remove();
});

EM_JS(void, nk_web_set_canvas_size_limits,
      (const char *selector, int min_width, int min_height, int max_width, int max_height), {
          const canvas = document.querySelector(UTF8ToString(selector));
          if (!canvas)
              return;
          canvas.style.minWidth = min_width > 0 ? min_width + "px" : "";
          canvas.style.minHeight = min_height > 0 ? min_height + "px" : "";
          canvas.style.maxWidth = max_width > 0 ? max_width + "px" : "";
          canvas.style.maxHeight = max_height > 0 ? max_height + "px" : "";
      });

EM_JS(void, nk_web_set_canvas_aspect_ratio,
      (const char *selector, int numerator, int denominator), {
          const canvas = document.querySelector(UTF8ToString(selector));
          if (!canvas)
              return;
          canvas.style.aspectRatio = numerator > 0 && denominator > 0
                                         ? numerator + " / " + denominator
                                         : "";
      });

// Observe layout independently of the user-resizable flag: a non-resizable
// embedded canvas can still change size through its container or stylesheet.
EM_JS(int, nk_web_observe_canvas_size, (const char *selector, int route), {
    const canvas = document.querySelector(UTF8ToString(selector));
    if (!canvas)
        return 0;
    if (canvas._nkStopSizeObserver)
        canvas._nkStopSizeObserver();
    if (!route)
        return 0;
    const notify = () => ccall("nk_web_host_canvas_resize", null, ["number"], [route]);
    const observer = typeof ResizeObserver !== "undefined" ? new ResizeObserver(notify) : null;
    if (observer)
        observer.observe(canvas, {box: "border-box"});
    let scaleQuery;
    const watchScale = () => {
        if (scaleQuery)
            scaleQuery.removeEventListener("change", onScale);
        scaleQuery = window.matchMedia("(resolution: " + window.devicePixelRatio + "dppx)");
        scaleQuery.addEventListener("change", onScale);
    };
    const onScale = () => {
        watchScale();
        notify();
    };
    watchScale();
    canvas._nkStopSizeObserver = () => {
        if (observer)
            observer.disconnect();
        scaleQuery.removeEventListener("change", onScale);
        delete canvas._nkStopSizeObserver;
    };
    return observer ? 1 : 0;
});

EM_JS(void, nk_web_set_canvas_resizable, (const char *selector, int enabled), {
    const canvas = document.querySelector(UTF8ToString(selector));
    if (!canvas)
        return;
    canvas.style.resize = enabled ? "both" : "none";
    canvas.style.overflow = enabled ? "auto" : "hidden";
});

// Pointer capture needs the id of the pointer that is down, which mouse events do not carry; the canvas remembers it
// from its pointer events. Capturing also routes the compatibility mouse events the host listens to.
EM_JS(void, nk_web_track_pointer, (const char *selector), {
    const element = document.querySelector(UTF8ToString(selector));
    if (!element || element._nkTracksPointer)
        return;
    element._nkTracksPointer = true;
    element.addEventListener("pointerdown", event => { element._nkPointerId = event.pointerId; }, true);
});

EM_JS(int, nk_web_set_pointer_capture, (const char *selector, int captured), {
    const element = document.querySelector(UTF8ToString(selector));
    const pointer = element ? element._nkPointerId : undefined;
    if (pointer === undefined)
        return 0;
    try {
        if (captured)
            element.setPointerCapture(pointer);
        else if (element.hasPointerCapture(pointer))
            element.releasePointerCapture(pointer);
        return 1;
    } catch (error) {
        return 0;
    }
});

EM_JS(void, nk_web_set_canvas_opacity, (const char *selector, float opacity), {
    const canvas = document.querySelector(UTF8ToString(selector));
    if (canvas)
        canvas.style.opacity = String(opacity);
});

EM_JS(void, nk_web_set_canvas_mouse_passthrough, (const char *selector, int enabled), {
    const canvas = document.querySelector(UTF8ToString(selector));
    if (canvas)
        canvas.style.pointerEvents = enabled ? "none" : "auto";
});

EM_JS(void, nk_web_set_canvas_visible, (const char *selector, int visible), {
    const canvas = document.querySelector(UTF8ToString(selector));
    if (canvas)
        canvas.style.visibility = visible ? "visible" : "hidden";
});

EM_JS(void, nk_web_set_document_title, (const char *title), {
    document.title = UTF8ToString(title);
});

EM_JS(void, nk_web_set_canvas_cursor, (const char *selector, const char *cursor), {
    const canvas = document.querySelector(UTF8ToString(selector));
    if (canvas)
        canvas.style.cursor = UTF8ToString(cursor);
});

EM_JS(int, nk_web_keep_awake_supported, (), {
    return typeof navigator !== "undefined" && !!navigator.wakeLock &&
                   typeof navigator.wakeLock.request === "function"
               ? 1
               : 0;
});

EM_JS(int, nk_web_keep_awake_apply, (int enabled), {
    const key = "__nativekitKeepAwake";
    const state = globalThis[key] || (globalThis[key] = {
        requested: false,
        pending: false,
        sentinel: null,
        visibilityListener: null,
        request: null
    });

    if (!enabled) {
        state.requested = false;
        if (state.visibilityListener) {
            document.removeEventListener("visibilitychange", state.visibilityListener);
            state.visibilityListener = null;
        }
        const sentinel = state.sentinel;
        state.sentinel = null;
        if (sentinel && typeof sentinel.release === "function")
            Promise.resolve(sentinel.release()).catch(() => {});
        return 1;
    }

    if (typeof navigator === "undefined" || !navigator.wakeLock ||
        typeof navigator.wakeLock.request !== "function")
        return 0;

    state.requested = true;
    if (!state.request) {
        state.request = () => {
            if (!state.requested || document.visibilityState !== "visible" ||
                state.pending || state.sentinel)
                return;
            state.pending = true;
            let promise;
            try {
                promise = navigator.wakeLock.request("screen");
            } catch (error) {
                state.pending = false;
                return;
            }
            Promise.resolve(promise).then(sentinel => {
                state.pending = false;
                if (!state.requested) {
                    if (sentinel && typeof sentinel.release === "function")
                        Promise.resolve(sentinel.release()).catch(() => {});
                    return;
                }
                state.sentinel = sentinel;
                if (sentinel && typeof sentinel.addEventListener === "function")
                    sentinel.addEventListener("release", () => {
                        if (state.sentinel === sentinel)
                            state.sentinel = null;
                        if (state.requested)
                            state.request();
                    });
            }).catch(() => {
                state.pending = false;
            });
        };
    }
    if (!state.visibilityListener) {
        state.visibilityListener = () => state.request();
        document.addEventListener("visibilitychange", state.visibilityListener);
    }
    state.request();
    return 1;
});
// clang-format on
#if !defined(__EMSCRIPTEN_PTHREADS__)
// clang-format off
EM_JS(void, nk_web_wake_app, (), {
    Module['haxeonWakeSupported'] = true;
    if (typeof Module['haxeonWake'] === 'function')
        Module['haxeonWake']();
});
// clang-format on
#endif

using namespace nk::web::detail;

namespace {

struct FrameRegistration {
    nk::web::FrameCallback callback = nullptr;
    void *user_data = nullptr;
};
std::vector<FrameRegistration> frame_registrations;
bool frame_loop_active = false;
bool resize_callback_installed = false;

EM_BOOL resize_callback(int, const EmscriptenUiEvent *, void *) {
    for (const auto &[route, state] : host_states) {
        (void)route;
        notify_resize(*state);
    }
    return EM_TRUE;
}

EM_BOOL context_callback(int event_type, const void *, void *user_data) {
    auto *state = static_cast<HostState *>(user_data);
    if (state && state->callbacks.context)
        state->callbacks.context(event_type == EMSCRIPTEN_EVENT_WEBGLCONTEXTRESTORED,
                                 state->user_data);
    return EM_TRUE;
}

bool pointer_lock_callback(int, const EmscriptenPointerlockChangeEvent *event, void *user_data) {
    auto *state = static_cast<HostState *>(user_data);
    if (state && state->callbacks.pointer_lock)
        state->callbacks.pointer_lock(event && event->isActive, state->user_data);
    return true;
}

EM_BOOL frame_callback_adapter(double time, void *) {
    if (!frame_loop_active)
        return EM_FALSE;
    for (std::size_t index = 0; index < frame_registrations.size();) {
        const auto registration = frame_registrations[index];
        if (!registration.callback) {
            frame_registrations.erase(frame_registrations.begin() + index);
            continue;
        }
        const bool keep = registration.callback(time, registration.user_data) == EM_TRUE;
        const auto current = std::find_if(frame_registrations.begin(), frame_registrations.end(),
                                          [&](const FrameRegistration &candidate) {
                                              return candidate.callback == registration.callback &&
                                                     candidate.user_data == registration.user_data;
                                          });
        if (current == frame_registrations.end())
            continue;
        if (!keep)
            frame_registrations.erase(current);
        else
            index = static_cast<std::size_t>(current - frame_registrations.begin()) + 1;
    }
    if (frame_registrations.empty()) {
        frame_loop_active = false;
        return EM_FALSE;
    }
    return EM_TRUE;
}

} // namespace

namespace nk::web::detail {

void notify_resize(HostState &state) {
    state.measured_size = {};
    if (!state.callbacks.resize)
        return;
    CanvasSize size{};
    if (canvas_size(state.selector.c_str(), &size))
        state.callbacks.resize(size, state.user_data);
}

void install_context_handlers(HostState &state, const char *selector) noexcept {
    emscripten_set_webglcontextlost_callback(selector, &state, EM_TRUE, context_callback);
    emscripten_set_webglcontextrestored_callback(selector, &state, EM_TRUE, context_callback);
}

void install_canvas_handlers(HostState &state) noexcept {
    const char *selector = state.selector.c_str();
    if (!resize_callback_installed) {
        emscripten_set_resize_callback(EMSCRIPTEN_EVENT_TARGET_WINDOW, nullptr, EM_TRUE,
                                       resize_callback);
        resize_callback_installed = true;
    }
    state.observes_size = nk_web_observe_canvas_size(selector, state.route) != 0;
    nk_web_track_pointer(selector);
    install_context_handlers(state, selector);
    emscripten_set_pointerlockchange_callback(selector, &state, EM_TRUE, pointer_lock_callback);
}

void remove_canvas_handlers(HostState &state, const char *target) noexcept {
    emscripten_set_webglcontextlost_callback(target, &state, EM_TRUE, nullptr);
    emscripten_set_webglcontextrestored_callback(target, &state, EM_TRUE, nullptr);
    emscripten_set_pointerlockchange_callback(target, &state, EM_TRUE, nullptr);
    nk_web_observe_canvas_size(target, 0);
}

void remove_canvas_window_handlers() noexcept {
    if (!resize_callback_installed)
        return;
    emscripten_set_resize_callback(EMSCRIPTEN_EVENT_TARGET_WINDOW, nullptr, EM_TRUE, nullptr);
    resize_callback_installed = false;
}

} // namespace nk::web::detail

extern "C" EMSCRIPTEN_KEEPALIVE void nk_web_host_canvas_resize(uint32_t route) {
    if (auto *state = state_for_route(route))
        notify_resize(*state);
}

extern "C" EMSCRIPTEN_KEEPALIVE void nk_web_inject_resize(uint32_t route, int width, int height, double scale) {
    auto *state = state_for_route(route);
    if (!state || width <= 0 || height <= 0)
        return;
    state->requested_width = width;
    state->requested_height = height;
    state->injected_scale = scale > 0.0 ? scale : 1.0;
    notify_resize(*state);
}

namespace nk::web {

void wake_app() noexcept {
#if defined(__EMSCRIPTEN_PTHREADS__)
    // clang-format off
    MAIN_THREAD_ASYNC_EM_ASM({
        Module['haxeonWakeSupported'] = true;
        if (typeof Module['haxeonWake'] === 'function')
            Module['haxeonWake']();
    }, 0);
    // clang-format on
#else
    nk_web_wake_app();
#endif
}

const char *canvas_selector() noexcept {
    return NK_WEB_CANVAS_SELECTOR;
}

bool create_canvas(const char *selector, bool owned, int32_t width, int32_t height) noexcept {
    if (headless())
        return selector && *selector && nk_web_adopt_worker_canvas(selector) != 0;
    if (!selector || !*selector || width <= 0 || height <= 0)
        return false;
    return nk_web_create_canvas(selector, width, height, owned ? 1 : 0) != 0;
}

void destroy_canvas(const char *selector, bool owned) noexcept {
    if (headless())
        return;
    if (selector && *selector)
        nk_web_destroy_canvas(selector, owned ? 1 : 0);
}

bool canvas_size(const char *selector, CanvasSize *out_size) noexcept {
    if (!out_size)
        return false;
    if (!selector || !*selector)
        return false;
    // Pumping events, drawing and querying the framebuffer can all ask in one frame.
    // Only cache the CSS size when the browser will notify us about layout changes. The
    // device pixel ratio is read every time: it costs no layout, and a change of it alone
    // reaches neither the ResizeObserver nor, under DevTools emulation, the resolution query.
    auto *state = state_for_selector(selector);
    const double scale = std::max(1.0, headless() ? (state ? state->injected_scale : 1.0)
                                                  : emscripten_get_device_pixel_ratio());
    if (state && state->measured_size.width > 0 &&
        state->measured_size.scale == static_cast<float>(scale)) {
        *out_size = state->measured_size;
        return true;
    }
    double width = 0.0;
    double height = 0.0;
    // An OffscreenCanvas has no CSS box: its size is the one the page injected.
    if (headless() || emscripten_get_element_css_size(selector, &width, &height) != EMSCRIPTEN_RESULT_SUCCESS ||
        width < 1.0 || height < 1.0) {
        width = state ? state->requested_width : 300;
        height = state ? state->requested_height : 150;
    }
    out_size->width = std::max(1, static_cast<int32_t>(std::lround(width)));
    out_size->height = std::max(1, static_cast<int32_t>(std::lround(height)));
    out_size->framebuffer_width = std::max(1, static_cast<int32_t>(std::lround(width * scale)));
    out_size->framebuffer_height = std::max(1, static_cast<int32_t>(std::lround(height * scale)));
    out_size->scale = static_cast<float>(scale);
    if (state && state->observes_size)
        state->measured_size = *out_size;
    return true;
}

bool set_canvas_size(const char *selector, int32_t width, int32_t height) noexcept {
    if (!selector || !*selector)
        return false;
    if (width <= 0 || height <= 0)
        return false;
    // The page lays a worker host out; what the program asks for does not move it.
    if (headless())
        return true;
    if (auto *state = state_for_selector(selector)) {
        state->measured_size = {};
        state->requested_width = width;
        state->requested_height = height;
    }
    nk_web_set_canvas_css_size(selector, width, height);
    CanvasSize size{};
    if (!canvas_size(selector, &size))
        return false;
    return set_canvas_framebuffer_size(selector, size);
}

void set_canvas_size_limits(const char *selector, int32_t min_width, int32_t min_height,
                            int32_t max_width, int32_t max_height) noexcept {
    if (headless())
        return;
    if (auto *state = state_for_selector(selector))
        state->measured_size = {};
    nk_web_set_canvas_size_limits(selector, min_width, min_height, max_width, max_height);
}

void set_canvas_aspect_ratio(const char *selector, int32_t numerator,
                             int32_t denominator) noexcept {
    if (headless())
        return;
    if (auto *state = state_for_selector(selector))
        state->measured_size = {};
    nk_web_set_canvas_aspect_ratio(selector, numerator, denominator);
}

void set_canvas_resizable(const char *selector, bool enabled) noexcept {
    if (headless())
        return;
    if (auto *state = state_for_selector(selector))
        state->measured_size = {};
    nk_web_set_canvas_resizable(selector, enabled ? 1 : 0);
}

void set_canvas_opacity(const char *selector, float opacity) noexcept {
    if (headless())
        return;
    nk_web_set_canvas_opacity(selector, opacity);
}

void set_canvas_mouse_passthrough(const char *selector, bool enabled) noexcept {
    if (headless())
        return;
    nk_web_set_canvas_mouse_passthrough(selector, enabled ? 1 : 0);
}

bool set_canvas_framebuffer_size(const char *selector, const CanvasSize &size) noexcept {
    return emscripten_set_canvas_element_size(selector, size.framebuffer_width,
                                              size.framebuffer_height) == EMSCRIPTEN_RESULT_SUCCESS;
}

bool set_canvas_visible(const char *selector, bool visible) noexcept {
    if (headless())
        return true;
    nk_web_set_canvas_visible(selector, visible ? 1 : 0);
    return true;
}

bool set_title(const char *title) noexcept {
    if (headless())
        return true;
    if (!title)
        return false;
    nk_web_set_document_title(title);
    return true;
}

bool set_cursor(const char *selector, const char *cursor) noexcept {
    if (!selector || !cursor)
        return false;
    if (headless())
        return tell_page("nkOnCursor", cursor);
    nk_web_set_canvas_cursor(selector, cursor);
    return true;
}

bool create_webgl_context(const char *selector, const WebGLContextOptions &options,
                          EMSCRIPTEN_WEBGL_CONTEXT_HANDLE *out_context) noexcept {
    if (!out_context)
        return false;
    EmscriptenWebGLContextAttributes attributes{};
    emscripten_webgl_init_context_attributes(&attributes);
    attributes.alpha = options.alpha;
    attributes.depth = options.depth;
    attributes.stencil = options.stencil;
    attributes.antialias = false;
    attributes.enableExtensionsByDefault = true;
    attributes.majorVersion = 2;
    attributes.minorVersion = 0;
    const auto context = emscripten_webgl_create_context(selector, &attributes);
    if (context <= 0)
        return false;
    if (emscripten_webgl_make_context_current(context) != EMSCRIPTEN_RESULT_SUCCESS) {
        emscripten_webgl_destroy_context(context);
        return false;
    }
    *out_context = context;
    return true;
}

void destroy_webgl_context(EMSCRIPTEN_WEBGL_CONTEXT_HANDLE context) noexcept {
    if (context > 0)
        emscripten_webgl_destroy_context(context);
}

bool make_context_current(EMSCRIPTEN_WEBGL_CONTEXT_HANDLE context) noexcept {
    return context > 0 &&
           emscripten_webgl_make_context_current(context) == EMSCRIPTEN_RESULT_SUCCESS;
}

bool request_fullscreen(const char *selector) noexcept {
    if (headless())
        return false;
    return emscripten_request_fullscreen(selector, EM_TRUE) == EMSCRIPTEN_RESULT_SUCCESS;
}

bool exit_fullscreen() noexcept {
    if (headless())
        return false;
    return emscripten_exit_fullscreen() == EMSCRIPTEN_RESULT_SUCCESS;
}

bool request_pointer_lock(const char *selector) noexcept {
    if (headless())
        return false;
    return emscripten_request_pointerlock(selector, EM_TRUE) == EMSCRIPTEN_RESULT_SUCCESS;
}

bool exit_pointer_lock() noexcept {
    if (headless())
        return false;
    return emscripten_exit_pointerlock() == EMSCRIPTEN_RESULT_SUCCESS;
}

bool set_pointer_capture(const char *selector, bool captured) noexcept {
    if (headless())
        return false;
    return nk_web_set_pointer_capture(selector, captured ? 1 : 0) != 0;
}

bool keep_awake_supported() noexcept {
    return nk_web_keep_awake_supported() != 0;
}

bool keep_awake_apply(bool enabled) noexcept {
    if (headless())
        return false;
    return nk_web_keep_awake_apply(enabled ? 1 : 0) != 0;
}

bool start_frame_loop(FrameCallback callback, void *user_data) noexcept {
    if (!callback)
        return false;
    for (const auto &registration : frame_registrations) {
        if (registration.callback == callback && registration.user_data == user_data)
            return true;
    }
    frame_registrations.push_back({callback, user_data});
    if (frame_loop_active)
        return true;
    frame_loop_active = true;
    emscripten_request_animation_frame_loop(frame_callback_adapter, nullptr);
    return true;
}

void stop_frame_loop(FrameCallback callback, void *user_data) noexcept {
    frame_registrations.erase(std::remove_if(frame_registrations.begin(), frame_registrations.end(),
                                             [&](const FrameRegistration &registration) {
                                                 return registration.callback == callback &&
                                                        registration.user_data == user_data;
                                             }),
                              frame_registrations.end());
    if (frame_registrations.empty())
        frame_loop_active = false;
}

void stop_frame_loop() noexcept {
    frame_registrations.clear();
    frame_loop_active = false;
}

} // namespace nk::web
