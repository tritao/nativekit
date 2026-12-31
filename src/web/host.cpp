#include "web/host.h"

#include "core/clipboard_image.hpp"
#include "core/event_queue.hpp"
#include "core/runtime.hpp"
#include "core/resource_events.hpp"
#include "nativekit_web_config.h"
#include "nativekit_system.h"

#include <emscripten/emscripten.h>
#include <emscripten/html5.h>
#include <emscripten/html5_webgl.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>
#include <memory>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#ifndef NK_WEB_CANVAS_SELECTOR
#define NK_WEB_CANVAS_SELECTOR "#canvas"
#endif

namespace nk::web_host_hooks {
void (*remove_drop_handlers)(const char *) noexcept = nullptr;
void (*remove_device_orientation)() noexcept = nullptr;
} // namespace nk::web_host_hooks

// clang-format off
EM_JS(int, nk_web_in_worker, (), { return typeof document === "undefined" ? 1 : 0; });
// Emscripten finds a canvas by selector in the document; without one, by this table.
EM_JS(int, nk_web_adopt_worker_canvas, (const char *selector), {
    const canvas = Module["canvas"];
    if (!canvas)
        return 0;
    specialHTMLTargets[UTF8ToString(selector)] = canvas;
    return 1;
});
EM_JS_DEPS(nativekit_web_worker, "$specialHTMLTargets");
// clang-format on

namespace {

struct HostState {
    std::string selector;
    uint32_t route = 0;
    nk::web::HostCallbacks callbacks{};
    void *user_data = nullptr;
    bool installed = false;
    bool observes_size = false;
    nk::web::CanvasSize measured_size{};
    int32_t requested_width = 300;
    int32_t requested_height = 150;
    // Worker hosts only: what the page last told us, and whether a text field wants committed text.
    double injected_scale = 1.0;
    bool text_input_active = false;
};

std::unordered_map<uint32_t, std::unique_ptr<HostState>> host_states;
std::unordered_map<std::string, HostState *> host_states_by_selector;
struct FrameRegistration {
    nk::web::FrameCallback callback = nullptr;
    void *user_data = nullptr;
};
std::vector<FrameRegistration> frame_registrations;
bool frame_loop_active = false;
bool device_orientation_callback_installed = false;
bool orientation_callback_installed = false;
bool resize_callback_installed = false;
bool focus_callback_installed = false;

constexpr int k_appearance_supported = 1;
constexpr int k_appearance_dark = 1 << 1;
constexpr int k_appearance_high_contrast = 1 << 2;

// A host in a Web Worker draws to an OffscreenCanvas with no DOM around it: the page that owns the worker shows the
// pixels and sends the input, through Module.nkInput (nk_web_install_worker_input).
bool headless() noexcept {
    static const bool value = nk_web_in_worker() != 0;
    return value;
}

HostState *state_from_user_data(void *user_data) {
    return static_cast<HostState *>(user_data);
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

uint32_t modifiers(const EmscriptenKeyboardEvent &event) {
    uint32_t result = 0;
    if (event.shiftKey)
        result |= 1u << 0;
    if (event.ctrlKey)
        result |= 1u << 1;
    if (event.altKey)
        result |= 1u << 2;
    if (event.metaKey)
        result |= 1u << 3;
    return result;
}

uint32_t modifiers(const EmscriptenMouseEvent &event) {
    uint32_t result = 0;
    if (event.shiftKey)
        result |= 1u << 0;
    if (event.ctrlKey)
        result |= 1u << 1;
    if (event.altKey)
        result |= 1u << 2;
    if (event.metaKey)
        result |= 1u << 3;
    return result;
}

uint32_t modifiers(const EmscriptenTouchEvent &event) {
    uint32_t result = 0;
    if (event.shiftKey)
        result |= 1u << 0;
    if (event.ctrlKey)
        result |= 1u << 1;
    if (event.altKey)
        result |= 1u << 2;
    if (event.metaKey)
        result |= 1u << 3;
    return result;
}

EM_BOOL resize_callback(int, const EmscriptenUiEvent *, void *user_data) {
    auto *state = state_from_user_data(user_data);
    if (state) {
        nk::web::CanvasSize size{};
        state->measured_size = {};
        if (nk::web::canvas_size(state->selector.c_str(), &size) && state->callbacks.resize)
            state->callbacks.resize(size, state->user_data);
        return EM_TRUE;
    }
    for (const auto &[route, candidate] : host_states) {
        (void)route;
        nk::web::CanvasSize size{};
        candidate->measured_size = {};
        if (nk::web::canvas_size(candidate->selector.c_str(), &size) && candidate->callbacks.resize)
            candidate->callbacks.resize(size, candidate->user_data);
    }
    return EM_TRUE;
}

EM_BOOL key_callback(int event_type, const EmscriptenKeyboardEvent *event, void *user_data) {
    auto *state = state_from_user_data(user_data);
    if (!state || !event || !state->callbacks.key)
        return EM_FALSE;
    nk::web::KeyEvent key{};
    key.type = event_type == EMSCRIPTEN_EVENT_KEYPRESS ? nk::web::KeyEventType::character
               : event_type == EMSCRIPTEN_EVENT_KEYUP  ? nk::web::KeyEventType::up
                                                       : nk::web::KeyEventType::down;
    key.key_code = event->keyCode;
    key.location = event->location;
    key.char_code = event->charCode;
    key.modifiers = modifiers(*event);
    key.repeat = event->repeat != 0;
    state->callbacks.key(key, state->user_data);
    // Printable keys on the canvas still need a keypress while a queued click
    // or Tab is handing focus to the platform editor.
    if (event_type == EMSCRIPTEN_EVENT_KEYDOWN && !event->ctrlKey && !event->metaKey &&
        event->key[0] &&
        (event->key[1] == '\0' || (static_cast<unsigned char>(event->key[0]) & 0x80)))
        return EM_FALSE;
    return EM_TRUE;
}

EM_BOOL mouse_callback(int event_type, const EmscriptenMouseEvent *event, void *user_data) {
    auto *state = state_from_user_data(user_data);
    if (!state || !event || !state->callbacks.pointer)
        return EM_FALSE;
    nk::web::PointerEvent pointer{};
    pointer.type = event_type == EMSCRIPTEN_EVENT_MOUSEDOWN    ? nk::web::PointerEventType::down
                   : event_type == EMSCRIPTEN_EVENT_MOUSEUP    ? nk::web::PointerEventType::up
                   : event_type == EMSCRIPTEN_EVENT_MOUSEENTER ? nk::web::PointerEventType::enter
                   : event_type == EMSCRIPTEN_EVENT_MOUSELEAVE ? nk::web::PointerEventType::leave
                                                               : nk::web::PointerEventType::move;
    pointer.button = event->button;
    pointer.buttons = event->buttons;
    pointer.modifiers = modifiers(*event);
    pointer.x = event->targetX;
    pointer.y = event->targetY;
    state->callbacks.pointer(pointer, state->user_data);
    // Let the browser focus the canvas on press, before the queued pointer
    // event has been routed to a widget.
    return event_type != EMSCRIPTEN_EVENT_MOUSEDOWN;
}

extern "C" EMSCRIPTEN_KEEPALIVE void
nk_web_dispatch_pointer_touch(uint32_t route, uint32_t pointer_id, int action, int tool,
                              uint32_t mods, double x, double y, float pressure, float tilt_x,
                              float tilt_y) {
    auto found = host_states.find(route);
    if (found == host_states.end())
        return;
    auto *state = found->second.get();
    if (!state || !state->callbacks.touch)
        return;
    nk::web::TouchEvent touch{};
    touch.type = action == 0   ? nk::web::TouchEventType::begin
                 : action == 2 ? nk::web::TouchEventType::end
                 : action == 3 ? nk::web::TouchEventType::cancel
                               : nk::web::TouchEventType::move;
    touch.identifier = pointer_id;
    touch.tool = static_cast<nk_touch_tool>(tool);
    touch.x = x;
    touch.y = y;
    touch.pressure = pressure;
    touch.tilt_x = tilt_x;
    touch.tilt_y = tilt_y;
    touch.modifiers = mods;
    state->callbacks.touch(touch, state->user_data);
}

// clang-format off
EM_JS(int, nk_web_install_pointer_touch_handlers,
      (const char *selector_ptr, uint32_t route, int finger, int stylus,
       int shift, int control, int alt, int meta), {
    if (typeof PointerEvent === 'undefined') return 0;
    const selector = UTF8ToString(selector_ptr);
    const canvas = document.querySelector(selector);
    if (!canvas) return 0;
    if (canvas._nkRemovePointerTouch) canvas._nkRemovePointerTouch();
    const listeners = new AbortController();
    const prevTouchAction = canvas.style.touchAction;
    canvas.style.touchAction = 'none';
    canvas._nkRemovePointerTouch = () => {
        listeners.abort();
        canvas.style.touchAction = prevTouchAction;
        delete canvas._nkRemovePointerTouch;
    };
    const options = { capture: true, passive: false, signal: listeners.signal };
    for (const type of ['touchstart', 'touchmove', 'touchend', 'touchcancel']) {
        canvas.ownerDocument.addEventListener(type, event => {
            if (event.target !== canvas) return;
            event.preventDefault();
            event.stopImmediatePropagation();
        }, options);
    }
    for (const [type, action] of [['pointerdown', 0], ['pointermove', 1],
                                  ['pointerup', 2], ['pointercancel', 3]]) {
        canvas.addEventListener(type, event => {
            if (event.pointerType !== 'touch' && event.pointerType !== 'pen') return;
            if (action === 0) {
                event.preventDefault();
                canvas.focus({ preventScroll: true });
                try { canvas.setPointerCapture(event.pointerId); } catch (_) {}
            }
            const rect = canvas.getBoundingClientRect();
            const mods = (event.shiftKey ? shift : 0) | (event.ctrlKey ? control : 0)
                | (event.altKey ? alt : 0) | (event.metaKey ? meta : 0);
            _nk_web_dispatch_pointer_touch(route, event.pointerId, action,
                event.pointerType === 'pen' ? stylus : finger, mods,
                event.clientX - rect.left, event.clientY - rect.top,
                event.pressure, event.tiltX, event.tiltY);
        }, options);
    }
    return 1;
});

EM_JS(void, nk_web_remove_pointer_touch_handlers, (const char *selector_ptr), {
    const selector = UTF8ToString(selector_ptr);
    const canvas = document.querySelector(selector);
    if (canvas && canvas._nkRemovePointerTouch) canvas._nkRemovePointerTouch();
});
// clang-format on

EM_BOOL touch_callback(int event_type, const EmscriptenTouchEvent *event, void *user_data) {
    auto *state = state_from_user_data(user_data);
    if (!state || !event || !state->callbacks.touch)
        return EM_FALSE;
    const auto type = event_type == EMSCRIPTEN_EVENT_TOUCHSTART    ? nk::web::TouchEventType::begin
                      : event_type == EMSCRIPTEN_EVENT_TOUCHEND    ? nk::web::TouchEventType::end
                      : event_type == EMSCRIPTEN_EVENT_TOUCHCANCEL ? nk::web::TouchEventType::cancel
                                                                   : nk::web::TouchEventType::move;
    for (int index = 0; index < event->numTouches; ++index) {
        const auto &point = event->touches[index];
        if (!point.isChanged || !point.onTarget)
            continue;
        nk::web::TouchEvent touch{};
        touch.type = type;
        touch.identifier = static_cast<uint32_t>(point.identifier);
        touch.x = point.targetX;
        touch.y = point.targetY;
        touch.modifiers = modifiers(*event);
        state->callbacks.touch(touch, state->user_data);
    }
    return EM_TRUE;
}

EM_BOOL focus_callback(int event_type, const EmscriptenFocusEvent *, void *) {
    for (const auto &[route, state] : host_states) {
        (void)route;
        if (state->callbacks.focus)
            state->callbacks.focus(event_type == EMSCRIPTEN_EVENT_FOCUS, state->user_data);
    }
    return EM_TRUE;
}

EM_BOOL context_callback(int event_type, const void *, void *user_data) {
    auto *state = state_from_user_data(user_data);
    if (state && state->callbacks.context)
        state->callbacks.context(event_type == EMSCRIPTEN_EVENT_WEBGLCONTEXTRESTORED,
                                 state->user_data);
    return EM_TRUE;
}

bool pointer_lock_callback(int, const EmscriptenPointerlockChangeEvent *event, void *user_data) {
    auto *state = state_from_user_data(user_data);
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

// The JavaScript below calls back into the EMSCRIPTEN_KEEPALIVE functions at the end of this
// file through ccall. Declaring it as a dependency links it into every host without asking
// applications to export it, which would override the runtime methods they export themselves.
EM_JS_DEPS(nativekit_web_host, "$ccall");

// Preserve JavaScript operators in the embedded EM_JS bodies.
// clang-format off
EM_JS(void, nk_web_set_canvas_css_size, (const char *selector, int width, int height), {
    const canvas = document.querySelector(UTF8ToString(selector));
    if (canvas && canvas.dataset.nativekitSizing === "native") {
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
        canvas.dataset.nativekitOwned = owned ? "1" : "0";
        (document.body || document.documentElement).appendChild(canvas);
    }
    if (!canvas || canvas.tagName !== "CANVAS")
        return 0;
    // Existing canvases belong to the embedding page's CSS layout. Hosts can
    // explicitly opt into NativeKit sizing with data-nativekit-sizing="native".
    if (!canvas.dataset.nativekitSizing)
        canvas.dataset.nativekitSizing = created ? "native" : "css";
    if (canvas.dataset.nativekitSizing === "native") {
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
    if (canvas && canvas.dataset.nativekitOwned === "1")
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

EM_JS(void, nk_web_install_drop_handlers, (const char *selector, int route), {
    const canvas = document.querySelector(UTF8ToString(selector));
    if (!canvas)
        return;
    if (canvas._nkDropHandlers)
        return;
    const dragover = event => event.preventDefault();
    const drop = event => {
        event.preventDefault();
        const transfer = event.dataTransfer;
        if (!transfer)
            return;
        const uris = [];
        if (transfer.files && transfer.files.length) {
            canvas._nkDropUrls = canvas._nkDropUrls || [];
            for (const file of transfer.files) {
                const uri = URL.createObjectURL(file);
                canvas._nkDropUrls.push(uri);
                uris.push(uri);
            }
        } else {
            const listed = transfer.getData("text/uri-list");
            if (listed)
                for (const uri of listed.split(String.fromCharCode(10)))
                    if (uri && !uri.startsWith("#"))
                        uris.push(uri);
        }
        const text = transfer.getData("text/plain") || "";
        ccall("nk_web_host_resource_drop", null,
              ["number", "number", "number", "string", "string"],
              [route, event.offsetX || 0, event.offsetY || 0,
               uris.join(String.fromCharCode(13, 10)), text]);
    };
    canvas.addEventListener("dragover", dragover);
    canvas.addEventListener("drop", drop);
    canvas._nkDropHandlers = {dragover, drop};
});

EM_JS(void, nk_web_remove_drop_handlers, (const char *selector), {
    const canvas = document.querySelector(UTF8ToString(selector));
    const handles = Module._nkNativeKitResourceHandles || {};
    if (!canvas) {
        Module._nkNativeKitResourceHandles = {};
        return;
    }
    for (const uri of canvas._nkDropUrls || [])
        URL.revokeObjectURL(uri);
    delete canvas._nkDropUrls;
    for (const uri of canvas._nkResourceUrls || [])
        URL.revokeObjectURL(uri);
    delete canvas._nkResourceUrls;
    for (const uri of canvas._nkResourceHandleUris || [])
        delete handles[uri];
    delete canvas._nkResourceHandleUris;
    if (canvas._nkDropHandlers) {
        canvas.removeEventListener("dragover", canvas._nkDropHandlers.dragover);
        canvas.removeEventListener("drop", canvas._nkDropHandlers.drop);
        delete canvas._nkDropHandlers;
    }
});

EM_JS(void, nk_web_configure_text_input,
      (const char *selector, int route, int active, int flags, int input_type, int action,
       const char *text, int text_start, int document_length, int selection_start,
       int selection_end, int composition_start, int composition_end, float cursor_x,
       float cursor_y, float cursor_width, float cursor_height), {
          const canvas = document.querySelector(UTF8ToString(selector));
          if (!canvas)
              return;

          const id = "__nativekit_text_input";
          const multiline = !!(flags & 1);
          let input = document.getElementById(id);
          const expectedTag = multiline ? "TEXTAREA" : "INPUT";
          if (input && input.tagName !== expectedTag) {
              input.remove();
              input = null;
          }
          if (!input) {
              input = document.createElement(multiline ? "textarea" : "input");
              input.id = id;
              input.setAttribute("aria-hidden", "true");
              input.tabIndex = -1;
              input.style.position = "fixed";
              input.style.zIndex = "-1";
              input.style.opacity = "0";
              input.style.pointerEvents = "none";
              input.style.border = "0";
              input.style.padding = "0";
              input.style.margin = "0";
              input.style.width = "1px";
              input.style.height = "1px";
              input.style.outline = "none";
              input._nkComposing = false;
              input._nkIgnoreInput = false;
              const emit = (type, value, start, end) => {
                  if (!input._nkActive)
                      return;
                  ccall("nk_web_host_text_input_event", null,
                        ["number", "number", "string", "number", "number"],
                        [input._nkRoute || 0, type, value || "", start || 0, end || 0]);
              };
              input.addEventListener("compositionstart", () => {
                  input._nkComposing = true;
              });
              input.addEventListener("compositionupdate", event => {
                  input._nkComposing = true;
                  emit(0, event.data || "", 0, 0);
              });
              input.addEventListener("compositionend", event => {
                  input._nkComposing = false;
                  input._nkIgnoreInput = true;
                  if (event.data)
                      emit(1, event.data, 0, 0);
                  else
                      emit(4, "", 0, 0);
              });
              input.addEventListener("paste", event => {
                  const value = event.clipboardData?.getData("text/plain");
                  if (!input._nkActive || value == null)
                      return;
                  event.preventDefault();
                  input._nkIgnoreInput = false;
                  if (value)
                      emit(6, value, 0, 0);
              });
              input.addEventListener("input", event => {
                  if (input._nkIgnoreInput) {
                      input._nkIgnoreInput = false;
                      return;
                  }
                  if (input._nkComposing)
                      return;
                  if (event.inputType === "deleteContentBackward")
                      emit(2, "", 0, 0);
                  else if (event.inputType === "deleteContentForward")
                      emit(3, "", 0, 0);
                  else if (event.inputType === "insertLineBreak")
                      emit(1, "\n", 0, 0);
                  else if (event.data !== null)
                      emit(1, event.data, 0, 0);
              });
              const codePointToUtf16 = (value, position) => {
                  let index = 0;
                  let count = 0;
                  for (const character of value) {
                      if (count >= position)
                          break;
                      index += character.length;
                      count++;
                  }
                  return index;
              };
              input.addEventListener("select", () => {
                  if (document.activeElement !== input ||
                      (input.selectionStart === input._nkSelectionStart &&
                       input.selectionEnd === input._nkSelectionEnd))
                      return;
                  const value = input.value;
                  const start = Array.from(value.slice(0, input.selectionStart)).length;
                  const end = Array.from(value.slice(0, input.selectionEnd)).length;
                  emit(5, "", start, end);
              });
              // The input is a sibling of the canvas, so canvas keyboard
              // callbacks cannot see its shortcuts. Text still goes through
              // input/composition events; forwarding keypress would insert it twice.
              const emitKey = (event, down) => {
                  const modifiers = (event.shiftKey ? 1 : 0) | (event.ctrlKey ? 2 : 0) |
                                    (event.altKey ? 4 : 0) | (event.metaKey ? 8 : 0);
                  ccall("nk_web_host_text_input_key", null,
                        ["number", "number", "number", "number", "number", "number"],
                        [input._nkRoute || 0, event.keyCode, event.location, modifiers,
                         event.repeat ? 1 : 0, down ? 1 : 0]);
              };
              input.addEventListener("keydown", event => {
                  if (!input._nkActive || event.isComposing || event.keyCode === 229)
                      return;
                  input._nkIgnoreInput = false;
                  const shortcut = event.ctrlKey || event.metaKey;
                  // Let the browser deliver clipboard data in the trusted paste event.
                  if (shortcut && !event.altKey && event.key.toLowerCase() === "v")
                      return;
                  emitKey(event, true);
                  const contextMenu = event.key === "ContextMenu" ||
                                      (event.key === "F10" && event.shiftKey);
                  const editing = ["Backspace", "Delete", "Enter", "Tab", "Escape", "ArrowLeft",
                                   "ArrowRight", "ArrowUp", "ArrowDown", "Home", "End",
                                   "PageUp", "PageDown"].includes(event.key);
                  // Function keys run application commands, not the browser's (F5 would reload the page).
                  const functionKey = /^F[0-9]{1,2}$/.test(event.key);
                  if (shortcut || editing || contextMenu || functionKey)
                      event.preventDefault();
              });
              input.addEventListener("keyup", event => {
                  if (event.isComposing || event.keyCode === 229)
                      return;
                  emitKey(event, false);
              });
              input._nkCodePointToUtf16 = codePointToUtf16;
              canvas.parentElement.appendChild(input);
          }

          input._nkRoute = route;
          input._nkActive = !!active;
          input._nkTextStart = text_start;
          input._nkDocumentLength = document_length;
          input._nkCompositionStart = composition_start;
          input._nkCompositionEnd = composition_end;
          input.type = input_type === 5 ? "password"
                     : input_type === 1 ? "email"
                     : input_type === 2 ? "url"
                     : input_type === 3 ? "number"
                     : input_type === 4 ? "tel" : "text";
          input.autocomplete = "off";
          input.autocorrect = (flags & 2) ? "on" : "off";
          input.autocapitalize = (flags & 4) ? "sentences" : "off";
          input.enterKeyHint = ["enter", "done", "go", "next", "search", "send", "enter"][action] || "enter";
          input.inputMode = input_type === 3 ? "decimal"
                         : input_type === 4 ? "tel"
                         : input_type === 1 ? "email"
                         : input_type === 2 ? "url" : "text";
          const value = UTF8ToString(text);
          if (input.value !== value)
              input.value = value;
          input.style.left = Math.max(0, cursor_x) + "px";
          input.style.top = Math.max(0, cursor_y) + "px";
          input.style.width = Math.max(1, cursor_width) + "px";
          input.style.height = Math.max(1, cursor_height) + "px";
          const toUtf16 = input._nkCodePointToUtf16;
          const relativeStart = Math.max(0, selection_start - text_start);
          const relativeEnd = Math.max(relativeStart, selection_end - text_start);
          input._nkSelectionStart = toUtf16(input.value, relativeStart);
          input._nkSelectionEnd = toUtf16(input.value, relativeEnd);
          if (input.selectionStart !== input._nkSelectionStart ||
              input.selectionEnd !== input._nkSelectionEnd)
              input.setSelectionRange(input._nkSelectionStart, input._nkSelectionEnd);
          if (active) {
              if (document.activeElement !== input)
                  input.focus({preventScroll: true});
          } else {
              if (document.activeElement === input)
                  canvas.focus({preventScroll: true});
              input.setAttribute("aria-hidden", "true");
              input.removeAttribute("aria-label");
          }
      });

// The private wasm32 views below use 32-bit word offsets. Keep the layout
// checks next to the reader. No Wasm buffer views survive this call.
using nk::web::AccessibilityFields;
static_assert(sizeof(nk::web::AccessibilityNodeView) == 7 * 4);
static_assert(sizeof(nk::web::AccessibilityOrder) == 3 * 4);
static_assert(sizeof(nk::web::WebAccessibilityActionSpec) == 3 * 4);
static_assert(sizeof(nk::web::WebAccessibilityTextRange) == 6 * 4);
static_assert(offsetof(AccessibilityFields, states) == 4 * 4);
static_assert(offsetof(AccessibilityFields, x) == 7 * 4);
static_assert(offsetof(AccessibilityFields, numeric_value) == 12 * 4);
static_assert(offsetof(AccessibilityFields, text_start) == 18 * 4);
static_assert(offsetof(AccessibilityFields, set_size) == 22 * 4);
static_assert(offsetof(AccessibilityFields, hierarchy_level) == 30 * 4);
static_assert(offsetof(AccessibilityFields, clip_x) == 32 * 4);

EM_JS(void, nk_web_set_accessibility_tree,
      (const char *selector, int route, double surface, int width, int height, int visible, double focus,
       int reset, const void *views, unsigned nodeCount, const void *orders, unsigned orderCount,
       const void *removed, unsigned removedCount, const void *specs, unsigned specCount), {
          const canvas = document.querySelector(UTF8ToString(selector));
          if (!canvas)
              return;

          const id = "__nativekit_accessibility_" + String(surface);
          const u = HEAPU32, f = HEAPF32;
          const ids = (ptr, count) => u.slice(ptr >>> 2, (ptr >>> 2) + count);
          const optional = value => value === 0xffffffff ? null : value;
          const tree = {reset, nodes: [], removed: ids(removed, removedCount), order: []};
          if (reset) {
              tree.actions = {};
              tree.bits = {};
              for (let i = 0, p = specs >>> 2; i < specCount; ++i, p += 3) {
                  const name = UTF8ToString(u[p + 2]);
                  tree.actions[name] = u[p];
                  tree.bits[name] = u[p + 1];
              }
          }
          for (let i = 0, p = orders >>> 2; i < orderCount; ++i, p += 3)
              tree.order.push([u[p], ids(u[p + 1], u[p + 2])]);
          for (let i = 0, v = views >>> 2; i < nodeCount; ++i, v += 7) {
              const p = u[v] >>> 2;
              const states = u[p + 4], actions = u[p + 5], flags = u[p + 6];
              const node = {
                  id: u[p], parent: u[p + 1], index: u[p + 2], role: UTF8ToString(u[v + 1]),
                  label: UTF8ToString(u[v + 2]), value: UTF8ToString(u[v + 3]),
                  orientation: u[v + 4] ? UTF8ToString(u[v + 4]) : null,
                  actions,
                  focusable: !!(states & 1), focused: u[p] === focus || !!(states & 2),
                  selected: !!(states & 4), checked: !!(states & 8), disabled: !!(states & 16),
                  readOnly: !!(states & 32), multiline: !!(states & 64), password: !!(states & 128),
                  expanded: !!(states & 256), modal: !!(states & 512), required: !!(states & 1024),
                  invalid: !!(states & 2048), busy: !!(states & 4096), hasPopup: !!(states & 8192),
                  relative: !!(flags & 1), clipsX: !!(flags & 2), clipsY: !!(flags & 4),
                  x: f[p + 7], y: f[p + 8], width: f[p + 9], height: f[p + 10],
                  setSize: u[p + 22], positionInSet: u[p + 23],
                  rowCount: u[p + 24], columnCount: u[p + 25],
                  rowIndex: optional(u[p + 26]), columnIndex: optional(u[p + 27]),
                  rowSpan: u[p + 28], columnSpan: u[p + 29], hierarchyLevel: u[p + 30],
                  clipX: f[p + 32], clipY: f[p + 33], clipWidth: f[p + 34], clipHeight: f[p + 35]
              };
              if (node.role === "slider" || node.role === "progress_bar") {
                  const d = (p >>> 1) + 6;
                  node.numericValue = HEAPF64[d];
                  node.numericMinimum = HEAPF64[d + 1];
                  node.numericMaximum = HEAPF64[d + 2];
              }
              if (node.role === "text_field") {
                  node.textStart = u[p + 18];
                  node.documentLength = u[p + 19];
                  node.selectionStart = optional(u[p + 20]);
                  node.selectionEnd = optional(u[p + 21]);
              }
              if (u[v + 6]) {
                  node.textRanges = [];
                  for (let j = 0, r = u[v + 5] >>> 2; j < u[v + 6]; ++j, r += 6)
                      node.textRanges.push({start: u[r], end: u[r + 1], x: f[r + 2], y: f[r + 3],
                                            width: f[r + 4], height: f[r + 5]});
              }
              tree.nodes.push(node);
          }
          // A patch: the nodes new or changed, the ids removed, and the children of each parent whose children
          // changed, in order; `reset` starts from no nodes. The container keeps every node and element between
          // patches, so an update costs what it changes. An empty tree is cleared through
          // nk_web_clear_accessibility_tree.

          let container = document.getElementById(id);
          if (!container) {
              container = document.createElement("div");
              container.id = id;
              container.setAttribute("role", "group");
              container.setAttribute("aria-label", "NativeKit custom surface");
              container.tabIndex = -1;
              container.style.position = "fixed";
              container.style.zIndex = "2147483646";
              container.style.pointerEvents = "none";
              container.style.opacity = "0";
              container.style.margin = "0";
              container.style.padding = "0";
              container.style.border = "0";
              container.style.outline = "none";
              container.style.contain = "strict";
              container.style.willChange = "opacity";
              document.body.appendChild(container);
          }

          const actionIds = tree.actions || container._nkActionIds || {};
          const roleNames = {
              group: "group",
              button: "button",
              checkbox: "checkbox",
              radio: "radio",
              text_field: "textbox",
              link: "link",
              image: "img",
              heading: "heading",
              list: "list",
              list_item: "listitem",
              slider: "slider",
              scroll_area: "region",
              dialog: "dialog",
              menu: "menu",
              menu_bar: "menubar",
              menu_item: "menuitem",
              tab_list: "tablist",
              tab: "tab",
              tab_panel: "tabpanel",
              switch: "switch",
              progress_bar: "progressbar",
              combo_box: "combobox",
              collection: "group",
              collection_item: "listitem",
              grid: "grid",
              row: "row",
              cell: "gridcell",
              column_header: "columnheader",
              row_header: "rowheader",
              tree: "tree",
              tree_item: "treeitem",
              separator: "separator",
              toolbar: "toolbar",
              status: "status",
              alert: "alert"
          };
          // A geometry patch must not re-announce live text or disturb a field's selection.
          const attribute = (element, name, value) => {
              // The bridge owns these attributes. Compare with the last values it wrote
              // instead of querying the DOM for every absent property of each new row.
              const attrs = element._nkAttributes;
              if (value == null) {
                  if (attrs[name] !== undefined) {
                      element.removeAttribute(name);
                      delete attrs[name];
                  }
              } else {
                  const text = String(value);
                  if (attrs[name] !== text) {
                      element.setAttribute(name, text);
                      attrs[name] = text;
                  }
              }
          };
          const setBoolean = (element, name, value) => attribute(element, name, value ? "true" : null);
          const emit = (node, name, value, start, end, granularity) => {
              const action = container._nkActionIds[name];
              if (action === undefined ||
                  (node.disabled && name !== "focus" && name !== "clear_focus"))
                  return;
              ccall("nk_web_host_accessibility_action", null,
                    ["number", "number", "number", "number", "string", "number", "number", "number"],
                    [route, surface, node.id, action, value || "", start, end, granularity || 0]);
          };
          const codePointOffset = (value, utf16Offset) =>
              Array.from(value.slice(0, utf16Offset)).length;
          const utf16Offset = (value, codepoints) => {
              let offset = 0;
              let count = 0;
              for (const character of value) {
                  if (count >= codepoints)
                      break;
                  offset += character.length;
                  count++;
              }
              return offset;
          };
          const can = (node, name) => !!(node.actions & container._nkActionBits[name]);

          // Delegate handlers once on the container instead of attaching 4 listeners per DOM node.
          if (!container._nkDelegated) {
              container._nkDelegated = true;
              container.addEventListener("focus", event => {
                  const element = event.target;
                  const currentNode = element && element._nkNode;
                  if (currentNode && !element._nkSuppressFocus && can(currentNode, "focus"))
                      emit(currentNode, "focus", "", -1, -1, 0);
              }, true);
              container.addEventListener("click", event => {
                  let element = event.target;
                  while (element && element !== container && !element._nkNode)
                      element = element.parentElement;
                  const currentNode = element && element._nkNode;
                  if (!currentNode)
                      return;
                  event.preventDefault();
                  event.stopPropagation();
                  let action = "activate";
                  if ((currentNode.role === "checkbox" || currentNode.role === "switch") && can(currentNode, "toggle"))
                      action = "toggle";
                  else if ((currentNode.role === "radio" || currentNode.role === "tab" ||
                            currentNode.role === "list_item" || currentNode.role === "collection_item") &&
                           can(currentNode, "select"))
                      action = "select";
                  else if (currentNode.role === "tree_item" && currentNode.expanded && can(currentNode, "collapse"))
                      action = "collapse";
                  else if (currentNode.role === "tree_item" && !currentNode.expanded && can(currentNode, "expand"))
                      action = "expand";
                  if (can(currentNode, action))
                      emit(currentNode, action, "", -1, -1, 0);
              });
              container.addEventListener("contextmenu", event => {
                  for (let element = event.target; element && element !== container; element = element.parentElement) {
                      const currentNode = element._nkNode;
                      if (!currentNode || !can(currentNode, "show_context_menu"))
                          continue;
                      event.preventDefault();
                      event.stopPropagation();
                      emit(currentNode, "show_context_menu", "", -1, -1, 0);
                      return;
                  }
              });
              container.addEventListener("keydown", event => {
                  const tag = event.target && event.target.tagName;
                  if (tag === "BUTTON" || tag === "A" || tag === "INPUT" || tag === "TEXTAREA")
                      return;
                  for (let element = event.target; element && element !== container; element = element.parentElement) {
                      const currentNode = element._nkNode;
                      if (!currentNode)
                          continue;
                      if (event.key === "Enter" || event.key === " ") {
                          event.preventDefault();
                          event.stopPropagation();
                          let action = "activate";
                          if ((currentNode.role === "checkbox" || currentNode.role === "switch") && can(currentNode, "toggle"))
                              action = "toggle";
                          else if (currentNode.role === "tree_item" && !currentNode.expanded && can(currentNode, "expand"))
                              action = "expand";
                          if (can(currentNode, action))
                              emit(currentNode, action, "", -1, -1, 0);
                          return;
                      } else if (event.key === "ArrowUp" || event.key === "ArrowRight") {
                          event.preventDefault();
                          event.stopPropagation();
                          const action = can(currentNode, "increment") ? "increment"
                                        : can(currentNode, "scroll_backward") ? "scroll_backward" : null;
                          if (action)
                              emit(currentNode, action, "", -1, -1, 0);
                          return;
                      } else if (event.key === "ArrowDown" || event.key === "ArrowLeft") {
                          event.preventDefault();
                          event.stopPropagation();
                          const action = can(currentNode, "decrement") ? "decrement"
                                        : can(currentNode, "scroll_forward") ? "scroll_forward" : null;
                          if (action)
                              emit(currentNode, action, "", -1, -1, 0);
                          return;
                      } else if (event.key === "PageDown") {
                          event.preventDefault();
                          event.stopPropagation();
                          if (can(currentNode, "scroll_forward"))
                              emit(currentNode, "scroll_forward", "", -1, -1, 0);
                          return;
                      } else if (event.key === "PageUp") {
                          event.preventDefault();
                          event.stopPropagation();
                          if (can(currentNode, "scroll_backward"))
                              emit(currentNode, "scroll_backward", "", -1, -1, 0);
                          return;
                      }
                  }
              });
          }

          // Cache canvas rect between resize/scroll/reset events to avoid per-frame layout queries.
          const bounds = (tree.reset || !container._nkBounds || container._nkCanvas !== canvas)
                             ? (container._nkBounds = canvas.getBoundingClientRect())
                             : container._nkBounds;
          const resized = container._nkSurfaceWidth !== width || container._nkSurfaceHeight !== height;
          container._nkSurfaceWidth = width;
          container._nkSurfaceHeight = height;
          container._nkActionIds = actionIds;
          container._nkActionBits = tree.bits || container._nkActionBits || {};
          container._nkFocus = focus;
          const elements = container._nkElements || new Map();
          const nodes = container._nkNodes || new Map();
          if (tree.reset) {
              for (const element of elements.values())
                  element.remove();
              elements.clear();
              nodes.clear();
          }
          for (const removed of tree.removed || []) {
              const key = String(removed);
              const element = elements.get(key);
              if (element)
                  element.remove();
              elements.delete(key);
              nodes.delete(key);
          }
          const replaced = [];
          for (const node of tree.nodes) {
              const key = String(node.id);
              const tagName = node.role === "text_field"
                                  ? (node.multiline ? "textarea" : "input")
                            : node.role === "button" ? "button" : "div";
              let element = elements.get(key);
              if (!element || element._nkRole !== node.role ||
                  element.tagName.toLowerCase() !== tagName) {
                  if (element) {
                      element.remove();
                      replaced.push(key);
                  }
                  // Clone only static defaults. A new row needs a fresh DOM identity, with
                  // no focus, live text, event state or ARIA attributes from a previous row.
                  const templates = container._nkTemplates || (container._nkTemplates = new Map());
                  const templateKey = node.role + ":" + tagName;
                  let template = templates.get(templateKey);
                  if (!template) {
                      template = document.createElement(tagName);
                      const role = roleNames[node.role];
                      if (role)
                          template.setAttribute("role", role);
                      template.tabIndex = -1;
                      template.style.cssText = "box-sizing:border-box;pointer-events:none;margin:0;padding:0;" +
                                               "border:0;background:transparent;color:transparent;outline:none;" +
                                               "position:absolute;overflow:visible";
                      templates.set(templateKey, template);
                  }
                  element = template.cloneNode(false);
                  element._nkRole = node.role;
                  element._nkAttributes = Object.create(null);
                  element.dataset.nativekitAccessibilityNode = key;
              }
              const previous = element._nkNode;
              if (!previous || previous.parent !== node.parent)
                  element.dataset.nativekitAccessibilityParent = String(node.parent);
              element._nkNode = node;
              const tabIndex = node.focusable || can(node, "focus") ? 0 : -1;
              if ((previous ? element.tabIndex : -1) !== tabIndex)
                  element.tabIndex = tabIndex;
              attribute(element, "aria-label", node.label || null);
              const value = node.value || "";
              if (node.role === "text_field") {
                  const type = node.password ? "password" : "text";
                  if (element.tagName === "INPUT" && element.type !== type)
                      element.type = type;
                  if (element.value !== value)
                      element.value = value;
                  if (element.readOnly !== !!node.readOnly)
                      element.readOnly = !!node.readOnly;
                  if (node.selectionStart !== null && node.selectionEnd !== null) {
                      const start = Math.max(0, node.selectionStart - node.textStart);
                      const end = Math.max(start, node.selectionEnd - node.textStart);
                      const from = utf16Offset(element.value, start);
                      const to = utf16Offset(element.value, end);
                      if (element.selectionStart !== from || element.selectionEnd !== to)
                          element.setSelectionRange(from, to);
                  }
              } else {
                  // Its own text node, as textContent would also drop the children's elements.
                  if (value && !element._nkText) {
                      element._nkText = document.createTextNode(value);
                      element.insertBefore(element._nkText, element.firstChild);
                  } else if (element._nkText && element._nkText.data !== value) {
                      element._nkText.data = value;
                  }
                  attribute(element, "aria-valuetext", value || null);
              }
              // A role change creates a fresh element, so role-specific attributes cannot leak.
              if (node.role === "slider" || node.role === "progress_bar") {
                  attribute(element, "aria-valuenow", node.numericValue);
                  attribute(element, "aria-valuemin", node.numericMinimum);
                  attribute(element, "aria-valuemax", node.numericMaximum);
              }
              if (node.role === "checkbox" || node.role === "radio" || node.role === "switch")
                  attribute(element, "aria-checked", node.checked ? "true" : "false");
              setBoolean(element, "aria-selected", node.selected);
              setBoolean(element, "aria-disabled", node.disabled);
              setBoolean(element, "aria-readonly", node.readOnly);
              setBoolean(element, "aria-multiline", node.multiline);
              setBoolean(element, "aria-expanded", node.expanded);
              setBoolean(element, "aria-modal", node.modal);
              setBoolean(element, "aria-required", node.required);
              setBoolean(element, "aria-invalid", node.invalid);
              setBoolean(element, "aria-busy", node.busy);
              setBoolean(element, "aria-haspopup", node.hasPopup);
              attribute(element, "aria-orientation", node.orientation || null);
              attribute(element, "aria-level", node.hierarchyLevel || null);
              attribute(element, "aria-posinset", node.positionInSet || null);
              attribute(element, "aria-setsize", node.setSize || null);
              attribute(element, "aria-rowcount", node.rowCount || null);
              attribute(element, "aria-colcount", node.columnCount || null);
              attribute(element, "aria-rowindex", node.rowIndex == null ? null : node.rowIndex + 1);
              attribute(element, "aria-colindex", node.columnIndex == null ? null : node.columnIndex + 1);
              attribute(element, "aria-rowspan", node.rowSpan || null);
              attribute(element, "aria-colspan", node.columnSpan || null);
              if (!previous && (node.role === "status" || node.role === "alert"))
                  element.setAttribute("aria-live", node.role === "status" ? "polite" : "assertive");
              attribute(element, "data-nativekit-accessibility-text-ranges",
                        node.textRanges && node.textRanges.length ? JSON.stringify(node.textRanges) : null);

              if (!element._nkListenersAttached) {
                  if (node.role === "text_field") {
                      element.addEventListener("input", () => {
                          const currentNode = element._nkNode;
                          if (can(currentNode, "set_value"))
                              emit(currentNode, "set_value", element.value, -1, -1, 0);
                      });
                      const emitSelection = () => {
                          if (document.activeElement !== element)
                              return;
                          const currentNode = element._nkNode;
                          const start = currentNode.textStart + codePointOffset(element.value, element.selectionStart);
                          const end = currentNode.textStart + codePointOffset(element.value, element.selectionEnd);
                          if (can(currentNode, "set_selection"))
                              emit(currentNode, "set_selection", "", start, end, 0);
                      };
                      element.addEventListener("select", emitSelection);
                      element.addEventListener("keyup", emitSelection);
                  }
                  element._nkListenersAttached = true;
              }
              elements.set(key, element);
              nodes.set(key, node);
          }
          container._nkElements = elements;
          container._nkNodes = nodes;

          // One subscription per surface. Callbacks always use the current canvas, maps
          // and logical dimensions, including after a reset or a canvas replacement.
          if (!container._nkLayout) {
              container._nkPosition = (placed, rect, restore = false) => {
                  const width = container._nkSurfaceWidth;
                  const height = container._nkSurfaceHeight;
                  const elements = container._nkElements;
                  if (restore || container._nkBoxLeft !== rect.left) {
                      container._nkBoxLeft = rect.left;
                      container.style.left = rect.left + "px";
                  }
                  if (restore || container._nkBoxTop !== rect.top) {
                      container._nkBoxTop = rect.top;
                      container.style.top = rect.top + "px";
                  }
                  if (restore || container._nkBoxWidth !== rect.width) {
                      container._nkBoxWidth = rect.width;
                      container.style.width = rect.width + "px";
                  }
                  if (restore || container._nkBoxHeight !== rect.height) {
                      container._nkBoxHeight = rect.height;
                      container.style.height = rect.height + "px";
                  }
                  const scaleX = width > 0 ? rect.width / width : 1;
                  const scaleY = height > 0 ? rect.height / height : 1;
                  for (const node of placed) {
                      const element = elements.get(String(node.id));
                      if (!element)
                          continue;
                      // Under contain:strict, container is the containing block for fixed children too.
                      const previous = element._nkPlaced;
                      if (previous ? previous.relative !== node.relative : !node.relative)
                          element.style.position = node.relative ? "absolute" : "fixed";
                      // A clip at the node's own edges is its overflow; another rectangle is a clip
                      // path in the element's pixels, unbounded on an axis it does not clip.
                      const own = node.clipX === 0 && node.clipY === 0 &&
                                  node.clipWidth === node.width && node.clipHeight === node.height;
                      const overflowX = node.clipsX && own ? "clip" : "visible";
                      const overflowY = node.clipsY && own ? "clip" : "visible";
                      let clipPath = "";
                      if (!own && (node.clipsX || node.clipsY)) {
                          const far = 1e7;
                          const x0 = node.clipsX ? node.clipX * scaleX : -far;
                          const x1 = node.clipsX ? (node.clipX + node.clipWidth) * scaleX : far;
                          const y0 = node.clipsY ? node.clipY * scaleY : -far;
                          const y1 = node.clipsY ? (node.clipY + node.clipHeight) * scaleY : far;
                          clipPath = "polygon(" + x0 + "px " + y0 + "px, " + x1 + "px " + y0 + "px, " + x1 +
                                     "px " + y1 + "px, " + x0 + "px " + y1 + "px)";
                      }
                      if (restore || element._nkOverflowX !== overflowX) {
                          element._nkOverflowX = overflowX;
                          element.style.overflowX = overflowX;
                      }
                      if (restore || element._nkOverflowY !== overflowY) {
                          element._nkOverflowY = overflowY;
                          element.style.overflowY = overflowY;
                      }
                      if (restore || element._nkClipPath !== clipPath) {
                          element._nkClipPath = clipPath;
                          element.style.clipPath = clipPath;
                      }
                      element._nkPlaced = node;
                      const left = node.x * scaleX;
                      const top = node.y * scaleY;
                      const w = Math.max(0, node.width * scaleX);
                      const h = Math.max(0, node.height * scaleY);
                      // Scroll patches often move a row on just one axis.
                      // Avoid dirtying style for the dimensions that stayed put.
                      if (restore || element._nkLeft !== left) {
                          element._nkLeft = left;
                          element.style.left = left + "px";
                      }
                      if (restore || element._nkTop !== top) {
                          element._nkTop = top;
                          element.style.top = top + "px";
                      }
                      if (restore || element._nkWidth !== w) {
                          element._nkWidth = w;
                          element.style.width = w + "px";
                      }
                      if (restore || element._nkHeight !== h) {
                          element._nkHeight = h;
                          element.style.height = h + "px";
                      }
                  }
              };
              // Full layout events also repair inline bounds changed outside the patch path.
              const layout = () => {
                  container._nkBounds = container._nkCanvas.getBoundingClientRect();
                  container._nkPosition(container._nkNodes.values(), container._nkBounds, true);
              };
              container._nkLayout = layout;
              window.addEventListener("resize", layout);
              window.addEventListener("scroll", layout, true);
              if (typeof ResizeObserver !== "undefined")
                  container._nkResizeObserver = new ResizeObserver(layout);
          }
          const changedCanvas = container._nkCanvas !== canvas;
          if (changedCanvas) {
              container._nkCanvas = canvas;
              if (container._nkResizeObserver) {
                  container._nkResizeObserver.disconnect();
                  container._nkResizeObserver.observe(canvas);
              }
          }
          const nextDisplay = visible ? "" : "none";
          if (container._nkDisplay !== nextDisplay) {
              container._nkDisplay = nextDisplay;
              container.style.display = nextDisplay;
          }
          container._nkPosition(tree.reset || resized || changedCanvas ? nodes.values() : tree.nodes, bounds);
          // Position new nodes while detached. Attaching first exposes every individual
          // style write to DOM observers as rows enter a virtual list.
          const place = (parent, ids) => {
              const host = parent === 0 ? container : elements.get(String(parent));
              if (!host)
                  return;
              // Moving a retained element can blur it. Leave the ordered prefix in place.
              let next = host.firstElementChild;
              for (const child of ids) {
                  const element = elements.get(String(child));
                  if (!element)
                      continue;
                  if (element === next)
                      next = next.nextElementSibling;
                  else
                      host.insertBefore(element, next);
              }
          };
          for (const [parent, ids] of tree.order || [])
              place(parent, ids);
          // An element made again for another role left its place and took its children with it.
          const childrenOf = parent => [...nodes.values()]
                                           .filter(node => node.parent === parent)
                                           .sort((a, b) => a.index - b.index || a.id - b.id)
                                           .map(node => node.id);
          for (const key of replaced) {
              const node = nodes.get(key);
              if (!node)
                  continue;
              if (!elements.get(key).isConnected)
                  place(node.parent, childrenOf(node.parent));
              place(node.id, childrenOf(node.id));
          }
          const focusElement = elements.get(String(focus));
          const previousFocus = container._nkFocusedElement;
          if (previousFocus && previousFocus !== focusElement) {
              previousFocus.removeAttribute("aria-hidden");
              previousFocus._nkSuppressFocus = true;
              previousFocus.blur();
              previousFocus._nkSuppressFocus = false;
          }
          const editor = document.getElementById("__nativekit_text_input");
          // Keep the platform editor as the keyboard target while editing.
          // Re-focusing the projected textbox would split consecutive keys
          // across the IME transaction and accessibility value routes.
          if (focusElement && focusElement._nkRole === "text_field" &&
              editor && editor._nkActive && editor._nkRoute === route &&
              document.activeElement === editor) {
              const label = focusElement.getAttribute("aria-label");
              if (label)
                  editor.setAttribute("aria-label", label);
              else
                  editor.removeAttribute("aria-label");
              editor.removeAttribute("aria-hidden");
              focusElement.setAttribute("aria-hidden", "true");
              container._nkFocusedElement = focusElement;
              return;
          }
          if (focusElement && focusElement._nkRole === "text_field")
              focusElement.removeAttribute("aria-hidden");
          if (focusElement && document.activeElement !== focusElement) {
              const pendingFocus = focusElement;
              queueMicrotask(() => {
                  if (!pendingFocus.isConnected || container._nkFocusedElement !== pendingFocus)
                      return;
                  pendingFocus._nkSuppressFocus = true;
                  pendingFocus.focus({preventScroll: true});
                  pendingFocus._nkSuppressFocus = false;
              });
          }
          container._nkFocusedElement = focusElement || null;
      });

EM_JS(void, nk_web_clear_accessibility_tree, (double surface), {
    const id = "__nativekit_accessibility_" + String(surface);
    const container = document.getElementById(id);
    if (!container)
        return;
    if (container._nkLayout) {
        window.removeEventListener("resize", container._nkLayout);
        window.removeEventListener("scroll", container._nkLayout, true);
    }
    if (container._nkResizeObserver)
        container._nkResizeObserver.disconnect();
    if (container._nkFocusedElement) {
        container._nkFocusedElement._nkSuppressFocus = true;
        container._nkFocusedElement.blur();
        container._nkFocusedElement._nkSuppressFocus = false;
    }
    container.remove();
});

EM_JS(void, nk_web_set_accessibility_visible, (double surface, int visible), {
    const container = document.getElementById("__nativekit_accessibility_" + String(surface));
    if (container)
        container.style.display = visible ? "" : "none";
});

EM_JS(int, nk_web_set_clipboard_text, (const char *text), {
    const value = UTF8ToString(text);
    if (navigator.clipboard && navigator.clipboard.writeText) {
        navigator.clipboard.writeText(value).catch(() => {});
        return 1;
    }
    const input = document.createElement("textarea");
    input.value = value;
    input.style.position = "fixed";
    input.style.opacity = "0";
    document.body.appendChild(input);
    input.focus();
    input.select();
    const copied = document.execCommand && document.execCommand("copy");
    input.remove();
    return copied ? 1 : 0;
});

EM_JS(int, nk_web_set_clipboard_resources, (const char *uris), {
    const value = UTF8ToString(uris);
    if (navigator.clipboard && navigator.clipboard.writeText) {
        navigator.clipboard.writeText(value).catch(() => {});
        return 1;
    }
    const input = document.createElement("textarea");
    input.value = value;
    input.style.position = "fixed";
    input.style.opacity = "0";
    document.body.appendChild(input);
    input.focus();
    input.select();
    const copied = document.execCommand && document.execCommand("copy");
    input.remove();
    return copied ? 1 : 0;
});

EM_JS(void, nk_web_read_clipboard_text, (double request), {
    const complete = (result, value) => {
        ccall("nk_web_host_clipboard_text_complete", null,
              ["number", "number", "string"], [request, result, value || ""]);
    };
    if (!navigator.clipboard || !navigator.clipboard.readText) {
        complete(-4, "");
        return;
    }
    navigator.clipboard.readText().then(value => complete(0, value)).catch(() => complete(-1, ""));
});

EM_JS(int, nk_web_set_clipboard_image,
      (uint32_t width, uint32_t height, const uint8_t *pixels, uint32_t pixel_bytes), {
    if (!navigator.clipboard || !navigator.clipboard.write || typeof ClipboardItem === "undefined" ||
        typeof document === "undefined")
        return 0;
    try {
        const canvas = document.createElement("canvas");
        canvas.width = width;
        canvas.height = height;
        const ctx = canvas.getContext("2d");
        if (!ctx)
            return 0;
        const copy = new Uint8ClampedArray(HEAPU8.subarray(pixels, pixels + pixel_bytes));
        ctx.putImageData(new ImageData(copy, width, height), 0, 0);
        const blobPromise = new Promise((resolve, reject) => {
            canvas.toBlob(blob => (blob ? resolve(blob) : reject(new Error("toBlob failed"))),
                          "image/png");
        });
        navigator.clipboard.write([new ClipboardItem({"image/png": blobPromise})]).catch(() => {});
        return 1;
    } catch (error) {
        return 0;
    }
});

EM_JS(void, nk_web_read_clipboard_image, (double request, uint32_t max_dim, uint32_t max_pixels), {
    const complete = (result, width, height, ptr, size) => {
        ccall("nk_web_host_clipboard_image_complete", null,
              ["number", "number", "number", "number", "number", "number"],
              [request, result, width, height, ptr, size]);
    };
    if (!navigator.clipboard || !navigator.clipboard.read || typeof createImageBitmap === "undefined" ||
        typeof document === "undefined") {
        complete(-4, 0, 0, 0, 0);
        return;
    }
    navigator.clipboard.read().then(async items => {
        for (const item of items) {
            const imageType = item.types.find(t => t === "image/png" || t.startsWith("image/"));
            if (!imageType)
                continue;
            const blob = await item.getType(imageType);
            const bitmap = await createImageBitmap(blob);
            const width = bitmap.width;
            const height = bitmap.height;
            if (width <= 0 || height <= 0) {
                bitmap.close();
                complete(-17, 0, 0, 0, 0);
                return;
            }
            if (width > max_dim || height > max_dim || width * height > max_pixels) {
                bitmap.close();
                complete(-13, 0, 0, 0, 0);
                return;
            }
            const canvas = document.createElement("canvas");
            canvas.width = width;
            canvas.height = height;
            const ctx = canvas.getContext("2d");
            if (!ctx) {
                bitmap.close();
                complete(-1, 0, 0, 0, 0);
                return;
            }
            ctx.drawImage(bitmap, 0, 0);
            bitmap.close();
            const imageData = ctx.getImageData(0, 0, width, height);
            const size = imageData.data.byteLength;
            const ptr = _malloc(size);
            if (!ptr) {
                complete(-8, 0, 0, 0, 0);
                return;
            }
            HEAPU8.set(imageData.data, ptr);
            complete(0, width, height, ptr, size);
            _free(ptr);
            return;
        }
        complete(0, 0, 0, 0, 0);
    }).catch(() => complete(-1, 0, 0, 0, 0));
});

EM_JS(void, nk_web_read_clipboard_resources, (double request), {
    const complete = (result, value) => {
        ccall("nk_web_host_clipboard_resources_complete", null,
              ["number", "number", "string"], [request, result, value || ""]);
    };
    if (!navigator.clipboard || !navigator.clipboard.readText) {
        complete(-4, "");
        return;
    }
    navigator.clipboard.readText().then(value => complete(0, value)).catch(() => complete(-1, ""));
});

EM_JS(int, nk_web_share, (const char *title, const char *text, const char *uris), {
    if (!navigator.share)
        return 0;
    const titleValue = UTF8ToString(title);
    const textValue = UTF8ToString(text);
    const uriLines = UTF8ToString(uris).split(String.fromCharCode(10)).filter(value => value.length);
    const data = {title: titleValue};
    if (textValue)
        data.text = textValue;
    if (uriLines.length === 1 && !textValue)
        data.url = uriLines[0];
    else if (uriLines.length)
        data.text = (data.text ? data.text + "\n" : "") + uriLines.join("\n");
    try {
        navigator.share(data).catch(() => {});
        return 1;
    } catch (error) {
        return 0;
    }
});

EM_JS(void, nk_web_pick_resources,
      (const char *selector, int route, double request, int kind, int multiple, const char *title,
       const char *accept, const char *suggested_name, int result_ok, int result_unsupported,
       int result_unknown, int open_resource, int save_resource, int select_resource_directory), {
          const complete = (result, accepted, uris) => {
              ccall("nk_web_host_resource_dialog_complete", null,
                    ["number", "number", "number", "number", "number", "string"],
                    [route, request, kind, result, accepted ? 1 : 0, uris || ""]);
          };
          const titleValue = title ? UTF8ToString(title) : "";
          const acceptValue = accept ? UTF8ToString(accept) : "";
          const suggestedValue = suggested_name ? UTF8ToString(suggested_name) : "";
          const patterns = acceptValue.split(";").map(value => value.trim()).filter(Boolean);
          const pickerTypes = () => {
              if (!patterns.length)
                  return undefined;
              const extensions = patterns.filter(value => value.startsWith("*."))
                  .map(value => value.slice(1));
              const mimeTypes = patterns.filter(value => value.includes("/"));
              const accepted = {};
              if (mimeTypes.length)
                  for (const mime of mimeTypes)
                      accepted[mime] = extensions;
              else if (extensions.length)
                  accepted["application/octet-stream"] = extensions;
              return Object.keys(accepted).length
                  ? [{description: titleValue || "Files", accept: accepted}]
                  : undefined;
          };
          const release = file => {
              const uri = URL.createObjectURL(file);
              const canvas = document.querySelector(UTF8ToString(selector));
              if (canvas) {
                  canvas._nkResourceUrls = canvas._nkResourceUrls || [];
                  canvas._nkResourceUrls.push(uri);
              }
              return uri;
          };
          const retainHandle = (handle, uri) => {
              Module._nkNativeKitResourceHandles = Module._nkNativeKitResourceHandles || {};
              Module._nkNativeKitResourceHandles[uri] = handle;
              const canvas = document.querySelector(UTF8ToString(selector));
              if (canvas) {
                  canvas._nkResourceHandleUris = canvas._nkResourceHandleUris || [];
                  canvas._nkResourceHandleUris.push(uri);
              }
              return uri;
          };
          // Each URI is followed by a tab and the file's name, which blob: and handle URIs do not carry.
          const named = (uri, name) => !name ? uri :
              uri + "\t" + String(name).split("\t").join(" ").split("\r").join(" ").split("\n").join(" ");
          const completeFiles = files => {
              const uris = Array.from(files || []).map(file => named(release(file), file.name));
              complete(result_ok, uris.length > 0, uris.join("\r\n"));
          };
          const openWithInput = (directory) => {
              const input = document.createElement("input");
              let completed = false;
              const onFocus = () => window.setTimeout(() => finish(null, false), 100);
              const finish = (files, accepted) => {
                  if (completed)
                      return;
                  completed = true;
                  window.removeEventListener("focus", onFocus);
                  if (accepted)
                      completeFiles(files);
                  else
                      complete(result_ok, false, "");
                  input.remove();
              };
              input.type = "file";
              input.multiple = !!multiple || !!directory;
              input.accept = acceptValue;
              if (directory) {
                  input.setAttribute("webkitdirectory", "");
                  input.setAttribute("directory", "");
              }
              input.style.display = "none";
              input.addEventListener("change", () => {
                  finish(input.files, input.files && input.files.length > 0);
              }, {once: true});
              input.addEventListener("cancel", () => finish(null, false), {once: true});
              document.body.appendChild(input);
              window.addEventListener("focus", onFocus, {once: true});
              input.click();
          };
          const openWithFileSystemAccess = async () => {
              try {
                  if (kind === select_resource_directory && window.showDirectoryPicker) {
                      const handle = await window.showDirectoryPicker({mode: "readwrite"});
                      const uri = retainHandle(handle, "nativekit-directory-handle://" + request);
                      complete(result_ok, true, named(uri, handle.name));
                      return;
                  }
                  if (kind === save_resource && window.showSaveFilePicker) {
                      const handle = await window.showSaveFilePicker({
                          suggestedName: suggestedValue || "untitled",
                          types: pickerTypes() || []
                      });
                      const uri = retainHandle(handle, "nativekit-file-handle://" + request);
                      complete(result_ok, true, named(uri, handle.name));
                      return;
                  }
                  if (kind === open_resource && window.showOpenFilePicker) {
                      const handles = await window.showOpenFilePicker({
                          multiple: !!multiple,
                          types: pickerTypes() || []
                      });
                      const files = [];
                      for (const handle of handles)
                          files.push(await handle.getFile());
                      completeFiles(files);
                      return;
                  }
                  if (kind === open_resource || kind === select_resource_directory) {
                      openWithInput(kind === select_resource_directory);
                      return;
                  }
                  if (kind === save_resource) {
                      const name = encodeURIComponent(suggestedValue || "untitled");
                      complete(result_ok, true,
                               named("nativekit-download://" + request + "/" + name, suggestedValue || "untitled"));
                      return;
                  }
                  complete(result_unsupported, false, "");
              } catch (error) {
                  if (error && error.name === "AbortError")
                      complete(result_ok, false, "");
                  else
                      complete(result_unknown, false, "");
              }
          };
          openWithFileSystemAccess();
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

EM_JS(int, nk_web_init_gamepad_listeners, (int *active_flag), {
    if (typeof navigator === "undefined" || typeof navigator.getGamepads !== "function")
        return 0;
    const countConnected = () => {
        const pads = navigator.getGamepads() || [];
        for (let i = 0; i < pads.length; ++i) {
            if (pads[i]) return 1;
        }
        return 0;
    };
    const update = () => {
        HEAP32[active_flag >> 2] = countConnected();
    };
    if (typeof window !== "undefined" && typeof window.addEventListener === "function") {
        window.addEventListener("gamepadconnected", () => { HEAP32[active_flag >> 2] = 1; });
        window.addEventListener("gamepaddisconnected", update);
    }
    const initial = countConnected();
    HEAP32[active_flag >> 2] = initial;
    return initial;
});

EM_JS(int, nk_web_poll_gamepads, (), {
    if (!navigator.getGamepads)
        return 0;
    const gamepads = navigator.getGamepads() || [];
    const standardAxisCount = 4;
    const standardButtonCount = 17;
    const leftTriggerButton = 6;
    const rightTriggerButton = 7;
    for (let index = 0; index < gamepads.length; ++index) {
        const gamepad = gamepads[index];
        if (!gamepad)
            continue;
        const axes = [];
        for (let axis = 0; axis < standardAxisCount; ++axis)
            axes.push(Number.isFinite(gamepad.axes[axis]) ? gamepad.axes[axis] : 0);
        const leftTrigger = gamepad.buttons[leftTriggerButton]
                                ? gamepad.buttons[leftTriggerButton].value : 0;
        const rightTrigger = gamepad.buttons[rightTriggerButton]
                                 ? gamepad.buttons[rightTriggerButton].value : 0;
        axes.push(leftTrigger * 2 - 1);
        axes.push(rightTrigger * 2 - 1);
        const buttons = [];
        for (let button = 0; button < standardButtonCount; ++button) {
            const value = gamepad.buttons[button];
            buttons.push(value && value.pressed ? 1 : 0);
        }
        ccall("nk_web_host_gamepad_state", null,
              ["number", "number", "string", "number", "number", "number",
               "number", "number", "number", "number", "number", "number",
               "number", "number", "number", "number", "number", "number",
               "number", "number", "number", "number", "number", "number",
               "number", "number", "number"],
              [index, 1, gamepad.id || "Web Gamepad",
               gamepad.mapping === "standard" ? 1 : 0, axes[0], axes[1], axes[2], axes[3],
               axes[4], axes[5], buttons[0], buttons[1], buttons[2], buttons[3], buttons[4],
               buttons[5], buttons[6], buttons[7], buttons[8], buttons[9], buttons[10],
               buttons[11], buttons[12], buttons[13], buttons[14], buttons[15], buttons[16]]);
    }
    return 1;
});

EM_JS(int, nk_web_gamepad_supported, (), {
    return typeof navigator !== "undefined" && typeof navigator.getGamepads === "function" ? 1 : 0;
});

EM_JS(int, nk_web_sensor_supported, (), {
    return typeof window !== "undefined" && typeof window.addEventListener === "function" &&
                   typeof DeviceMotionEvent !== "undefined"
               ? 1
               : 0;
});

EM_JS(int, nk_web_start_sensor,
      (double handle, int type, double interval_ns, double latency_ns), {
          if (typeof window === "undefined" || typeof window.addEventListener !== "function" ||
              typeof DeviceMotionEvent === "undefined")
              return 0;
          const state = globalThis.__nativekitMotion ||
                        (globalThis.__nativekitMotion = {
                            handles: {}, listener: null, permission: "unknown"
                        });
          if (state.permission === "denied")
              return 0;
          state.handles[type] = handle;
          if (!state.listener) {
              const finite = value => Number.isFinite(value) ? Number(value) : 0;
              const send = (sensorType, values, accuracy) => {
                  const sensor = state.handles[sensorType];
                  if (sensor === undefined || !values || !values.every(Number.isFinite))
                      return;
                  ccall("nk_web_host_sensor_update", null,
                        ["number", "number", "number", "number", "number", "number",
                         "number"],
                        [sensor, sensorType, finite(values[0]), finite(values[1]),
                         finite(values[2]), finite(values[3]), accuracy]);
              };
              state.listener = event => {
                  if (!event)
                      return;
                  const included = event.accelerationIncludingGravity;
                  const linear = event.acceleration;
                  const rotation = event.rotationRate;
                  if (included)
                      send(1, [included.x, included.y, included.z, 0], 4);
                  if (linear)
                      send(5, [linear.x, linear.y, linear.z, 0], 4);
                  if (rotation) {
                      const scale = Math.PI / 180;
                      // DeviceMotion names angular rates alpha(z), beta(x),
                      // and gamma(y); reorder them into NativeKit's x/y/z.
                      send(2, [rotation.beta * scale, rotation.gamma * scale,
                               rotation.alpha * scale, 0], 4);
                  }
              };
              window.addEventListener("devicemotion", state.listener, true);
          }
          state.permission = state.permission === "unknown" ? "granted" : state.permission;
          return 1;
      });

EM_JS(int, nk_web_stop_sensor, (double handle), {
    const state = globalThis.__nativekitMotion;
    if (!state)
        return 0;
    for (const type of Object.keys(state.handles))
        if (state.handles[type] === handle)
            delete state.handles[type];
    if (Object.keys(state.handles).length === 0 && state.listener) {
        window.removeEventListener("devicemotion", state.listener, true);
        state.listener = null;
    }
    return 1;
});

EM_JS(void, nk_web_stop_all_sensors, (), {
    const state = globalThis.__nativekitMotion;
    if (state && state.listener)
        window.removeEventListener("devicemotion", state.listener, true);
    if (state)
        state.handles = {};
    delete globalThis.__nativekitMotion;
});

EM_JS(int, nk_web_request_sensor_permission, (double request, int ok, int denied, int unknown), {
    if (typeof window === "undefined" || typeof window.addEventListener !== "function" ||
        typeof DeviceMotionEvent === "undefined")
        return 0;
    const state = globalThis.__nativekitMotion ||
                  (globalThis.__nativekitMotion = {
                      handles: {}, listener: null, permission: "unknown", pending: []
                  });
    state.pending = state.pending || [];
    const complete = (requestId, result) => {
        ccall("nk_web_host_sensor_permission", null, ["number", "number"],
              [requestId, result]);
    };
    const finish = result => {
        state.permission = result === ok ? "granted" : "denied";
        const pending = state.pending;
        state.pending = [];
        for (const item of pending)
            complete(item, result);
    };
    if (state.permission === "granted") {
        complete(request, ok);
        return 1;
    }
    if (state.permission === "denied") {
        complete(request, denied);
        return 1;
    }
    state.pending.push(request);
    if (!window.isSecureContext) {
        finish(denied);
        return 1;
    }
    if (typeof DeviceMotionEvent.requestPermission !== "function") {
        finish(ok);
        return 1;
    }
    try {
        Promise.resolve(DeviceMotionEvent.requestPermission()).then(value => {
            finish(value === "granted" ? ok : denied);
        }).catch(() => finish(unknown));
    } catch (error) {
        finish(unknown);
    }
    return 1;
});

EM_JS(int, nk_web_haptics_supported, (), {
    return typeof navigator !== "undefined" && typeof navigator.vibrate === "function" ? 1 : 0;
});

EM_JS(int, nk_web_vibrate, (int period, int duration, float intensity), {
    if (typeof navigator === "undefined" || typeof navigator.vibrate !== "function")
        return 0;
    try {
        if (period > 0 && period < duration) {
            const on = Math.max(1, Math.floor(period / 2));
            const off = Math.max(1, period - on);
            const pattern = [];
            let remaining = duration;
            while (remaining > 0) {
                const active = Math.min(on, remaining);
                pattern.push(active);
                remaining -= active;
                if (remaining <= 0)
                    break;
                const idle = Math.min(off, remaining);
                pattern.push(idle);
                remaining -= idle;
            }
            return navigator.vibrate(pattern) ? 1 : 0;
        }
        return navigator.vibrate(duration) ? 1 : 0;
    } catch (error) {
        return 0;
    }
});

EM_JS(int, nk_web_stop_vibration, (), {
    return typeof navigator !== "undefined" && typeof navigator.vibrate === "function" &&
                   navigator.vibrate(0)
               ? 1
               : 0;
});

EM_JS(int, nk_web_gamepad_rumble, (int index, float low, float high, int duration), {
    if (!navigator.getGamepads)
        return 0;
    const gamepad = (navigator.getGamepads() || [])[index];
    const actuator = gamepad && gamepad.vibrationActuator;
    if (!actuator || typeof actuator.playEffect !== "function")
        return 0;
    try {
        actuator.playEffect("dual-rumble", {
            duration: duration, strongMagnitude: high, weakMagnitude: low
        });
        return 1;
    } catch (error) {
        return 0;
    }
});

EM_JS(int, nk_web_stop_gamepad_rumble, (int index), {
    if (!navigator.getGamepads)
        return 0;
    const gamepad = (navigator.getGamepads() || [])[index];
    const actuator = gamepad && gamepad.vibrationActuator;
    if (!actuator)
        return 0;
    try {
        if (typeof actuator.resetActuator === "function")
            actuator.resetActuator();
        else if (typeof actuator.playEffect === "function")
            actuator.playEffect("dual-rumble", {duration: 0, strongMagnitude: 0,
                                                  weakMagnitude: 0});
        return 1;
    } catch (error) {
        return 0;
    }
});

EM_JS(void, nk_web_fetch_resource, (const char *uri, double request), {
    const requests = Module.nativekitResourceFetches ||
        (Module.nativekitResourceFetches = Object.create(null));
    const key = String(request);
    const controller = typeof AbortController === "function" ? new AbortController() : null;
    if (controller)
        requests[key] = controller;
    let completed = false;
    const complete = (result, pointer, size) => {
        if (completed) {
            if (pointer)
                _free(pointer);
            return;
        }
        completed = true;
        if (controller && requests[key] === controller)
            delete requests[key];
        ccall("nk_web_host_resource_complete", null,
                         ["number", "number", "number", "number"],
                         [request, result, pointer || 0, size || 0]);
    };
    try {
        const address = UTF8ToString(uri);
        const options = {credentials: "same-origin"};
        if (controller)
            options.signal = controller.signal;
        // A connection that drops while the page loads would otherwise lose the resource for good.
        // An answer from the server is final, whatever its status, and so is a local address that
        // cannot be read.
        const waits = new Request(address).url.startsWith("http") ? [250, 1000, 3000] : [];
        const read = attempt => fetch(address, options)
            .then(response => response.ok ? response.arrayBuffer() : null)
            .catch(error => {
                if (attempt >= waits.length || (controller && controller.signal.aborted))
                    throw error;
                return new Promise(resolve => {
                    const timer = setTimeout(resolve, waits[attempt]);
                    // Cancelling ends the wait; the next fetch then rejects at once.
                    if (controller)
                        controller.signal.addEventListener("abort", () => {
                            clearTimeout(timer);
                            resolve();
                        }, {once: true});
                }).then(() => read(attempt + 1));
            });
        read(0).then(buffer => {
            if (!buffer) {
                complete(-1, 0, 0);
                return;
            }
            const bytes = new Uint8Array(buffer);
            if (bytes.length > 0xffffffff) {
                complete(-8, 0, 0);
                return;
            }
            const pointer = bytes.length ? _malloc(bytes.length) : 0;
            if (pointer)
                HEAPU8.set(bytes, pointer);
            complete(0, pointer, bytes.length);
            if (pointer)
                _free(pointer);
        }).catch(() => complete(-1, 0, 0));
    } catch (error) {
        complete(-1, 0, 0);
    }
});

EM_JS(int, nk_web_cancel_resource, (double request), {
    const requests = Module.nativekitResourceFetches;
    const controller = requests && requests[String(request)];
    if (!controller)
        return 0;
    try {
        controller.abort();
        return 1;
    } catch (error) {
        return 0;
    }
});

EM_JS(int, nk_web_device_orientation_supported, (), {
    return typeof window !== "undefined" && typeof window.addEventListener === "function" &&
                   typeof DeviceOrientationEvent !== "undefined"
               ? 1
               : 0;
});

EM_JS(int, nk_web_get_device_orientation,
      (int unknown, int portrait, int portrait_upside_down, int landscape_left,
       int landscape_right, int face_up, int face_down), {
          const state = globalThis.__nativekitDeviceOrientation;
          if (!state || !Number.isInteger(state.orientation))
              return unknown;
          switch (state.orientation) {
          case portrait:
          case portrait_upside_down:
          case landscape_left:
          case landscape_right:
          case face_up:
          case face_down:
              return state.orientation;
          default:
              return unknown;
          }
      });

EM_JS(int, nk_web_request_device_orientation,
      (double request, int ok, int unsupported, int unknown, int portrait,
       int portrait_upside_down, int landscape_left, int landscape_right, int face_up,
       int face_down), {
          if (typeof window === "undefined" || typeof window.addEventListener !== "function" ||
              typeof DeviceOrientationEvent === "undefined")
              return 0;

          const state = globalThis.__nativekitDeviceOrientation ||
                        (globalThis.__nativekitDeviceOrientation = {
                            orientation: unknown,
                            permission: "unknown",
                            listener: null,
                            pending: null
                        });
          const complete = (requestId, result) => {
              ccall("nk_web_host_device_orientation_permission", null,
                    ["number", "number"], [requestId, result]);
          };
          const install = () => {
              if (state.listener)
                  return;
              const orientationCode = event => {
                  if (!event || !Number.isFinite(event.beta) || !Number.isFinite(event.gamma))
                      return unknown;
                  const beta = Math.abs(Number(event.beta));
                  const gamma = Number(event.gamma);
                  let result = portrait;
                  if (beta < 45 && Math.abs(gamma) < 45)
                      result = face_up;
                  else if (beta > 135 && Math.abs(gamma) < 45)
                      result = face_down;
                  else if (Math.abs(gamma) >= 45)
                      result = gamma >= 0 ? landscape_right : landscape_left;
                  if (state.orientation !== result) {
                      state.orientation = result;
                      ccall("nk_web_host_device_orientation_changed", null,
                            ["number"], [result]);
                  }
                  return result;
              };
              state.listener = orientationCode;
              window.addEventListener("deviceorientation", state.listener, true);
          };
          const finish = result => {
              if (result === ok) {
                  state.permission = "granted";
                  install();
              } else if (result === unsupported) {
                  state.permission = "denied";
              }
              const pending = state.pending || [];
              state.pending = null;
              for (const requestId of pending)
                  complete(requestId, result);
          };

          if (state.listener || state.permission === "granted") {
              install();
              complete(request, ok);
              return 1;
          }
          if (state.permission === "denied") {
              complete(request, unsupported);
              return 1;
          }
          if (state.pending) {
              state.pending.push(request);
              return 1;
          }
          state.pending = [request];
          if (typeof DeviceOrientationEvent.requestPermission !== "function") {
              finish(ok);
              return 1;
          }
          let permission;
          try {
              permission = DeviceOrientationEvent.requestPermission();
          } catch (error) {
              finish(unknown);
              return 1;
          }
          Promise.resolve(permission).then(value => {
              finish(value === "granted" ? ok : unsupported);
          }).catch(() => finish(unknown));
          return 1;
      });

EM_JS(void, nk_web_remove_device_orientation_callback, (), {
    const state = globalThis.__nativekitDeviceOrientation;
    if (state && state.listener)
        window.removeEventListener("deviceorientation", state.listener, true);
    delete globalThis.__nativekitDeviceOrientation;
});

EM_JS(int, nk_web_display_orientation_supported, (), {
    return typeof screen !== "undefined" && !!screen.orientation &&
                   typeof screen.orientation.addEventListener === "function"
               ? 1
               : 0;
});

EM_JS(int, nk_web_get_display_orientation,
      (int unknown, int portrait, int portrait_upside_down, int landscape_left,
       int landscape_right), {
          if (typeof screen === "undefined" || !screen.orientation)
              return unknown;
          const orientation = screen.orientation;
          const type = typeof orientation.type === "string" ? orientation.type : "";
          if (type === "portrait-primary")
              return portrait;
          if (type === "portrait-secondary")
              return portrait_upside_down;
          if (type === "landscape-primary")
              return landscape_left;
          if (type === "landscape-secondary")
              return landscape_right;

          const angle = Number(orientation.angle);
          if (!Number.isFinite(angle))
              return unknown;
          const normalized = ((angle % 360) + 360) % 360;
          if (normalized === 0)
              return portrait;
          if (normalized === 90)
              return landscape_left;
          if (normalized === 180)
              return portrait_upside_down;
          if (normalized === 270)
              return landscape_right;
          return unknown;
      });

EM_JS(int, nk_web_install_display_orientation_callback,
      (int unknown, int portrait, int portrait_upside_down, int landscape_left,
       int landscape_right), {
          if (typeof screen === "undefined" || !screen.orientation ||
              typeof screen.orientation.addEventListener !== "function")
              return 0;
          const old = globalThis.__nativekitOrientation;
          if (old && old.target && old.listener)
              old.target.removeEventListener("change", old.listener);

          const target = screen.orientation;
          const orientationCode = () => {
              const type = typeof target.type === "string" ? target.type : "";
              if (type === "portrait-primary")
                  return portrait;
              if (type === "portrait-secondary")
                  return portrait_upside_down;
              if (type === "landscape-primary")
                  return landscape_left;
              if (type === "landscape-secondary")
                  return landscape_right;
              const angle = Number(target.angle);
              if (!Number.isFinite(angle))
                  return unknown;
              const normalized = ((angle % 360) + 360) % 360;
              if (normalized === 0)
                  return portrait;
              if (normalized === 90)
                  return landscape_left;
              if (normalized === 180)
                  return portrait_upside_down;
              if (normalized === 270)
                  return landscape_right;
              return unknown;
          };
          const listener = () => {
              ccall("nk_web_host_display_orientation_changed", null, ["number"],
                    [orientationCode()]);
          };
          target.addEventListener("change", listener);
          globalThis.__nativekitOrientation = {target, listener};
          return 1;
      });

EM_JS(void, nk_web_remove_display_orientation_callback, (), {
    const state = globalThis.__nativekitOrientation;
    if (state && state.target && state.listener)
        state.target.removeEventListener("change", state.listener);
    delete globalThis.__nativekitOrientation;
});

EM_JS(int, nk_web_copy_locale, (char *buffer, int capacity), {
    let value = "";
    if (typeof navigator !== "undefined") {
        if (typeof navigator.language === "string" && navigator.language)
            value = navigator.language;
        else if (Array.isArray(navigator.languages) && navigator.languages.length &&
                 typeof navigator.languages[0] === "string")
            value = navigator.languages[0];
    }
    if (!value)
        return 0;
    const required = lengthBytesUTF8(value) + 1;
    if (!buffer || capacity < required)
        return required;
    stringToUTF8(value, buffer, required);
    return required;
});

EM_JS(int, nk_web_copy_user_agent, (char *buffer, int capacity), {
    const value = typeof navigator !== "undefined" && typeof navigator.userAgent === "string"
        ? navigator.userAgent
        : "";
    if (!value)
        return 0;
    const required = lengthBytesUTF8(value) + 1;
    if (!buffer || capacity < required)
        return required;
    stringToUTF8(value, buffer, required);
    return required;
});

EM_JS(int, nk_web_get_appearance_flags, (int supported, int dark, int high_contrast), {
    if (typeof window === "undefined" || typeof window.matchMedia !== "function")
        return 0;
    const darkQuery = window.matchMedia("(prefers-color-scheme: dark)");
    const forcedColorsQuery = window.matchMedia("(forced-colors: active)");
    const contrastQuery = window.matchMedia("(prefers-contrast: more)");
    let result = supported;
    if (darkQuery.matches)
        result |= dark;
    if (forcedColorsQuery.matches || contrastQuery.matches)
        result |= high_contrast;
    return result;
});

// The browser's default font size over CSS's 16 pixels: the user's text size. It is what
// `font-size: medium` computes to, which no page style changes, unlike the root element's size a
// page may set for its own text.
EM_JS(double, nk_web_get_text_scale, (), {
    if (typeof document === "undefined" || !document.body || typeof getComputedStyle !== "function")
        return 0;
    const probe = document.createElement("div");
    probe.style.cssText = "position:absolute;visibility:hidden;font-size:medium";
    document.body.appendChild(probe);
    const size = parseFloat(getComputedStyle(probe).fontSize);
    probe.remove();
    return isFinite(size) && size > 0 ? size / 16 : 0;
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
EM_JS(int, nk_web_has_resource_handle, (const char *uri), {
    const handles = Module._nkNativeKitResourceHandles || {};
    return handles[UTF8ToString(uri)] ? 1 : 0;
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

EM_JS(int, nk_web_write_resource, (const char *uri, const void *data, uint32_t size), {
    const handles = Module._nkNativeKitResourceHandles || {};
    const handle = handles[UTF8ToString(uri)];
    if (!handle || !handle.createWritable)
        return 0;
    const bytes = HEAPU8.slice(data, data + size);
    try {
        handle.createWritable().then(writable =>
            writable.write(bytes).then(() => writable.close()).catch(() => {})
        ).catch(() => {});
        return 1;
    } catch (error) {
        return 0;
    }
});

EM_JS(int, nk_web_commit_resource,
      (const char *uri, const void *data, uint32_t size, double request), {
          const uriText = UTF8ToString(uri);
          if (uriText.startsWith("nativekit-download://")) {
              const bytes = HEAPU8.slice(data, data + size);
              const anchor = document.createElement("a");
              const objectUrl = URL.createObjectURL(new Blob([bytes]));
              anchor.href = objectUrl;
              anchor.download = decodeURIComponent(uriText.substring(uriText.lastIndexOf("/") + 1));
              anchor.style.display = "none";
              document.body.appendChild(anchor);
              anchor.click();
              anchor.remove();
              setTimeout(() => URL.revokeObjectURL(objectUrl), 0);
              _nk_web_host_resource_commit_complete(request, 0, 1);
              return 1;
          }
          const handles = Module._nkNativeKitResourceHandles || {};
          const handle = handles[uriText];
          if (!handle || !handle.createWritable)
              return 0;
          const bytes = HEAPU8.slice(data, data + size);
          let operation;
          try {
              operation = handle.createWritable().then(writable =>
                  writable.write(bytes).then(() => writable.close()));
          } catch (_) {
              return 0;
          }
          Promise.resolve(operation).then(
              () => _nk_web_host_resource_commit_complete(request, 0, 0),
              error => {
                  const name = error && error.name;
                  const result = name === "AbortError" ? -14 :
                      (name === "NotAllowedError" || name === "SecurityError" ? -15 : -1);
                  _nk_web_host_resource_commit_complete(request, result, 0);
              });
          return 1;
      });

// clang-format on

extern "C" EMSCRIPTEN_KEEPALIVE void nk_web_host_text_input_event(uint32_t route, int type,
                                                                  const char *text,
                                                                  int selection_start,
                                                                  int selection_end) {
    auto *state = state_for_route(route);
    if (!state || !state->callbacks.text_input)
        return;
    nk::web::TextInputEvent event{};
    event.type = static_cast<nk::web::TextInputEventType>(type);
    event.text = text;
    event.selection_start = selection_start < 0 ? 0u : static_cast<uint32_t>(selection_start);
    event.selection_end = selection_end < 0 ? 0u : static_cast<uint32_t>(selection_end);
    state->callbacks.text_input(event, state->user_data);
}

// Keys pressed while the focused text input has them (see emitKey above); text itself arrives as
// input events.
extern "C" EMSCRIPTEN_KEEPALIVE void nk_web_host_text_input_key(uint32_t route, int key_code,
                                                                int location,
                                                                uint32_t key_modifiers, int repeat,
                                                                int down) {
    auto *state = state_for_route(route);
    if (!state || !state->callbacks.key)
        return;
    nk::web::KeyEvent key{};
    key.type = down ? nk::web::KeyEventType::down : nk::web::KeyEventType::up;
    key.key_code = static_cast<decltype(key.key_code)>(key_code);
    key.location = static_cast<decltype(key.location)>(location);
    key.char_code = 0;
    key.modifiers = key_modifiers;
    key.repeat = repeat != 0;
    state->callbacks.key(key, state->user_data);
}

extern "C" EMSCRIPTEN_KEEPALIVE void
nk_web_host_accessibility_action(uint32_t route, uint32_t surface, uint32_t node, uint32_t action,
                                 const char *value, int selection_start, int selection_end,
                                 int granularity) {
    auto *state = state_for_route(route);
    if (!state || !state->callbacks.accessibility_action)
        return;
    nk::web::AccessibilityActionEvent event{};
    event.surface = static_cast<nk_handle>(surface);
    event.node = static_cast<nk_accessibility_node_id>(node);
    event.action = static_cast<nk_accessibility_action>(action);
    event.value = value;
    event.selection_start = selection_start < 0
                                ? NK_ACCESSIBILITY_TEXT_POSITION_NONE
                                : static_cast<nk_accessibility_text_position>(selection_start);
    event.selection_end = selection_end < 0
                              ? NK_ACCESSIBILITY_TEXT_POSITION_NONE
                              : static_cast<nk_accessibility_text_position>(selection_end);
    event.granularity =
        static_cast<nk_accessibility_text_granularity>(granularity < 0 ? 0 : granularity);
    state->callbacks.accessibility_action(event, state->user_data);
}

extern "C" EMSCRIPTEN_KEEPALIVE void nk_web_host_resource_drop(uint32_t route, float x, float y,
                                                               const char *uris, const char *text) {
    auto *state = state_for_route(route);
    if (!state || !state->callbacks.drop)
        return;
    nk::web::ResourceDropEvent event{};
    event.x = x;
    event.y = y;
    event.uris = uris;
    event.text = text;
    state->callbacks.drop(event, state->user_data);
}

extern "C" EMSCRIPTEN_KEEPALIVE void nk_web_host_wheel(uint32_t route, double x, double y,
                                                       double dx, double dy, int delta_mode,
                                                       uint32_t mods) {
    auto *state = state_for_route(route);
    if (!state || !state->callbacks.pointer)
        return;
    nk::web::PointerEvent pointer{};
    pointer.type = nk::web::PointerEventType::wheel;
    pointer.modifiers = mods;
    pointer.x = x;
    pointer.y = y;
    pointer.wheel_x = dx;
    pointer.wheel_y = dy;
    // Browsers report touchpads and most wheels alike in pixels; only line and page steps are
    // surely a wheel.
    if (delta_mode == 1) {
        pointer.wheel_x *= 16.0;
        pointer.wheel_y *= 16.0;
        pointer.wheel_source = NK_SCROLL_SOURCE_WHEEL;
    } else if (delta_mode == 2) {
        pointer.wheel_x *= 100.0;
        pointer.wheel_y *= 100.0;
        pointer.wheel_source = NK_SCROLL_SOURCE_WHEEL;
    }
    state->callbacks.pointer(pointer, state->user_data);
}

// clang-format off
EM_JS(void, nk_web_install_wheel_handler, (const char *selector_ptr, int route), {
    if (typeof document === "undefined")
        return;
    const selector = UTF8ToString(selector_ptr);
    const canvas = document.querySelector(selector);
    if (!canvas)
        return;
    if (canvas._nkWheelCleanup)
        canvas._nkWheelCleanup();
    let cachedRect = null;
    const invalidate = () => { cachedRect = null; };
    const onWheel = (event) => {
        const rect = cachedRect || (cachedRect = canvas.getBoundingClientRect());
        const mods = (event.shiftKey ? 1 : 0) | (event.ctrlKey ? 2 : 0) |
                     (event.altKey ? 4 : 0) | (event.metaKey ? 8 : 0);
        if (typeof _nk_web_host_wheel === "function")
            _nk_web_host_wheel(route, event.clientX - rect.left, event.clientY - rect.top,
                               event.deltaX, event.deltaY, event.deltaMode | 0, mods);
        event.preventDefault();
    };
    canvas.addEventListener("wheel", onWheel, { capture: true, passive: false });
    window.addEventListener("resize", invalidate);
    window.addEventListener("scroll", invalidate, true);
    let ro = null;
    if (typeof ResizeObserver !== "undefined") {
        ro = new ResizeObserver(invalidate);
        ro.observe(canvas);
    }
    canvas._nkWheelCleanup = () => {
        canvas.removeEventListener("wheel", onWheel, { capture: true });
        window.removeEventListener("resize", invalidate);
        window.removeEventListener("scroll", invalidate, true);
        if (ro) ro.disconnect();
        cachedRect = null;
        canvas._nkWheelCleanup = null;
    };
});

EM_JS(void, nk_web_remove_wheel_handler, (const char *selector_ptr), {
    if (typeof document === "undefined")
        return;
    const selector = UTF8ToString(selector_ptr);
    const canvas = document.querySelector(selector);
    if (canvas && canvas._nkWheelCleanup)
        canvas._nkWheelCleanup();
});
// clang-format on

extern "C" void nk_web_host_canvas_resize(uint32_t route);

extern "C" EMSCRIPTEN_KEEPALIVE void nk_web_inject_pointer(uint32_t route, int type, double x, double y, int button,
                                                          int buttons, uint32_t mods) {
    auto *state = state_for_route(route);
    if (!state || !state->callbacks.pointer)
        return;
    nk::web::PointerEvent pointer{};
    pointer.type = type == 1   ? nk::web::PointerEventType::down
                   : type == 2 ? nk::web::PointerEventType::up
                   : type == 3 ? nk::web::PointerEventType::enter
                   : type == 4 ? nk::web::PointerEventType::leave
                               : nk::web::PointerEventType::move;
    pointer.button = button;
    pointer.buttons = buttons;
    pointer.modifiers = mods;
    pointer.x = x;
    pointer.y = y;
    state->callbacks.pointer(pointer, state->user_data);
}

extern "C" EMSCRIPTEN_KEEPALIVE void nk_web_inject_key(uint32_t route, int down, int key_code, int location,
                                                      uint32_t mods, int repeat) {
    nk_web_host_text_input_key(route, key_code, location, mods, repeat, down);
}

// Typed or pasted text: a commit to the focused text field, else one character event for each code point.
extern "C" EMSCRIPTEN_KEEPALIVE void nk_web_inject_text(uint32_t route, const char *text) {
    auto *state = state_for_route(route);
    if (!state || !text)
        return;
    if (state->text_input_active) {
        nk_web_host_text_input_event(route, static_cast<int>(nk::web::TextInputEventType::commit), text, 0, 0);
        return;
    }
    if (!state->callbacks.key)
        return;
    const auto *bytes = reinterpret_cast<const unsigned char *>(text);
    while (*bytes) {
        uint32_t code = *bytes++;
        const int extra = code >= 0xf0 ? 3 : code >= 0xe0 ? 2 : code >= 0xc0 ? 1 : 0;
        if (extra)
            code &= 0x3fu >> extra;
        for (int index = 0; index < extra && (*bytes & 0xc0) == 0x80; ++index)
            code = (code << 6) | (*bytes++ & 0x3fu);
        nk::web::KeyEvent key{};
        key.type = nk::web::KeyEventType::character;
        key.char_code = code;
        state->callbacks.key(key, state->user_data);
    }
}

extern "C" EMSCRIPTEN_KEEPALIVE void nk_web_inject_resize(uint32_t route, int width, int height, double scale) {
    auto *state = state_for_route(route);
    if (!state || width <= 0 || height <= 0)
        return;
    state->requested_width = width;
    state->requested_height = height;
    state->injected_scale = scale > 0.0 ? scale : 1.0;
    nk_web_host_canvas_resize(route);
}

extern "C" EMSCRIPTEN_KEEPALIVE void nk_web_inject_focus(uint32_t route, int focused) {
    auto *state = state_for_route(route);
    if (state && state->callbacks.focus)
        state->callbacks.focus(focused != 0, state->user_data);
}

// clang-format off
EM_JS(void, nk_web_install_worker_input, (int route), {
    const send = (name, types, values) => {
        ccall(name, null, ["number"].concat(types), [route].concat(values));
        if (typeof Module["haxeonWake"] === "function")
            Module["haxeonWake"]();
    };
    const six = ["number", "number", "number", "number", "number", "number"];
    Module["nkInput"] = {
        "pointer": (type, x, y, button, buttons, mods) =>
            send("nk_web_inject_pointer", six, [type, x, y, button, buttons, mods]),
        "wheel": (x, y, dx, dy, mode, mods) => send("nk_web_host_wheel", six, [x, y, dx, dy, mode, mods]),
        "key": (down, code, location, mods, repeat) =>
            send("nk_web_inject_key", ["number", "number", "number", "number", "number"],
                 [down, code, location, mods, repeat]),
        "text": value => send("nk_web_inject_text", ["string"], [value]),
        "resize": (width, height, scale) =>
            send("nk_web_inject_resize", ["number", "number", "number"], [width, height, scale]),
        "focus": focused => send("nk_web_inject_focus", ["number"], [focused])
    };
});

// What a worker host asks of its page: the cursor to show, and text to put on the clipboard.
EM_JS(int, nk_web_tell_page, (const char *hook, const char *value), {
    const callback = Module[UTF8ToString(hook)];
    if (typeof callback !== "function")
        return 0;
    callback(UTF8ToString(value));
    return 1;
});
// clang-format on

extern "C" EMSCRIPTEN_KEEPALIVE void nk_web_host_canvas_resize(uint32_t route) {
    auto *state = state_for_route(route);
    if (!state)
        return;
    state->measured_size = {};
    if (!state->callbacks.resize)
        return;
    nk::web::CanvasSize size{};
    if (nk::web::canvas_size(state->selector.c_str(), &size))
        state->callbacks.resize(size, state->user_data);
}

extern "C" EMSCRIPTEN_KEEPALIVE void
nk_web_host_resource_dialog_complete(uint32_t route, uint32_t request, uint32_t kind,
                                     nk_result result, int accepted, const char *uris) {
    auto *state = state_for_route(route);
    if (!state || !state->callbacks.resource_dialog)
        return;
    nk::web::ResourceDialogEvent event{};
    event.request = static_cast<nk_request_id>(request);
    event.kind = kind;
    event.result = result;
    event.accepted = accepted != 0;
    event.uris = uris;
    state->callbacks.resource_dialog(event, state->user_data);
}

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

extern "C" EMSCRIPTEN_KEEPALIVE void
nk_web_host_gamepad_state(int32_t index, int connected, const char *id, int standard, float axis0,
                          float axis1, float axis2, float axis3, float axis4, float axis5,
                          int button0, int button1, int button2, int button3, int button4,
                          int button5, int button6, int button7, int button8, int button9,
                          int button10, int button11, int button12, int button13, int button14,
                          int button15, int button16) {
    auto *state = primary_state();
    if (!state || !state->callbacks.gamepad)
        return;
    nk::web::GamepadStateEvent event{};
    event.index = index;
    event.connected = connected != 0;
    event.standard = standard != 0;
    event.id = id;
    event.axes = {axis0, axis1, axis2, axis3, axis4, axis5};
    event.buttons = {static_cast<uint8_t>(button0 != 0),  static_cast<uint8_t>(button1 != 0),
                     static_cast<uint8_t>(button2 != 0),  static_cast<uint8_t>(button3 != 0),
                     static_cast<uint8_t>(button4 != 0),  static_cast<uint8_t>(button5 != 0),
                     static_cast<uint8_t>(button6 != 0),  static_cast<uint8_t>(button7 != 0),
                     static_cast<uint8_t>(button8 != 0),  static_cast<uint8_t>(button9 != 0),
                     static_cast<uint8_t>(button10 != 0), static_cast<uint8_t>(button11 != 0),
                     static_cast<uint8_t>(button12 != 0), static_cast<uint8_t>(button13 != 0),
                     static_cast<uint8_t>(button14 != 0), static_cast<uint8_t>(button15 != 0),
                     static_cast<uint8_t>(button16 != 0)};
    state->callbacks.gamepad(event, state->user_data);
}

extern "C" EMSCRIPTEN_KEEPALIVE void nk_web_host_display_orientation_changed(int orientation) {
    for (const auto &[route, state] : host_states) {
        (void)route;
        if (state->callbacks.display_orientation)
            state->callbacks.display_orientation(static_cast<nk_orientation>(orientation),
                                                 state->user_data);
    }
}

extern "C" EMSCRIPTEN_KEEPALIVE void nk_web_host_device_orientation_changed(int orientation) {
    for (const auto &[route, state] : host_states) {
        (void)route;
        if (state->callbacks.device_orientation)
            state->callbacks.device_orientation(static_cast<nk_orientation>(orientation),
                                                state->user_data);
    }
}

extern "C" EMSCRIPTEN_KEEPALIVE void
nk_web_host_clipboard_text_complete(uint32_t request, nk_result result, const char *text) {
    nk::core::QueuedEvent event;
    event.kind = NK_EVENT_CLIPBOARD_TEXT_COMPLETE;
    event.request_id = static_cast<nk_request_id>(request);
    event.result = result;
    if (text && *text) {
        const auto length = std::strlen(text);
        const auto *first = reinterpret_cast<const std::byte *>(text);
        event.data.assign(first, first + length);
    }
    nk::core::push_event(std::move(event));
}

extern "C" EMSCRIPTEN_KEEPALIVE void
nk_web_host_clipboard_image_complete(uint32_t request, nk_result result, uint32_t width,
                                     uint32_t height, const uint8_t *pixels, uint32_t pixel_bytes) {
    nk::core::QueuedEvent event;
    event.kind = NK_EVENT_CLIPBOARD_IMAGE_COMPLETE;
    event.request_id = static_cast<nk_request_id>(request);
    event.result = result;
    if (result == NK_OK && pixels && width > 0 && height > 0 && pixel_bytes > 0) {
        if (nk::platform::validate_clipboard_image_input(width, height, pixels, pixel_bytes) ==
            NK_OK) {
            event.data = nk::platform::clipboard_image_payload(width, height, pixels, pixel_bytes);
        } else {
            event.result = NK_ERROR_INVALID_DATA;
        }
    }
    nk::core::push_event(std::move(event));
}

extern "C" EMSCRIPTEN_KEEPALIVE void
nk_web_host_clipboard_resources_complete(uint32_t request, nk_result result, const char *uris) {
    nk::core::QueuedEvent event;
    event.kind = NK_EVENT_CLIPBOARD_RESOURCES_COMPLETE;
    event.request_id = static_cast<nk_request_id>(request);
    event.result = result;
    if (result == NK_OK && uris) {
        const auto resources = nk::platform::resources_from_uri_list(uris, NK_RESOURCE_READABLE);
        event.data_count = static_cast<uint32_t>(resources.size());
        event.data = nk::platform::resource_payload(false, resources);
    }
    nk::core::push_event(std::move(event));
}

extern "C" EMSCRIPTEN_KEEPALIVE void
nk_web_host_resource_complete(uint32_t request, nk_result result, const void *data, uint32_t size) {
    if (!nk::core::is_resource_load_pending(static_cast<nk_request_id>(request)))
        return;
    nk::core::QueuedEvent event;
    event.kind = NK_EVENT_RESOURCE_DATA_COMPLETE;
    event.request_id = static_cast<nk_request_id>(request);
    event.result = result;
    if (data && size) {
        const auto *first = static_cast<const std::byte *>(data);
        event.data.assign(first, first + size);
    }
    nk::core::push_event(std::move(event));
}

#if !defined(__EMSCRIPTEN_PTHREADS__)
// clang-format off
EM_JS(void, nk_web_wake_app, (), {
    Module['haxeonWakeSupported'] = true;
    if (typeof Module['haxeonWake'] === 'function')
        Module['haxeonWake']();
});
// clang-format on
#endif

// clang-format off
EM_JS(int, nk_web_webview_create,
      (uint32_t id, const char *selector_ptr, int32_t x, int32_t y, int32_t width, int32_t height,
       int visible, uint32_t flags, const char *initial_url_ptr), {
          if (typeof document === "undefined")
              return 0;
          const selector = selector_ptr ? UTF8ToString(selector_ptr) : "";
          const initialUrl = initial_url_ptr ? UTF8ToString(initial_url_ptr) : "";
          if (!Module._nkWebViews)
              Module._nkWebViews = new Map();
          if (!Module._nkWebViewSyncBounds) {
              Module._nkWebViewSyncBounds = entry => {
                  const canvas = entry.selector ? document.querySelector(entry.selector) : null;
                  const rect = canvas ? canvas.getBoundingClientRect() : {left: 0, top: 0};
                  entry.iframe.style.left = (rect.left + entry.x) + "px";
                  entry.iframe.style.top = (rect.top + entry.y) + "px";
                  entry.iframe.style.width = entry.width + "px";
                  entry.iframe.style.height = entry.height + "px";
              };
          }
          if (!Module._nkWebViewListenersInstalled) {
              Module._nkWebViewListenersInstalled = true;
              const syncAll = () => {
                  if (!Module._nkWebViews)
                      return;
                  for (const entry of Module._nkWebViews.values()) {
                      if (entry.visible)
                          Module._nkWebViewSyncBounds(entry);
                  }
              };
              window.addEventListener("resize", syncAll);
              window.addEventListener("scroll", syncAll, true);
              window.addEventListener("message", event => {
                  const data = event.data;
                  if (!data || typeof data !== "object" || typeof data.__nkWebViewId !== "number")
                      return;
                  const entry = Module._nkWebViews && Module._nkWebViews.get(data.__nkWebViewId);
                  if (!entry || event.source !== entry.iframe.contentWindow)
                      return;
                  const status = typeof data.__nkWebViewStatus === "number" ? data.__nkWebViewStatus : 0;
                  const payload = typeof data.payload === "string" ? data.payload : "";
                  ccall("nk_web_host_webview_message", null, ["number", "number", "string"],
                        [data.__nkWebViewId, status, payload]);
              });
          }
          const iframe = document.createElement("iframe");
          iframe.dataset.nkWebviewId = String(id);
          const disableScript = (flags & 8) !== 0;
          const sandboxed = (flags & 32) !== 0;
          if (sandboxed || disableScript)
              iframe.setAttribute("sandbox", disableScript ? "" : "allow-scripts");
          iframe.style.position = "fixed";
          iframe.style.border = "0";
          iframe.style.margin = "0";
          iframe.style.padding = "0";
          iframe.style.background = "#ffffff";
          iframe.style.zIndex = "1000";
          iframe.style.display = visible ? "block" : "none";
          const entry = {iframe, selector, x, y, width, height, visible: !!visible};
          iframe.addEventListener("load", () => {
              if (!Module._nkWebViews || !Module._nkWebViews.has(id))
                  return;
              let url = iframe.getAttribute("src") || "";
              let title = "";
              try {
                  if (iframe.contentWindow && iframe.contentWindow.location &&
                      iframe.contentWindow.location.href) {
                      url = iframe.contentWindow.location.href;
                  }
                  if (iframe.contentDocument && typeof iframe.contentDocument.title === "string") {
                      title = iframe.contentDocument.title;
                  }
              } catch (_) {}
              ccall("nk_web_host_webview_navigated", null, ["number", "string"], [id, url]);
              if (title)
                  ccall("nk_web_host_webview_title", null, ["number", "string"], [id, title]);
          });
          document.body.appendChild(iframe);
          Module._nkWebViews.set(id, entry);
          Module._nkWebViewSyncBounds(entry);
          if (initialUrl)
              iframe.src = initialUrl;
          return 1;
      });

EM_JS(void, nk_web_webview_destroy, (uint32_t id), {
    if (!Module._nkWebViews)
        return;
    const entry = Module._nkWebViews.get(id);
    if (!entry)
        return;
    Module._nkWebViews.delete(id);
    entry.iframe.remove();
});

EM_JS(int, nk_web_webview_show, (uint32_t id, int visible), {
    const entry = Module._nkWebViews && Module._nkWebViews.get(id);
    if (!entry)
        return 0;
    entry.visible = !!visible;
    entry.iframe.style.display = entry.visible ? "block" : "none";
    if (entry.visible && Module._nkWebViewSyncBounds)
        Module._nkWebViewSyncBounds(entry);
    return 1;
});

EM_JS(int, nk_web_webview_set_bounds,
      (uint32_t id, int32_t x, int32_t y, int32_t width, int32_t height), {
          const entry = Module._nkWebViews && Module._nkWebViews.get(id);
          if (!entry)
              return 0;
          entry.x = x;
          entry.y = y;
          entry.width = width;
          entry.height = height;
          if (Module._nkWebViewSyncBounds)
              Module._nkWebViewSyncBounds(entry);
          return 1;
      });

EM_JS(int, nk_web_webview_navigate, (uint32_t id, const char *url_ptr), {
    const entry = Module._nkWebViews && Module._nkWebViews.get(id);
    if (!entry)
        return 0;
    entry.iframe.removeAttribute("srcdoc");
    entry.iframe.src = url_ptr ? UTF8ToString(url_ptr) : "about:blank";
    return 1;
});

EM_JS(int, nk_web_webview_set_html,
      (uint32_t id, const char *html_ptr, const char *base_url_ptr), {
          const entry = Module._nkWebViews && Module._nkWebViews.get(id);
          if (!entry)
              return 0;
          const html = html_ptr ? UTF8ToString(html_ptr) : "";
          const baseUrl = base_url_ptr ? UTF8ToString(base_url_ptr) : "";
          const dq = String.fromCharCode(34);
          const escapedBase = baseUrl
              ? "<base href=" + dq + baseUrl.split("&").join("&amp;").split(dq).join("&quot;") + dq + ">"
              : "";
          const bridge = "<script>(function(){window.webkit=window.webkit||{};" +
              "window.webkit.messageHandlers=window.webkit.messageHandlers||{};" +
              "window.webkit.messageHandlers.nativekit={postMessage:function(v){" +
              "try{var t=typeof v;if(v===undefined||t===" + dq + "function" + dq +
              "||t===" + dq + "symbol" + dq + "||t===" + dq + "bigint" + dq + ")" +
              "{window.parent.postMessage({__nkWebViewId:" + id + ",__nkWebViewStatus:-1," +
              "payload:" + dq + "JavaScript message is not JSON-serializable" + dq + "}," + dq + "*" + dq + ");return;}" +
              "var s=JSON.stringify(v);if(typeof s!==" + dq + "string" + dq + ")" +
              "{window.parent.postMessage({__nkWebViewId:" + id + ",__nkWebViewStatus:-1," +
              "payload:" + dq + "JavaScript message is not JSON-serializable" + dq + "}," + dq + "*" + dq + ");return;}" +
              "window.parent.postMessage({__nkWebViewId:" + id + ",__nkWebViewStatus:0,payload:s}," + dq + "*" + dq + ");}" +
              "catch(e){window.parent.postMessage({__nkWebViewId:" + id + ",__nkWebViewStatus:-1," +
              "payload:String(e&&e.message||e)}," + dq + "*" + dq + ");}}};})();</" + "script>";
          const injection = escapedBase + bridge;
          let doc = html;
          const headMatch = /<head[^>]*>/i.exec(html);
          if (headMatch) {
              const pos = headMatch.index + headMatch[0].length;
              doc = html.slice(0, pos) + injection + html.slice(pos);
          } else {
              doc = injection + html;
          }
          entry.iframe.removeAttribute("src");
          entry.iframe.srcdoc = doc;
          return 1;
      });

EM_JS(int, nk_web_webview_go_back, (uint32_t id), {
    const entry = Module._nkWebViews && Module._nkWebViews.get(id);
    if (!entry)
        return 0;
    try {
        if (entry.iframe.contentWindow)
            entry.iframe.contentWindow.history.back();
        return 1;
    } catch (_) {
        return 0;
    }
});

EM_JS(int, nk_web_webview_go_forward, (uint32_t id), {
    const entry = Module._nkWebViews && Module._nkWebViews.get(id);
    if (!entry)
        return 0;
    try {
        if (entry.iframe.contentWindow)
            entry.iframe.contentWindow.history.forward();
        return 1;
    } catch (_) {
        return 0;
    }
});

EM_JS(int, nk_web_webview_reload, (uint32_t id), {
    const entry = Module._nkWebViews && Module._nkWebViews.get(id);
    if (!entry)
        return 0;
    if (entry.iframe.hasAttribute("srcdoc")) {
        const current = entry.iframe.srcdoc;
        entry.iframe.srcdoc = current;
        return 1;
    }
    try {
        if (entry.iframe.contentWindow && entry.iframe.contentWindow.location) {
            entry.iframe.contentWindow.location.reload();
            return 1;
        }
    } catch (_) {}
    if (entry.iframe.src) {
        entry.iframe.src = entry.iframe.src;
        return 1;
    }
    return 1;
});

EM_JS(int, nk_web_webview_stop, (uint32_t id), {
    const entry = Module._nkWebViews && Module._nkWebViews.get(id);
    if (!entry)
        return 0;
    try {
        if (entry.iframe.contentWindow)
            entry.iframe.contentWindow.stop();
        return 1;
    } catch (_) {
        return 0;
    }
});

EM_JS(int, nk_web_webview_eval, (uint32_t id, uint32_t request, const char *script_ptr), {
    const entry = Module._nkWebViews && Module._nkWebViews.get(id);
    if (!entry)
        return 0;
    const script = script_ptr ? UTF8ToString(script_ptr) : "";
    queueMicrotask(() => {
        if (!Module._nkWebViews || !Module._nkWebViews.has(id))
            return;
        try {
            const win = entry.iframe.contentWindow;
            if (!win) {
                ccall("nk_web_host_webview_eval_complete", null,
                      ["number", "number", "number", "string"],
                      [id, request, -1, "WebView contentWindow is unavailable"]);
                return;
            }
            const value = win.eval(script);
            const type = typeof value;
            if (value === undefined || type === "function" || type === "symbol" || type === "bigint") {
                ccall("nk_web_host_webview_eval_complete", null,
                      ["number", "number", "number", "string"],
                      [id, request, -1, "JavaScript result is not JSON-serializable"]);
                return;
            }
            const json = JSON.stringify(value);
            if (typeof json !== "string") {
                ccall("nk_web_host_webview_eval_complete", null,
                      ["number", "number", "number", "string"],
                      [id, request, -1, "JavaScript result is not JSON-serializable"]);
                return;
            }
            ccall("nk_web_host_webview_eval_complete", null,
                  ["number", "number", "number", "string"], [id, request, 0, json]);
        } catch (error) {
            ccall("nk_web_host_webview_eval_complete", null,
                  ["number", "number", "number", "string"],
                  [id, request, -1, String((error && error.message) || error)]);
        }
    });
    return 1;
});
// clang-format on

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
        return nk_web_tell_page("nkOnCursor", cursor) != 0;
    nk_web_set_canvas_cursor(selector, cursor);
    return true;
}

bool open_url(const char *url) noexcept {
    if (headless())
        return false;
    return url && nk_web_open_url(url) != 0;
}

void configure_text_input(const char *selector, uint32_t route,
                          const TextInputConfig &config) noexcept {
    if (headless()) {
        if (auto *state = state_for_route(route))
            state->text_input_active = config.active;
        return;
    }
    nk_web_configure_text_input(
        selector, static_cast<int>(route), config.active ? 1 : 0, static_cast<int>(config.flags),
        static_cast<int>(config.input_type), static_cast<int>(config.action), config.text,
        static_cast<int>(config.text_start), static_cast<int>(config.document_length),
        static_cast<int>(config.selection_start), static_cast<int>(config.selection_end),
        config.composition_start == NK_TEXT_POSITION_NONE
            ? -1
            : static_cast<int>(config.composition_start),
        config.composition_end == NK_TEXT_POSITION_NONE ? -1
                                                        : static_cast<int>(config.composition_end),
        config.cursor_x, config.cursor_y, config.cursor_width, config.cursor_height);
}

void set_accessibility_tree(const char *selector, uint32_t route, nk_handle surface, int32_t width,
                            int32_t height, bool visible, nk_accessibility_node_id focus,
                            bool reset, const std::vector<AccessibilityNodeView> &nodes,
                            const std::vector<AccessibilityOrder> &order,
                            const std::vector<nk_accessibility_node_id> *removed,
                            const WebAccessibilityActionSpec *actions,
                            uint32_t action_count) noexcept {
    if (headless())
        return;
    nk_web_set_accessibility_tree(selector, static_cast<int>(route), static_cast<double>(surface),
                                  width, height, visible, focus, reset, nodes.data(), nodes.size(),
                                  order.data(), order.size(), removed ? removed->data() : nullptr,
                                  removed ? removed->size() : 0, actions, reset ? action_count : 0);
}

void clear_accessibility_tree(nk_handle surface) noexcept {
    if (headless())
        return;
    nk_web_clear_accessibility_tree(static_cast<double>(surface));
}

void set_accessibility_visible(nk_handle surface, bool visible) noexcept {
    if (headless())
        return;
    nk_web_set_accessibility_visible(static_cast<double>(surface), visible ? 1 : 0);
}

bool set_clipboard_text(const char *text) noexcept {
    if (headless())
        return text && nk_web_tell_page("nkOnClipboard", text) != 0;
    return text && nk_web_set_clipboard_text(text) != 0;
}

bool set_clipboard_resources(const char *uris) noexcept {
    if (headless())
        return false;
    return uris && nk_web_set_clipboard_resources(uris) != 0;
}

bool set_clipboard_image(uint32_t width, uint32_t height, const uint8_t *pixels,
                         uint32_t pixel_bytes) noexcept {
    if (headless())
        return false;
    return pixels && nk_web_set_clipboard_image(width, height, pixels, pixel_bytes) != 0;
}

bool read_clipboard_text(nk_request_id request) noexcept {
    if (headless())
        return false;
    nk_web_read_clipboard_text(static_cast<double>(request));
    return true;
}

bool read_clipboard_resources(nk_request_id request) noexcept {
    if (headless())
        return false;
    nk_web_read_clipboard_resources(static_cast<double>(request));
    return true;
}

bool read_clipboard_image(nk_request_id request) noexcept {
    if (headless())
        return false;
    nk_web_read_clipboard_image(static_cast<double>(request), NK_CLIPBOARD_IMAGE_MAX_DIMENSION,
                                NK_CLIPBOARD_IMAGE_MAX_PIXELS);
    return true;
}

bool share(const char *title, const char *text, const char *uris) noexcept {
    if (headless())
        return false;
    return title && text && uris && nk_web_share(title, text, uris) != 0;
}

bool pick_resources(const char *selector, uint32_t route, nk_request_id request, uint32_t kind,
                    bool multiple, const char *title, const char *accept,
                    const char *suggested_name) noexcept {
    if (headless())
        return false;
    if (!title || !accept || !suggested_name || request == NK_INVALID_REQUEST_ID)
        return false;
    nk_web_pick_resources(selector, static_cast<int>(route), static_cast<double>(request),
                          static_cast<int>(kind), multiple ? 1 : 0, title, accept, suggested_name,
                          NK_OK, NK_ERROR_UNSUPPORTED, NK_ERROR_UNKNOWN, NK_DIALOG_OPEN_RESOURCE,
                          NK_DIALOG_SAVE_RESOURCE, NK_DIALOG_SELECT_RESOURCE_DIRECTORY);
    return true;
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

bool poll_gamepads() noexcept {
    static int g_web_gamepads_active = -1;
    if (g_web_gamepads_active < 0)
        nk_web_init_gamepad_listeners(&g_web_gamepads_active);
    if (g_web_gamepads_active <= 0)
        return false;
    return nk_web_poll_gamepads() != 0;
}

bool fetch_resource(const char *uri, nk_request_id request) noexcept {
    if (!uri || request == NK_INVALID_REQUEST_ID)
        return false;
    nk_web_fetch_resource(uri, static_cast<double>(request));
    return true;
}

bool cancel_resource_fetch(nk_request_id request) noexcept {
    return nk_web_cancel_resource(static_cast<double>(request)) != 0;
}

bool has_resource_handle(const char *uri) noexcept {
    return uri && nk_web_has_resource_handle(uri) != 0;
}

bool write_resource(const char *uri, const void *data, uint32_t size) noexcept {
    if (headless())
        return false;
    if (!uri || (size && !data))
        return false;
    return nk_web_write_resource(uri, data, size) != 0;
}

bool commit_resource(const char *uri, const void *data, uint32_t size,
                     nk_request_id request) noexcept {
    if (headless())
        return false;
    return uri && (!size || data) && request != NK_INVALID_REQUEST_ID &&
           nk_web_commit_resource(uri, data, size, static_cast<double>(request)) != 0;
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

bool device_orientation_supported() noexcept {
    return nk_web_device_orientation_supported() != 0;
}

nk_orientation device_orientation() noexcept {
    return static_cast<nk_orientation>(nk_web_get_device_orientation(
        NK_ORIENTATION_UNKNOWN, NK_ORIENTATION_PORTRAIT, NK_ORIENTATION_PORTRAIT_UPSIDE_DOWN,
        NK_ORIENTATION_LANDSCAPE_LEFT, NK_ORIENTATION_LANDSCAPE_RIGHT, NK_ORIENTATION_FACE_UP,
        NK_ORIENTATION_FACE_DOWN));
}

bool request_device_orientation(nk_request_id request) noexcept {
    if (!nk_web_request_device_orientation(
            static_cast<double>(request), NK_OK, NK_ERROR_UNSUPPORTED, NK_ERROR_UNKNOWN,
            NK_ORIENTATION_PORTRAIT, NK_ORIENTATION_PORTRAIT_UPSIDE_DOWN,
            NK_ORIENTATION_LANDSCAPE_LEFT, NK_ORIENTATION_LANDSCAPE_RIGHT, NK_ORIENTATION_FACE_UP,
            NK_ORIENTATION_FACE_DOWN))
        return false;
    nk::web_host_hooks::remove_device_orientation = []() noexcept {
        nk_web_remove_device_orientation_callback();
    };
    device_orientation_callback_installed = true;
    return true;
}

bool display_orientation_supported() noexcept {
    return nk_web_display_orientation_supported() != 0;
}

nk_orientation display_orientation() noexcept {
    return static_cast<nk_orientation>(nk_web_get_display_orientation(
        NK_ORIENTATION_UNKNOWN, NK_ORIENTATION_PORTRAIT, NK_ORIENTATION_PORTRAIT_UPSIDE_DOWN,
        NK_ORIENTATION_LANDSCAPE_LEFT, NK_ORIENTATION_LANDSCAPE_RIGHT));
}

nk_result copy_locale(char *buffer, uint32_t *inout_size) noexcept {
    if (!inout_size)
        return NK_ERROR_INVALID_ARGUMENT;
    const auto capacity = *inout_size;
    const auto js_capacity = std::min<uint32_t>(capacity, std::numeric_limits<int>::max());
    const auto result = nk_web_copy_locale(buffer, static_cast<int>(js_capacity));
    if (result <= 0)
        return NK_ERROR_UNSUPPORTED;
    *inout_size = static_cast<uint32_t>(result);
    return buffer && capacity >= *inout_size ? NK_OK : NK_ERROR_BUFFER_TOO_SMALL;
}

nk_result copy_user_agent(char *buffer, uint32_t *inout_size) noexcept {
    if (!inout_size)
        return NK_ERROR_INVALID_ARGUMENT;
    const auto capacity = *inout_size;
    const auto js_capacity = std::min<uint32_t>(capacity, std::numeric_limits<int>::max());
    const auto result = nk_web_copy_user_agent(buffer, static_cast<int>(js_capacity));
    if (result <= 0)
        return NK_ERROR_UNSUPPORTED;
    *inout_size = static_cast<uint32_t>(result);
    return buffer && capacity >= *inout_size ? NK_OK : NK_ERROR_BUFFER_TOO_SMALL;
}

bool appearance_supported() noexcept {
    return nk_web_get_appearance_flags(k_appearance_supported, k_appearance_dark,
                                       k_appearance_high_contrast) != 0;
}

bool get_appearance(nk_system_appearance *out_appearance) noexcept {
    if (!out_appearance)
        return false;
    const auto flags = nk_web_get_appearance_flags(k_appearance_supported, k_appearance_dark,
                                                   k_appearance_high_contrast);
    if (!flags)
        return false;
    out_appearance->color_scheme =
        (flags & k_appearance_dark) ? NK_COLOR_SCHEME_DARK : NK_COLOR_SCHEME_LIGHT;
    out_appearance->high_contrast = (flags & k_appearance_high_contrast) ? 1u : 0u;
    out_appearance->text_scale = static_cast<float>(nk_web_get_text_scale());
    return true;
}

bool notification_supported() noexcept {
    return nk_web_notification_supported() != 0;
}

bool gamepad_supported() noexcept {
    return nk_web_gamepad_supported() != 0;
}

bool sensors_supported() noexcept {
    return nk_web_sensor_supported() != 0;
}

bool start_sensor(nk_sensor sensor, nk_sensor_type type, std::uint64_t interval_ns,
                  std::uint64_t latency_ns) noexcept {
    return nk_web_start_sensor(static_cast<double>(sensor), static_cast<int>(type),
                               static_cast<double>(interval_ns),
                               static_cast<double>(latency_ns)) != 0;
}

bool stop_sensor(nk_sensor sensor) noexcept {
    return nk_web_stop_sensor(static_cast<double>(sensor)) != 0;
}

void stop_all_sensors() noexcept {
    nk_web_stop_all_sensors();
}

bool request_sensor_permission(nk_request_id request) noexcept {
    return nk_web_request_sensor_permission(static_cast<double>(request), NK_OK,
                                            NK_ERROR_UNSUPPORTED, NK_ERROR_UNKNOWN) != 0;
}

bool haptics_supported() noexcept {
    return nk_web_haptics_supported() != 0;
}

bool vibrate(std::uint32_t period_ms, std::uint32_t duration_ms, float intensity) noexcept {
    return nk_web_vibrate(static_cast<int>(period_ms), static_cast<int>(duration_ms), intensity) !=
           0;
}

bool stop_vibration() noexcept {
    return nk_web_stop_vibration() != 0;
}

bool gamepad_rumble(std::int32_t index, float low, float high, std::uint32_t duration_ms) noexcept {
    return nk_web_gamepad_rumble(static_cast<int>(index), low, high,
                                 static_cast<int>(duration_ms)) != 0;
}

bool stop_gamepad_rumble(std::int32_t index) noexcept {
    return nk_web_stop_gamepad_rumble(static_cast<int>(index)) != 0;
}

bool keep_awake_supported() noexcept {
    return nk_web_keep_awake_supported() != 0;
}

bool keep_awake_apply(bool enabled) noexcept {
    if (headless())
        return false;
    return nk_web_keep_awake_apply(enabled ? 1 : 0) != 0;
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
        emscripten_set_webglcontextlost_callback(selector, state_ptr, EM_TRUE, context_callback);
        emscripten_set_webglcontextrestored_callback(selector, state_ptr, EM_TRUE, context_callback);
        nk_web_install_worker_input(static_cast<int>(route));
        return true;
    }
    if (!resize_callback_installed) {
        emscripten_set_resize_callback(EMSCRIPTEN_EVENT_TARGET_WINDOW, nullptr, EM_TRUE,
                                       resize_callback);
        resize_callback_installed = true;
    }
    state_ptr->observes_size = nk_web_observe_canvas_size(selector, route) != 0;
    nk_web_track_pointer(selector);
    emscripten_set_mousedown_callback(selector, state_ptr, EM_TRUE, mouse_callback);
    emscripten_set_mouseup_callback(selector, state_ptr, EM_TRUE, mouse_callback);
    emscripten_set_mousemove_callback(selector, state_ptr, EM_TRUE, mouse_callback);
    emscripten_set_mouseenter_callback(selector, state_ptr, EM_TRUE, mouse_callback);
    emscripten_set_mouseleave_callback(selector, state_ptr, EM_TRUE, mouse_callback);
    nk_web_install_wheel_handler(selector, static_cast<int>(route));
    if (!nk_web_install_pointer_touch_handlers(selector, route, NK_TOUCH_TOOL_FINGER,
                                               NK_TOUCH_TOOL_STYLUS, NK_MOD_SHIFT, NK_MOD_CONTROL,
                                               NK_MOD_ALT, NK_MOD_SUPER)) {
        emscripten_set_touchstart_callback(selector, state_ptr, EM_TRUE, touch_callback);
        emscripten_set_touchend_callback(selector, state_ptr, EM_TRUE, touch_callback);
        emscripten_set_touchmove_callback(selector, state_ptr, EM_TRUE, touch_callback);
        emscripten_set_touchcancel_callback(selector, state_ptr, EM_TRUE, touch_callback);
    }
    emscripten_set_keydown_callback(selector, state_ptr, EM_TRUE, key_callback);
    emscripten_set_keyup_callback(selector, state_ptr, EM_TRUE, key_callback);
    emscripten_set_keypress_callback(selector, state_ptr, EM_TRUE, key_callback);
    // Surface/IME DOM handoffs remain inside the same native window. One
    // non-capturing listener reports actual window focus to every live surface.
    if (!focus_callback_installed) {
        emscripten_set_focus_callback(EMSCRIPTEN_EVENT_TARGET_WINDOW, nullptr, EM_FALSE,
                                      focus_callback);
        emscripten_set_blur_callback(EMSCRIPTEN_EVENT_TARGET_WINDOW, nullptr, EM_FALSE,
                                     focus_callback);
        focus_callback_installed = true;
    }
    emscripten_set_webglcontextlost_callback(selector, state_ptr, EM_TRUE, context_callback);
    emscripten_set_webglcontextrestored_callback(selector, state_ptr, EM_TRUE, context_callback);
    emscripten_set_pointerlockchange_callback(selector, state_ptr, EM_TRUE, pointer_lock_callback);
    if (callbacks.display_orientation && !orientation_callback_installed) {
        orientation_callback_installed =
            nk_web_install_display_orientation_callback(
                NK_ORIENTATION_UNKNOWN, NK_ORIENTATION_PORTRAIT,
                NK_ORIENTATION_PORTRAIT_UPSIDE_DOWN, NK_ORIENTATION_LANDSCAPE_LEFT,
                NK_ORIENTATION_LANDSCAPE_RIGHT) != 0;
    }
    nk_web_install_lifecycle_handlers();
    return true;
}

void set_drop_handlers(const char *selector, uint32_t route, bool enabled) noexcept {
    if (headless())
        return;
    if (!selector || !*selector)
        return;
    nk::web_host_hooks::remove_drop_handlers = [](const char *target) noexcept {
        nk_web_remove_drop_handlers(target);
    };
    if (enabled)
        nk_web_install_drop_handlers(selector, static_cast<int>(route));
    else
        nk_web_remove_drop_handlers(selector);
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
    emscripten_set_mousedown_callback(target, state, EM_TRUE, nullptr);
    emscripten_set_mouseup_callback(target, state, EM_TRUE, nullptr);
    emscripten_set_mousemove_callback(target, state, EM_TRUE, nullptr);
    emscripten_set_mouseenter_callback(target, state, EM_TRUE, nullptr);
    emscripten_set_mouseleave_callback(target, state, EM_TRUE, nullptr);
    nk_web_remove_wheel_handler(target);
    nk_web_remove_pointer_touch_handlers(target);
    emscripten_set_touchstart_callback(target, state, EM_TRUE, nullptr);
    emscripten_set_touchend_callback(target, state, EM_TRUE, nullptr);
    emscripten_set_touchmove_callback(target, state, EM_TRUE, nullptr);
    emscripten_set_touchcancel_callback(target, state, EM_TRUE, nullptr);
    emscripten_set_keydown_callback(target, state, EM_TRUE, nullptr);
    emscripten_set_keyup_callback(target, state, EM_TRUE, nullptr);
    emscripten_set_keypress_callback(target, state, EM_TRUE, nullptr);
    emscripten_set_webglcontextlost_callback(target, state, EM_TRUE, nullptr);
    emscripten_set_webglcontextrestored_callback(target, state, EM_TRUE, nullptr);
    emscripten_set_pointerlockchange_callback(target, state, EM_TRUE, nullptr);
    nk_web_observe_canvas_size(target, 0);
    if (nk::web_host_hooks::remove_drop_handlers)
        nk::web_host_hooks::remove_drop_handlers(target);
    host_states_by_selector.erase(state->selector);
    host_states.erase(found);
    if (host_states.empty()) {
        if (focus_callback_installed) {
            emscripten_set_focus_callback(EMSCRIPTEN_EVENT_TARGET_WINDOW, nullptr, EM_FALSE,
                                          nullptr);
            emscripten_set_blur_callback(EMSCRIPTEN_EVENT_TARGET_WINDOW, nullptr, EM_FALSE,
                                         nullptr);
            focus_callback_installed = false;
        }
        if (resize_callback_installed) {
            emscripten_set_resize_callback(EMSCRIPTEN_EVENT_TARGET_WINDOW, nullptr, EM_TRUE,
                                           nullptr);
            resize_callback_installed = false;
        }
        if (orientation_callback_installed) {
            nk_web_remove_display_orientation_callback();
            orientation_callback_installed = false;
        }
        if (device_orientation_callback_installed) {
            if (nk::web_host_hooks::remove_device_orientation)
                nk::web_host_hooks::remove_device_orientation();
            device_orientation_callback_installed = false;
        }
    }
}

void remove_callbacks() noexcept {
    while (!host_states.empty()) {
        const auto route = host_states.begin()->first;
        remove_callbacks(nullptr, route);
    }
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

bool webview_create(uint32_t id, const char *selector, int32_t x, int32_t y, int32_t width,
                    int32_t height, bool visible, nk_webview_flags flags,
                    const char *initial_url) noexcept {
    if (headless())
        return false;
    return nk_web_webview_create(id, selector ? selector : "", x, y, width, height, visible ? 1 : 0,
                                 flags, initial_url ? initial_url : "") != 0;
}

void webview_destroy(uint32_t id) noexcept {
    nk_web_webview_destroy(id);
}

bool webview_show(uint32_t id, bool visible) noexcept {
    return nk_web_webview_show(id, visible ? 1 : 0) != 0;
}

bool webview_set_bounds(uint32_t id, int32_t x, int32_t y, int32_t width, int32_t height) noexcept {
    return nk_web_webview_set_bounds(id, x, y, width, height) != 0;
}

bool webview_navigate(uint32_t id, const char *url) noexcept {
    return nk_web_webview_navigate(id, url ? url : "") != 0;
}

bool webview_set_html(uint32_t id, const char *html, const char *base_url) noexcept {
    return nk_web_webview_set_html(id, html ? html : "", base_url ? base_url : "") != 0;
}

bool webview_go_back(uint32_t id) noexcept {
    return nk_web_webview_go_back(id) != 0;
}

bool webview_go_forward(uint32_t id) noexcept {
    return nk_web_webview_go_forward(id) != 0;
}

bool webview_reload(uint32_t id) noexcept {
    return nk_web_webview_reload(id) != 0;
}

bool webview_stop(uint32_t id) noexcept {
    return nk_web_webview_stop(id) != 0;
}

bool webview_eval(uint32_t id, uint32_t request, const char *script) noexcept {
    return nk_web_webview_eval(id, request, script ? script : "") != 0;
}

} // namespace nk::web
