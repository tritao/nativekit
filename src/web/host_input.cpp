#include "web/host_internal.h"

#include "core/clipboard_image.hpp"
#include "core/event_queue.hpp"
#include "core/runtime.hpp"
#include "core/resource_events.hpp"
#include "nativekit_system.h"

#include <emscripten/emscripten.h>
#include <emscripten/html5.h>

#include <cstring>
#include <utility>

// Input comes from two places: DOM listeners on the page, and Module.nkInput when the host runs in
// a worker. Both only translate their event into the arguments of a dispatch function below; the
// dispatch functions alone build host events and call the application, so the two cannot drift
// apart.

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

// clang-format off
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
// clang-format on

// clang-format off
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
              input.addEventListener("keydown", event => {
                  const keyBridge = Module["__nkWebKey"];
                  if (!keyBridge || !input._nkActive || event.isComposing || event.keyCode === 229)
                      return;
                  input._nkIgnoreInput = false;
                  const shortcut = event.ctrlKey || event.metaKey;
                  // Let the browser deliver clipboard data in the trusted paste event.
                  if (keyBridge["isPasteShortcut"](event))
                      return;
                  keyBridge["emit"](input._nkRoute || 0, event, true);
                  const editing = ["Backspace", "Delete", "Enter", "Tab", "Escape", "ArrowLeft",
                                   "ArrowRight", "ArrowUp", "ArrowDown", "Home", "End",
                                   "PageUp", "PageDown"].includes(event.key);
                  // Function keys run application commands, not the browser's (F5 would reload the page).
                  if (shortcut || editing || keyBridge["isContextMenu"](event) ||
                      keyBridge["isFunctionKey"](event.key))
                      event.preventDefault();
              });
              input.addEventListener("keyup", event => {
                  const keyBridge = Module["__nkWebKey"];
                  if (!keyBridge || event.isComposing || event.keyCode === 229)
                      return;
                  keyBridge["emit"](input._nkRoute || 0, event, false);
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
// clang-format on

// clang-format off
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
// clang-format on

using namespace nk::web::detail;

namespace {

bool focus_callback_installed = false;

// ---- Normalized dispatch, shared by DOM and worker input.

static_assert(NK_MOD_SHIFT == 1u << 0 && NK_MOD_CONTROL == 1u << 1 && NK_MOD_ALT == 1u << 2 &&
                  NK_MOD_SUPER == 1u << 3,
              "the JavaScript of the host and of worker pages sends these modifier bits");

void dispatch_key(HostState *state, nk::web::KeyEventType type, uint32_t key_code,
                  uint32_t location, uint32_t char_code, uint32_t key_modifiers, bool repeat) {
    if (!state || !state->callbacks.key)
        return;
    nk::web::KeyEvent key{};
    key.type = type;
    key.key_code = key_code;
    key.location = location;
    key.char_code = char_code;
    key.modifiers = key_modifiers;
    key.repeat = repeat;
    state->callbacks.key(key, state->user_data);
}

void dispatch_pointer(HostState *state, const nk::web::PointerEvent &pointer) {
    if (state && state->callbacks.pointer)
        state->callbacks.pointer(pointer, state->user_data);
}

void dispatch_pointer(HostState *state, nk::web::PointerEventType type, int button, int buttons,
                      uint32_t pointer_modifiers, double x, double y) {
    nk::web::PointerEvent pointer{};
    pointer.type = type;
    pointer.button = button;
    pointer.buttons = buttons;
    pointer.modifiers = pointer_modifiers;
    pointer.x = x;
    pointer.y = y;
    dispatch_pointer(state, pointer);
}

void dispatch_wheel(HostState *state, double x, double y, double dx, double dy, int delta_mode,
                    uint32_t wheel_modifiers) {
    nk::web::PointerEvent pointer{};
    pointer.type = nk::web::PointerEventType::wheel;
    pointer.modifiers = wheel_modifiers;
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
    dispatch_pointer(state, pointer);
}

void dispatch_touch(HostState *state, const nk::web::TouchEvent &touch) {
    if (state && state->callbacks.touch)
        state->callbacks.touch(touch, state->user_data);
}

void dispatch_focus(HostState *state, bool focused) {
    if (state && state->callbacks.focus)
        state->callbacks.focus(focused, state->user_data);
}

void dispatch_text_input(HostState *state, nk::web::TextInputEventType type, const char *text,
                         int selection_start, int selection_end) {
    if (!state || !state->callbacks.text_input)
        return;
    nk::web::TextInputEvent event{};
    event.type = type;
    event.text = text;
    event.selection_start = selection_start < 0 ? 0u : static_cast<uint32_t>(selection_start);
    event.selection_end = selection_end < 0 ? 0u : static_cast<uint32_t>(selection_end);
    state->callbacks.text_input(event, state->user_data);
}

// ---- DOM adapters.

template <typename Event> uint32_t modifiers(const Event &event) {
    return (event.shiftKey ? NK_MOD_SHIFT : 0u) | (event.ctrlKey ? NK_MOD_CONTROL : 0u) |
           (event.altKey ? NK_MOD_ALT : 0u) | (event.metaKey ? NK_MOD_SUPER : 0u);
}

EM_BOOL key_callback(int event_type, const EmscriptenKeyboardEvent *event, void *user_data) {
    auto *state = static_cast<HostState *>(user_data);
    if (!state || !event || !state->callbacks.key)
        return EM_FALSE;
    const auto type = event_type == EMSCRIPTEN_EVENT_KEYPRESS ? nk::web::KeyEventType::character
                      : event_type == EMSCRIPTEN_EVENT_KEYUP  ? nk::web::KeyEventType::up
                                                              : nk::web::KeyEventType::down;
    dispatch_key(state, type, event->keyCode, event->location, event->charCode, modifiers(*event),
                 event->repeat != 0);
    // Printable keys on the canvas still need a keypress while a queued click
    // or Tab is handing focus to the platform editor.
    if (event_type == EMSCRIPTEN_EVENT_KEYDOWN && !event->ctrlKey && !event->metaKey &&
        event->key[0] &&
        (event->key[1] == '\0' || (static_cast<unsigned char>(event->key[0]) & 0x80)))
        return EM_FALSE;
    return EM_TRUE;
}

EM_BOOL mouse_callback(int event_type, const EmscriptenMouseEvent *event, void *user_data) {
    auto *state = static_cast<HostState *>(user_data);
    if (!state || !event || !state->callbacks.pointer)
        return EM_FALSE;
    const auto type = event_type == EMSCRIPTEN_EVENT_MOUSEDOWN    ? nk::web::PointerEventType::down
                      : event_type == EMSCRIPTEN_EVENT_MOUSEUP    ? nk::web::PointerEventType::up
                      : event_type == EMSCRIPTEN_EVENT_MOUSEENTER ? nk::web::PointerEventType::enter
                      : event_type == EMSCRIPTEN_EVENT_MOUSELEAVE ? nk::web::PointerEventType::leave
                                                                  : nk::web::PointerEventType::move;
    dispatch_pointer(state, type, event->button, event->buttons, modifiers(*event), event->targetX,
                     event->targetY);
    // Let the browser focus the canvas on press, before the queued pointer
    // event has been routed to a widget.
    return event_type != EMSCRIPTEN_EVENT_MOUSEDOWN;
}

EM_BOOL touch_callback(int event_type, const EmscriptenTouchEvent *event, void *user_data) {
    auto *state = static_cast<HostState *>(user_data);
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
        dispatch_touch(state, touch);
    }
    return EM_TRUE;
}

// Focus of the window, not of one surface, so every surface hears it.
EM_BOOL focus_callback(int event_type, const EmscriptenFocusEvent *, void *) {
    for (const auto &[route, state] : host_states) {
        (void)route;
        dispatch_focus(state.get(), event_type == EMSCRIPTEN_EVENT_FOCUS);
    }
    return EM_TRUE;
}

} // namespace

// Shared keyboard forwarding helpers for sibling DOM hosts (IME input and accessibility tree).
// Property names are quoted so Closure Compiler preserves them across EM_JS blocks.
// clang-format off
EM_JS(void, nk_web_install_key_bridge, (), {
    if (Module["__nkWebKey"])
        return;
    // A dollar sign is only portable inside a string here, so the pattern is not a literal.
    const functionKeyPattern = new RegExp("^F[0-9]{1,2}" + String.fromCharCode(36));
    const emit = (route, event, down) => {
        const modifiers = (event.shiftKey ? 1 : 0) | (event.ctrlKey ? 2 : 0) |
                          (event.altKey ? 4 : 0) | (event.metaKey ? 8 : 0);
        ccall("nk_web_host_text_input_key", null,
              ["number", "number", "number", "number", "number", "number"],
              [route || 0, event.keyCode, event.location, modifiers,
               event.repeat ? 1 : 0, down ? 1 : 0]);
    };
    const isFunctionKey = key => functionKeyPattern.test(key);
    const isContextMenu = event =>
        event.key === "ContextMenu" || (event.key === "F10" && event.shiftKey);
    const isPasteShortcut = event =>
        (event.ctrlKey || event.metaKey) && !event.altKey && event.key.toLowerCase() === "v";
    Module["__nkWebKey"] = {
        "emit": emit,
        "isFunctionKey": isFunctionKey,
        "isContextMenu": isContextMenu,
        "isPasteShortcut": isPasteShortcut
    };
});
// clang-format on

namespace nk::web::detail {

void install_input_handlers(HostState &state, const char *selector) noexcept {
    nk_web_install_key_bridge();
    emscripten_set_mousedown_callback(selector, &state, EM_TRUE, mouse_callback);
    emscripten_set_mouseup_callback(selector, &state, EM_TRUE, mouse_callback);
    emscripten_set_mousemove_callback(selector, &state, EM_TRUE, mouse_callback);
    emscripten_set_mouseenter_callback(selector, &state, EM_TRUE, mouse_callback);
    emscripten_set_mouseleave_callback(selector, &state, EM_TRUE, mouse_callback);
    nk_web_install_wheel_handler(selector, static_cast<int>(state.route));
    if (!nk_web_install_pointer_touch_handlers(selector, state.route, NK_TOUCH_TOOL_FINGER,
                                               NK_TOUCH_TOOL_STYLUS, NK_MOD_SHIFT, NK_MOD_CONTROL,
                                               NK_MOD_ALT, NK_MOD_SUPER)) {
        emscripten_set_touchstart_callback(selector, &state, EM_TRUE, touch_callback);
        emscripten_set_touchend_callback(selector, &state, EM_TRUE, touch_callback);
        emscripten_set_touchmove_callback(selector, &state, EM_TRUE, touch_callback);
        emscripten_set_touchcancel_callback(selector, &state, EM_TRUE, touch_callback);
    }
    emscripten_set_keydown_callback(selector, &state, EM_TRUE, key_callback);
    emscripten_set_keyup_callback(selector, &state, EM_TRUE, key_callback);
    emscripten_set_keypress_callback(selector, &state, EM_TRUE, key_callback);
    // Surface/IME DOM handoffs remain inside the same native window. One
    // non-capturing listener reports actual window focus to every live surface.
    if (!focus_callback_installed) {
        emscripten_set_focus_callback(EMSCRIPTEN_EVENT_TARGET_WINDOW, nullptr, EM_FALSE,
                                      focus_callback);
        emscripten_set_blur_callback(EMSCRIPTEN_EVENT_TARGET_WINDOW, nullptr, EM_FALSE,
                                     focus_callback);
        focus_callback_installed = true;
    }
}

void remove_input_handlers(HostState &state, const char *target) noexcept {
    emscripten_set_mousedown_callback(target, &state, EM_TRUE, nullptr);
    emscripten_set_mouseup_callback(target, &state, EM_TRUE, nullptr);
    emscripten_set_mousemove_callback(target, &state, EM_TRUE, nullptr);
    emscripten_set_mouseenter_callback(target, &state, EM_TRUE, nullptr);
    emscripten_set_mouseleave_callback(target, &state, EM_TRUE, nullptr);
    nk_web_remove_wheel_handler(target);
    nk_web_remove_pointer_touch_handlers(target);
    emscripten_set_touchstart_callback(target, &state, EM_TRUE, nullptr);
    emscripten_set_touchend_callback(target, &state, EM_TRUE, nullptr);
    emscripten_set_touchmove_callback(target, &state, EM_TRUE, nullptr);
    emscripten_set_touchcancel_callback(target, &state, EM_TRUE, nullptr);
    emscripten_set_keydown_callback(target, &state, EM_TRUE, nullptr);
    emscripten_set_keyup_callback(target, &state, EM_TRUE, nullptr);
    emscripten_set_keypress_callback(target, &state, EM_TRUE, nullptr);
}

void remove_input_window_handlers() noexcept {
    if (!focus_callback_installed)
        return;
    emscripten_set_focus_callback(EMSCRIPTEN_EVENT_TARGET_WINDOW, nullptr, EM_FALSE, nullptr);
    emscripten_set_blur_callback(EMSCRIPTEN_EVENT_TARGET_WINDOW, nullptr, EM_FALSE, nullptr);
    focus_callback_installed = false;
}

void install_worker_input(uint32_t route) noexcept {
    nk_web_install_worker_input(static_cast<int>(route));
}

} // namespace nk::web::detail

// ---- Called by the DOM listeners above.

extern "C" EMSCRIPTEN_KEEPALIVE void
nk_web_dispatch_pointer_touch(uint32_t route, uint32_t pointer_id, int action, int tool,
                              uint32_t mods, double x, double y, float pressure, float tilt_x,
                              float tilt_y) {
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
    dispatch_touch(state_for_route(route), touch);
}

extern "C" EMSCRIPTEN_KEEPALIVE void nk_web_host_text_input_event(uint32_t route, int type,
                                                                  const char *text,
                                                                  int selection_start,
                                                                  int selection_end) {
    dispatch_text_input(state_for_route(route), static_cast<nk::web::TextInputEventType>(type),
                        text, selection_start, selection_end);
}

// Keys pressed while the focused text input has them (see emitKey above), and the keys of a
// worker's page; text itself arrives as input events.
extern "C" EMSCRIPTEN_KEEPALIVE void nk_web_host_text_input_key(uint32_t route, int key_code,
                                                                int location,
                                                                uint32_t key_modifiers, int repeat,
                                                                int down) {
    dispatch_key(state_for_route(route),
                 down ? nk::web::KeyEventType::down : nk::web::KeyEventType::up,
                 static_cast<uint32_t>(key_code), static_cast<uint32_t>(location), 0, key_modifiers,
                 repeat != 0);
}

// Also the worker's wheel.
extern "C" EMSCRIPTEN_KEEPALIVE void nk_web_host_wheel(uint32_t route, double x, double y,
                                                       double dx, double dy, int delta_mode,
                                                       uint32_t mods) {
    dispatch_wheel(state_for_route(route), x, y, dx, dy, delta_mode, mods);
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

extern "C" EMSCRIPTEN_KEEPALIVE void nk_web_inject_pointer(uint32_t route, int type, double x, double y, int button,
                                                          int buttons, uint32_t mods) {
    const auto event_type = type == 1   ? nk::web::PointerEventType::down
                            : type == 2 ? nk::web::PointerEventType::up
                            : type == 3 ? nk::web::PointerEventType::enter
                            : type == 4 ? nk::web::PointerEventType::leave
                                        : nk::web::PointerEventType::move;
    dispatch_pointer(state_for_route(route), event_type, button, buttons, mods, x, y);
}

extern "C" EMSCRIPTEN_KEEPALIVE void nk_web_inject_key(uint32_t route, int down, int key_code, int location,
                                                      uint32_t mods, int repeat) {
    nk_web_host_text_input_key(route, key_code, location, mods, repeat, down);
}

// Typed or pasted text: a commit to the focused text field, else one character event for each code
// point.
extern "C" EMSCRIPTEN_KEEPALIVE void nk_web_inject_text(uint32_t route, const char *text) {
    auto *state = state_for_route(route);
    if (!state || !text)
        return;
    if (state->text_input_active) {
        dispatch_text_input(state, nk::web::TextInputEventType::commit, text, 0, 0);
        return;
    }
    const auto *bytes = reinterpret_cast<const unsigned char *>(text);
    while (*bytes) {
        uint32_t code = *bytes++;
        const int extra = code >= 0xf0 ? 3 : code >= 0xe0 ? 2 : code >= 0xc0 ? 1 : 0;
        if (extra)
            code &= 0x3fu >> extra;
        for (int index = 0; index < extra && (*bytes & 0xc0) == 0x80; ++index)
            code = (code << 6) | (*bytes++ & 0x3fu);
        dispatch_key(state, nk::web::KeyEventType::character, 0, 0, code, 0, false);
    }
}

extern "C" EMSCRIPTEN_KEEPALIVE void nk_web_inject_focus(uint32_t route, int focused) {
    dispatch_focus(state_for_route(route), focused != 0);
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

namespace nk::web {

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

bool set_clipboard_text(const char *text) noexcept {
    if (headless())
        return text && tell_page("nkOnClipboard", text);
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

} // namespace nk::web
