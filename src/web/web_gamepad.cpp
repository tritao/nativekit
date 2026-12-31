#include "web/web_internal.h"
#include "nativekit_gamepad.h"
#include "nativekit_haptics.h"
#include "nativekit_joystick.h"
#include "core/gamepad_events.hpp"
#include "core/haptics_internal.hpp"
#include "web/gamepad.hpp"
#include <cstdio>
#include <string_view>
#include <unordered_map>

namespace nk::web_backend {

struct WebGamepadResource final : nk::core::Resource {
    int32_t index = -1;
    nk_handle handle = NK_INVALID_HANDLE;
    bool standard = false;
    std::string name;
    std::string guid;
    std::array<float, 6> axes{};
    std::array<uint8_t, 17> buttons{};
    std::array<uint8_t, 1> hats{};
    bool seen = false;
};

static std::unordered_map<int32_t, std::shared_ptr<WebGamepadResource>> web_gamepads;

template <typename T>
static nk_result copy_web_array(const T *source, std::size_t count, T *output, uint32_t *inout_count) {
    if (!inout_count)
        return invalid_argument("web array count output is null");
    if (count == 0) {
        *inout_count = 0;
        return NK_OK;
    }
    if (!output || *inout_count < count) {
        *inout_count = static_cast<uint32_t>(count);
        return NK_ERROR_BUFFER_TOO_SMALL;
    }
    std::copy(source, source + count, output);
    *inout_count = static_cast<uint32_t>(count);
    return NK_OK;
}

static std::string web_gamepad_guid(std::string_view id, int32_t index) {
    const std::string descriptor = std::string(id) + "\n" + std::to_string(index);
    const auto hash = [&](uint64_t seed) {
        uint64_t value = seed;
        for (const auto byte : descriptor) {
            value ^= static_cast<unsigned char>(byte);
            value *= UINT64_C(1099511628211);
        }
        return value;
    };
    char result[33]{};
    std::snprintf(result, sizeof(result), "%016llx%016llx",
                  static_cast<unsigned long long>(hash(UINT64_C(1469598103934665603))),
                  static_cast<unsigned long long>(hash(UINT64_C(1099511628211))));
    return result;
}

static void emit_web_joystick(nk_event_kind kind, nk_handle source) {
    nk::core::QueuedEvent event;
    event.kind = kind;
    event.source = source;
    nk::core::push_event(std::move(event));
}

template <typename Payload>
static void emit_web_joystick_input(nk_event_kind kind, nk_handle source, const Payload &payload) {
    nk::core::QueuedEvent event;
    event.kind = kind;
    event.source = source;
    event.data = bytes_of(payload);
    nk::core::push_event(std::move(event));
}

static uint8_t web_gamepad_hat(const WebGamepadResource &device) {
    uint8_t result = NK_JOYSTICK_HAT_CENTERED;
    if (device.buttons[13])
        result |= NK_JOYSTICK_HAT_UP;
    if (device.buttons[14])
        result |= NK_JOYSTICK_HAT_RIGHT;
    if (device.buttons[15])
        result |= NK_JOYSTICK_HAT_DOWN;
    if (device.buttons[16])
        result |= NK_JOYSTICK_HAT_LEFT;
    return result;
}

static void update_web_gamepad(WebGamepadResource &device, const nk::web::GamepadStateEvent &event) {
    for (std::size_t index = 0; index < device.axes.size(); ++index) {
        if (device.axes[index] == event.axes[index])
            continue;
        device.axes[index] = event.axes[index];
        emit_web_joystick_input(
            NK_EVENT_JOYSTICK_AXIS, device.handle,
            nk_joystick_axis_event{static_cast<uint32_t>(index), device.axes[index]});
    }
    for (std::size_t index = 0; index < device.buttons.size(); ++index) {
        if (device.buttons[index] == event.buttons[index])
            continue;
        device.buttons[index] = event.buttons[index];
        emit_web_joystick_input(
            NK_EVENT_JOYSTICK_BUTTON, device.handle,
            nk_joystick_button_event{static_cast<uint32_t>(index), device.buttons[index]});
    }
    const auto hat = web_gamepad_hat(device);
    if (device.hats[0] != hat) {
        device.hats[0] = hat;
        emit_web_joystick_input(NK_EVENT_JOYSTICK_HAT, device.handle,
                                nk_joystick_hat_event{0, device.hats[0]});
    }
}

static void remove_web_gamepad(int32_t index) {
    const auto found = web_gamepads.find(index);
    if (found == web_gamepads.end())
        return;
    const auto handle = found->second->handle;
    (void)nk::web::stop_gamepad_rumble(index);
    emit_web_joystick(NK_EVENT_JOYSTICK_DISCONNECTED, handle);
    nk::core::gamepad_events::disconnect(handle);
    nk::core::handles().erase(handle, nk::core::ResourceType::joystick);
    web_gamepads.erase(found);
}

static void handle_web_gamepad_event(const nk::web::GamepadStateEvent &event) {
    nk::core::callback_boundary([&] {
        if (event.index < 0)
            return;
        const auto found = web_gamepads.find(event.index);
        if (!event.connected) {
            remove_web_gamepad(event.index);
            return;
        }
        std::shared_ptr<WebGamepadResource> device;
        if (found == web_gamepads.end()) {
            device = std::make_shared<WebGamepadResource>();
            device->index = event.index;
            device->standard = event.standard;
            device->name = event.id && *event.id ? event.id : "Web Gamepad";
            device->guid = web_gamepad_guid(device->name, event.index);
            device->handle = nk::core::handles().insert(nk::core::ResourceType::joystick, device);
            if (!device->handle)
                return;
            web_gamepads.emplace(event.index, device);
            update_web_gamepad(*device, event);
            nk::core::gamepad_events::update(device->handle, false);
            emit_web_joystick(NK_EVENT_JOYSTICK_CONNECTED, device->handle);
        } else {
            device = found->second;
            device->standard = event.standard;
            update_web_gamepad(*device, event);
            nk::core::gamepad_events::update(device->handle, true);
        }
        device->seen = true;
    });
}

static std::shared_ptr<WebGamepadResource> lookup_web_gamepad(nk_handle handle) {
    return std::static_pointer_cast<WebGamepadResource>(
        nk::core::handles().get(handle, nk::core::ResourceType::joystick));
}

} // namespace nk::web_backend

using namespace nk::web_backend;

namespace nk::web_gamepad {

void poll() noexcept {
    nk::web_hooks::gamepad_poll = &poll;
    nk::web_hooks::gamepad_shutdown = &shutdown;
    nk::web_hooks::gamepad_event = &handle_web_gamepad_event;
    for (const auto &[index, device] : web_gamepads) {
        (void)index;
        device->seen = false;
    }
    if (!nk::web::poll_gamepads())
        return;
    std::vector<int32_t> disconnected;
    for (const auto &[index, device] : web_gamepads)
        if (!device->seen)
            disconnected.push_back(index);
    for (const auto index : disconnected)
        remove_web_gamepad(index);
}

void shutdown() noexcept {
    std::vector<int32_t> indexes;
    indexes.reserve(web_gamepads.size());
    for (const auto &[index, device] : web_gamepads) {
        (void)device;
        indexes.push_back(index);
    }
    for (const auto index : indexes)
        remove_web_gamepad(index);
    web_gamepads.clear();
}

bool standard_gamepad(nk_handle handle) noexcept {
    const auto device = std::static_pointer_cast<WebGamepadResource>(
        nk::core::handles().get(handle, nk::core::ResourceType::joystick));
    return device && device->standard;
}

nk_result standard_gamepad_state(nk_handle handle, nk_gamepad_state *out_state) noexcept {
    const auto device = std::static_pointer_cast<WebGamepadResource>(
        nk::core::handles().get(handle, nk::core::ResourceType::joystick));
    if (!device)
        return NK_ERROR_INVALID_HANDLE;
    if (!out_state || out_state->struct_size < sizeof(*out_state))
        return NK_ERROR_INVALID_ARGUMENT;
    const auto size = out_state->struct_size;
    *out_state = {};
    out_state->struct_size = size;
    std::copy(device->axes.begin(), device->axes.end(), out_state->axes);
    out_state->buttons[NK_GAMEPAD_BUTTON_A] = device->buttons[0];
    out_state->buttons[NK_GAMEPAD_BUTTON_B] = device->buttons[1];
    out_state->buttons[NK_GAMEPAD_BUTTON_X] = device->buttons[2];
    out_state->buttons[NK_GAMEPAD_BUTTON_Y] = device->buttons[3];
    out_state->buttons[NK_GAMEPAD_BUTTON_LEFT_BUMPER] = device->buttons[4];
    out_state->buttons[NK_GAMEPAD_BUTTON_RIGHT_BUMPER] = device->buttons[5];
    out_state->buttons[NK_GAMEPAD_BUTTON_BACK] = device->buttons[8];
    out_state->buttons[NK_GAMEPAD_BUTTON_START] = device->buttons[9];
    out_state->buttons[NK_GAMEPAD_BUTTON_GUIDE] = device->buttons[10];
    out_state->buttons[NK_GAMEPAD_BUTTON_LEFT_THUMB] = device->buttons[11];
    out_state->buttons[NK_GAMEPAD_BUTTON_RIGHT_THUMB] = device->buttons[12];
    out_state->buttons[NK_GAMEPAD_BUTTON_DPAD_UP] = device->buttons[13];
    out_state->buttons[NK_GAMEPAD_BUTTON_DPAD_RIGHT] = device->buttons[14];
    out_state->buttons[NK_GAMEPAD_BUTTON_DPAD_DOWN] = device->buttons[15];
    out_state->buttons[NK_GAMEPAD_BUTTON_DPAD_LEFT] = device->buttons[16];
    return NK_OK;
}

} // namespace nk::web_gamepad

namespace nk::core::haptics_backend {

nk_result vibrate(const nk_haptic_vibration &options) noexcept {
    nk::web_hooks::haptics_shutdown = []() noexcept { (void)stop_vibration(); };
    return nk::web::vibrate(options.period_ms, options.duration_ms, options.intensity)
               ? NK_OK
               : NK_ERROR_UNSUPPORTED;
}
nk_result stop_vibration() noexcept {
    return nk::web::stop_vibration() ? NK_OK : NK_ERROR_UNSUPPORTED;
}
nk_result gamepad_rumble(nk_joystick handle, const nk_gamepad_rumble_options &options) noexcept {
    const auto device = lookup_web_gamepad(handle);
    if (!device)
        return NK_ERROR_INVALID_HANDLE;
    return nk::web::gamepad_rumble(device->index, options.low_frequency, options.high_frequency,
                                   options.duration_ms)
               ? NK_OK
               : NK_ERROR_UNSUPPORTED;
}
nk_result stop_gamepad_rumble(nk_joystick handle) noexcept {
    const auto device = lookup_web_gamepad(handle);
    if (!device)
        return NK_ERROR_INVALID_HANDLE;
    return nk::web::stop_gamepad_rumble(device->index) ? NK_OK : NK_ERROR_UNSUPPORTED;
}

} // namespace nk::core::haptics_backend

extern "C" {

nk_result NK_CALL nk_joystick_list(nk_handle *output, uint32_t *inout_count) {
    if (const auto result = nk::core::require_ui_thread(); result != NK_OK)
        return result;
    nk::web_gamepad::poll();
    std::vector<nk_handle> handles;
    handles.reserve(web_gamepads.size());
    for (const auto &[index, device] : web_gamepads) {
        (void)index;
        handles.push_back(device->handle);
    }
    for (std::size_t i = 1; i < handles.size(); ++i) {
        const nk_handle v = handles[i];
        std::size_t j = i;
        while (j > 0 && handles[j - 1] > v) {
            handles[j] = handles[j - 1];
            --j;
        }
        handles[j] = v;
    }
    return copy_web_array(handles.data(), handles.size(), output, inout_count);
}

nk_result NK_CALL nk_joystick_get_name(nk_handle handle, char *buffer, uint32_t *inout_size) {
    if (const auto result = nk::core::require_ui_thread(); result != NK_OK)
        return result;
    const auto device = lookup_web_gamepad(handle);
    if (!device)
        return invalid_handle("invalid web joystick handle");
    return copy_web_string(device->name, buffer, inout_size);
}

nk_result NK_CALL nk_joystick_get_guid(nk_handle handle, char *buffer, uint32_t *inout_size) {
    if (const auto result = nk::core::require_ui_thread(); result != NK_OK)
        return result;
    const auto device = lookup_web_gamepad(handle);
    if (!device)
        return invalid_handle("invalid web joystick handle");
    return copy_web_string(device->guid, buffer, inout_size);
}

nk_result NK_CALL nk_joystick_get_axes(nk_handle handle, float *axes, uint32_t *inout_count) {
    if (const auto result = nk::core::require_ui_thread(); result != NK_OK)
        return result;
    const auto device = lookup_web_gamepad(handle);
    if (!device)
        return invalid_handle("invalid web joystick handle");
    return copy_web_array(device->axes.data(), device->axes.size(), axes, inout_count);
}

nk_result NK_CALL nk_joystick_get_buttons(nk_handle handle, uint8_t *buttons,
                                          uint32_t *inout_count) {
    if (const auto result = nk::core::require_ui_thread(); result != NK_OK)
        return result;
    const auto device = lookup_web_gamepad(handle);
    if (!device)
        return invalid_handle("invalid web joystick handle");
    return copy_web_array(device->buttons.data(), device->buttons.size(), buttons, inout_count);
}

nk_result NK_CALL nk_joystick_get_hats(nk_handle handle, uint8_t *hats, uint32_t *inout_count) {
    if (const auto result = nk::core::require_ui_thread(); result != NK_OK)
        return result;
    const auto device = lookup_web_gamepad(handle);
    if (!device)
        return invalid_handle("invalid web joystick handle");
    return copy_web_array(device->hats.data(), device->hats.size(), hats, inout_count);
}

nk_result NK_CALL nk_joystick_get_diagnostics(char *buffer, uint32_t *inout_size) {
    if (const auto result = nk::core::require_ui_thread(); result != NK_OK)
        return result;
    return copy_web_string({}, buffer, inout_size);
}

} // extern "C"
