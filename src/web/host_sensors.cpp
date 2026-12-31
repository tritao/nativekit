#include "web/host_internal.h"

#include "nativekit_system.h"

#include <emscripten/emscripten.h>

#include <algorithm>
#include <limits>

// clang-format off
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
// clang-format on

using namespace nk::web::detail;

namespace {

bool device_orientation_callback_installed = false;
bool orientation_callback_installed = false;

constexpr int k_appearance_supported = 1;
constexpr int k_appearance_dark = 1 << 1;
constexpr int k_appearance_high_contrast = 1 << 2;

} // namespace

namespace nk::web::detail {

void install_orientation_handlers(const HostCallbacks &callbacks) noexcept {
    if (callbacks.display_orientation && !orientation_callback_installed) {
        orientation_callback_installed =
            nk_web_install_display_orientation_callback(
                NK_ORIENTATION_UNKNOWN, NK_ORIENTATION_PORTRAIT,
                NK_ORIENTATION_PORTRAIT_UPSIDE_DOWN, NK_ORIENTATION_LANDSCAPE_LEFT,
                NK_ORIENTATION_LANDSCAPE_RIGHT) != 0;
    }
}

void remove_orientation_handlers() noexcept {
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

} // namespace nk::web::detail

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

namespace nk::web {

bool poll_gamepads() noexcept {
    static int g_web_gamepads_active = -1;
    if (g_web_gamepads_active < 0)
        nk_web_init_gamepad_listeners(&g_web_gamepads_active);
    if (g_web_gamepads_active <= 0)
        return false;
    return nk_web_poll_gamepads() != 0;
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

} // namespace nk::web
