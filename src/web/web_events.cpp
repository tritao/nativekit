#include "web/web_internal.h"
#include "core/text_edit_transaction.hpp"
#include "core/text_input_geometry.hpp"
#include "core/resource_events.hpp"

namespace nk::web_backend {

static uint32_t utf8_codepoints(const std::string &text) {
    uint32_t result = 0;
    for (const auto character : text)
        result += (static_cast<unsigned char>(character) & 0xc0u) != 0x80u;
    return result;
}

static std::size_t utf8_byte_offset(const std::string &text, uint32_t codepoint) {
    std::size_t offset = 0;
    while (offset < text.size()) {
        if ((static_cast<unsigned char>(text[offset]) & 0xc0u) != 0x80u) {
            if (codepoint == 0)
                return offset;
            --codepoint;
        }
        ++offset;
    }
    return offset;
}

void configure_text_input(WebSurfaceResource &surface) {
    nk::web::TextInputConfig config{};
    config.active = surface.text_input_active;
    config.text = surface.text_input_text.c_str();
    if (surface.text_input_state_set) {
        const auto &state = surface.text_input_state;
        config.flags = state.flags;
        config.input_type = state.input_type;
        config.action = state.action;
        config.text_start = state.text_start;
        config.document_length = state.document_length;
        config.selection_start = state.selection_start;
        config.selection_end = state.selection_end;
        config.composition_start = state.composition_start;
        config.composition_end = state.composition_end;
        const auto anchor =
            nk::core::text_input_anchor_rect(state, surface.text_input_selection_rects);
        config.cursor_x = anchor.x;
        config.cursor_y = anchor.y;
        config.cursor_width = anchor.width;
        config.cursor_height = anchor.height;
    }
    auto window = get_window(surface.parent);
    if (window)
        nk::web::configure_text_input(window->selector.c_str(), window->handle, config);
}

static void update_text_input_state(WebSurfaceResource &surface, nk_text_position replace_start,
                             nk_text_position replace_end, const std::string &text,
                             nk_text_position selection_start, nk_text_position selection_end,
                             nk_text_position composition_start, nk_text_position composition_end) {
    if (!surface.text_input_state_set)
        return;
    auto &state = surface.text_input_state;
    const auto text_end =
        static_cast<uint64_t>(state.text_start) + utf8_codepoints(surface.text_input_text);
    if (replace_start < state.text_start || replace_end < replace_start || replace_end > text_end)
        return;
    const auto relative_start = replace_start - state.text_start;
    const auto relative_end = replace_end - state.text_start;
    const auto byte_start = utf8_byte_offset(surface.text_input_text, relative_start);
    const auto byte_end = utf8_byte_offset(surface.text_input_text, relative_end);
    surface.text_input_text.replace(byte_start, byte_end - byte_start, text);
    const auto removed = replace_end - replace_start;
    const auto inserted = utf8_codepoints(text);
    const auto document_delta = static_cast<int64_t>(inserted) - removed;
    if (document_delta < 0)
        state.document_length -= static_cast<uint32_t>(-document_delta);
    else
        state.document_length += static_cast<uint32_t>(document_delta);
    state.selection_start = selection_start;
    state.selection_end = selection_end;
    state.composition_start = composition_start;
    state.composition_end = composition_end;
    state.text = surface.text_input_text.c_str();
}

static void release_pressed_input(WebWindowResource &window) {
    for (nk_key key = 1; key <= NK_KEY_LAST; ++key) {
        if (window.keys[key] != NK_INPUT_PRESS)
            continue;
        window.keys[key] = NK_INPUT_RELEASE;
        const nk_key_event payload{key, 0, NK_INPUT_RELEASE, 0};
        nk::core::QueuedEvent event;
        event.kind = NK_EVENT_KEY;
        event.source = window.handle;
        event.flags = 1u;
        event.data = bytes_of(payload);
        nk::core::push_event(std::move(event));
    }
    for (nk_pointer_button button = 0; button <= NK_POINTER_BUTTON_LAST; ++button) {
        if (window.buttons[button] != NK_INPUT_PRESS)
            continue;
        window.buttons[button] = NK_INPUT_RELEASE;
        const nk_pointer_button_event payload{button, NK_INPUT_RELEASE, 0,
                                              0,      window.pointer_x, window.pointer_y};
        nk::core::QueuedEvent event;
        event.kind = NK_EVENT_POINTER_BUTTON;
        event.source = window.handle;
        event.flags = 1u;
        event.data = bytes_of(payload);
        nk::core::push_event(std::move(event));
    }
}

static nk_key key_from_dom(uint32_t key_code, uint32_t location) {
    if (key_code >= 65 && key_code <= 90)
        return NK_KEY_A + key_code - 65;
    if (key_code >= 48 && key_code <= 57)
        return NK_KEY_0 + key_code - 48;
    if (key_code >= 112 && key_code <= 123)
        return NK_KEY_F1 + key_code - 112;
    if (location == 3 && key_code >= 96 && key_code <= 105)
        return NK_KEY_KP_0 + key_code - 96;
    switch (key_code) {
    case 32:
        return NK_KEY_SPACE;
    case 186:
        return NK_KEY_SEMICOLON;
    case 187:
        return location == 3 ? NK_KEY_KP_EQUAL : NK_KEY_EQUAL;
    case 188:
        return NK_KEY_COMMA;
    case 189:
        return location == 3 ? NK_KEY_KP_SUBTRACT : NK_KEY_MINUS;
    case 190:
        return NK_KEY_PERIOD;
    case 191:
        return NK_KEY_SLASH;
    case 192:
        return NK_KEY_GRAVE_ACCENT;
    case 219:
        return NK_KEY_LEFT_BRACKET;
    case 220:
        return NK_KEY_BACKSLASH;
    case 221:
        return NK_KEY_RIGHT_BRACKET;
    case 222:
        return NK_KEY_APOSTROPHE;
    case 8:
        return NK_KEY_BACKSPACE;
    case 9:
        return NK_KEY_TAB;
    case 13:
        return location == 3 ? NK_KEY_KP_ENTER : NK_KEY_ENTER;
    case 16:
        return location == 2 ? NK_KEY_RIGHT_SHIFT : NK_KEY_LEFT_SHIFT;
    case 17:
        return location == 2 ? NK_KEY_RIGHT_CONTROL : NK_KEY_LEFT_CONTROL;
    case 18:
        return location == 2 ? NK_KEY_RIGHT_ALT : NK_KEY_LEFT_ALT;
    case 27:
        return NK_KEY_ESCAPE;
    case 33:
        return NK_KEY_PAGE_UP;
    case 34:
        return NK_KEY_PAGE_DOWN;
    case 35:
        return NK_KEY_END;
    case 36:
        return NK_KEY_HOME;
    case 37:
        return NK_KEY_LEFT;
    case 38:
        return NK_KEY_UP;
    case 39:
        return NK_KEY_RIGHT;
    case 40:
        return NK_KEY_DOWN;
    case 44:
        return NK_KEY_PRINT_SCREEN;
    case 45:
        return NK_KEY_INSERT;
    case 46:
        return location == 3 ? NK_KEY_KP_DECIMAL : NK_KEY_DELETE;
    case 91:
        return location == 2 ? NK_KEY_RIGHT_SUPER : NK_KEY_LEFT_SUPER;
    case 92:
        return NK_KEY_RIGHT_SUPER;
    case 93:
        return NK_KEY_MENU;
    case 106:
        return NK_KEY_KP_MULTIPLY;
    case 107:
        return NK_KEY_KP_ADD;
    case 109:
        return NK_KEY_KP_SUBTRACT;
    case 111:
        return NK_KEY_KP_DIVIDE;
    case 144:
        return NK_KEY_NUM_LOCK;
    case 145:
        return NK_KEY_SCROLL_LOCK;
    case 19:
        return NK_KEY_PAUSE;
    default:
        return NK_KEY_UNKNOWN;
    }
}

static nk_pointer_button button_from_dom(int32_t button) {
    switch (button) {
    case 0:
        return NK_POINTER_BUTTON_LEFT;
    case 1:
        return NK_POINTER_BUTTON_MIDDLE;
    case 2:
        return NK_POINTER_BUTTON_RIGHT;
    case 3:
        return NK_POINTER_BUTTON_4;
    case 4:
        return NK_POINTER_BUTTON_5;
    default:
        return UINT32_MAX;
    }
}

static void on_resize(const nk::web::CanvasSize &size, void *user_data) {
    nk::core::callback_boundary([&] {
        auto *window = static_cast<WebWindowResource *>(user_data);
        if (window && nk::core::is_runtime_generation(window->generation)) {
            nk::web::set_canvas_framebuffer_size(window->selector.c_str(), size);
            apply_canvas_size(*window, size);
        }
    });
}

// TODO(trace): also set QueuedEvent::os_time_ns on each such event, which nk_poll_event reports.
// Send NK_TRACE_EVENT (core/trace.hpp) for each key, pointer button and pointer move queued here
// and in on_pointer, as the Windows and GTK backends do. A DOM event's timeStamp is on
// performance.now()'s clock; pass it through KeyEvent and PointerEvent and convert it to
// nk_time_now_ns()'s clock.
static void on_key(const nk::web::KeyEvent &event, void *user_data) {
    nk::core::callback_boundary([&] {
        auto *window = static_cast<WebWindowResource *>(user_data);
        if (!window || !nk::core::is_runtime_generation(window->generation))
            return;
        if (event.type == nk::web::KeyEventType::character) {
            if (event.char_code == 0)
                return;
            const nk_text_input_event payload{event.char_code, 0};
            nk::core::QueuedEvent queued;
            queued.kind = NK_EVENT_TEXT_INPUT;
            queued.source = window->handle;
            queued.data = bytes_of(payload);
            nk::core::push_event(std::move(queued));
            return;
        }
        const nk_key key = key_from_dom(event.key_code, event.location);
        const nk_input_action action =
            event.type == nk::web::KeyEventType::up ? NK_INPUT_RELEASE
            : (event.repeat || (key <= NK_KEY_LAST && window->keys[key] == NK_INPUT_PRESS))
                ? NK_INPUT_REPEAT
                : NK_INPUT_PRESS;
        if (key <= NK_KEY_LAST)
            window->keys[key] = action == NK_INPUT_RELEASE ? NK_INPUT_RELEASE : NK_INPUT_PRESS;
        const nk_key_event payload{key, event.key_code, action, event.modifiers};
        nk::core::QueuedEvent queued;
        queued.kind = NK_EVENT_KEY;
        queued.source = window->handle;
        queued.data = bytes_of(payload);
        nk::core::push_event(std::move(queued));
    });
}

static void on_pointer(const nk::web::PointerEvent &event, void *user_data) {
    nk::core::callback_boundary([&] {
        auto *window = static_cast<WebWindowResource *>(user_data);
        if (!window || !nk::core::is_runtime_generation(window->generation))
            return;
        window->x = 0;
        window->y = 0;
        if (event.type == nk::web::PointerEventType::enter ||
            event.type == nk::web::PointerEventType::leave) {
            window->hovered = event.type == nk::web::PointerEventType::enter;
            nk::core::QueuedEvent queued;
            queued.kind = NK_EVENT_POINTER_ENTER;
            queued.source = window->handle;
            queued.flags = window->hovered ? 1u : 0u;
            nk::core::push_event(std::move(queued));
            return;
        }
        if (event.type == nk::web::PointerEventType::wheel) {
            if (!window->has_pointer || window->pointer_x != event.x ||
                window->pointer_y != event.y) {
                window->pointer_x = event.x;
                window->pointer_y = event.y;
                window->has_pointer = true;
                const nk_pointer_move_event move_payload{event.x, event.y};
                nk::core::QueuedEvent move_event;
                move_event.kind = NK_EVENT_POINTER_MOVE;
                move_event.source = window->handle;
                move_event.data = bytes_of(move_payload);
                nk::core::push_event(std::move(move_event));
            }
            const nk_pointer_scroll_event payload{event.wheel_x, event.wheel_y, event.wheel_source,
                                                  0};
            nk::core::QueuedEvent queued;
            queued.kind = NK_EVENT_POINTER_SCROLL;
            queued.source = window->handle;
            queued.data = bytes_of(payload);
            nk::core::push_event(std::move(queued));
            return;
        }
        if (event.type == nk::web::PointerEventType::move) {
            window->pointer_x = event.x;
            window->pointer_y = event.y;
            window->has_pointer = true;
            const nk_pointer_move_event payload{event.x, event.y};
            nk::core::QueuedEvent queued;
            queued.kind = NK_EVENT_POINTER_MOVE;
            queued.source = window->handle;
            queued.data = bytes_of(payload);
            nk::core::push_event(std::move(queued));
            return;
        }
        const auto button = button_from_dom(event.button);
        if (button == UINT32_MAX)
            return;
        const nk_input_action action =
            event.type == nk::web::PointerEventType::up ? NK_INPUT_RELEASE : NK_INPUT_PRESS;
        window->buttons[button] = action;
        window->pointer_x = event.x;
        window->pointer_y = event.y;
        window->has_pointer = true;
        const nk_pointer_button_event payload{button, action, event.modifiers, 0, event.x, event.y};
        nk::core::QueuedEvent queued;
        queued.kind = NK_EVENT_POINTER_BUTTON;
        queued.source = window->handle;
        queued.data = bytes_of(payload);
        nk::core::push_event(std::move(queued));
    });
}

static void on_touch(const nk::web::TouchEvent &event, void *user_data) {
    nk::core::callback_boundary([&] {
        auto *window = static_cast<WebWindowResource *>(user_data);
        if (!window || !nk::core::is_runtime_generation(window->generation))
            return;
        const nk_touch_action action = event.type == nk::web::TouchEventType::begin ? NK_TOUCH_BEGIN
                                       : event.type == nk::web::TouchEventType::end ? NK_TOUCH_END
                                       : event.type == nk::web::TouchEventType::cancel
                                           ? NK_TOUCH_CANCEL
                                           : NK_TOUCH_MOVE;
        const nk_touch_event payload{event.identifier, action,  event.tool,     event.modifiers,
                                     event.x,          event.y, event.pressure, event.tilt_x,
                                     event.tilt_y,     0};
        nk::core::QueuedEvent queued;
        queued.kind = NK_EVENT_TOUCH;
        queued.source = window->handle;
        queued.data = bytes_of(payload);
        nk::core::push_event(std::move(queued));
    });
}

static void queue_text_edit(WebSurfaceResource &surface, nk_text_edit_action action,
                     const std::string &text, nk_text_position replace_start,
                     nk_text_position replace_end, nk_text_position selection_start,
                     nk_text_position selection_end, nk_text_position composition_start,
                     nk_text_position composition_end, bool paste) {
    nk_text_edit_event payload{};
    payload.action = action;
    payload.text_offset = text.empty() ? 0u : sizeof(payload);
    payload.text_length = static_cast<uint32_t>(text.size());
    payload.replace_start = replace_start;
    payload.replace_end = replace_end;
    payload.selection_start = selection_start;
    payload.selection_end = selection_end;
    payload.composition_start = composition_start;
    payload.composition_end = composition_end;
    payload.history_kind =
        paste ? NK_TEXT_EDIT_HISTORY_PASTE
              : nk::core::infer_text_edit_history_kind(
                    action, surface.text_input_state.selection_start,
                    surface.text_input_state.selection_end, replace_start, replace_end,
                    surface.text_input_state.composition_start != NK_TEXT_POSITION_NONE);

    nk::core::QueuedEvent queued;
    queued.kind = NK_EVENT_TEXT_EDIT;
    queued.source = surface.handle;
    queued.data.resize(sizeof(payload) + text.size() + (text.empty() ? 0u : 1u));
    std::memcpy(queued.data.data(), &payload, sizeof(payload));
    if (!text.empty())
        std::memcpy(queued.data.data() + sizeof(payload), text.c_str(), text.size() + 1);
    if (nk::core::push_event(std::move(queued)) == NK_OK)
        update_text_input_state(surface, replace_start, replace_end, text, selection_start,
                                selection_end, composition_start, composition_end);
}

static void on_text_input(const nk::web::TextInputEvent &event, void *user_data) {
    nk::core::callback_boundary([&] {
        auto *window = static_cast<WebWindowResource *>(user_data);
        if (!window || !nk::core::is_runtime_generation(window->generation) ||
            window->text_input_surface == NK_INVALID_HANDLE)
            return;
        auto surface = get_surface(window->text_input_surface);
        if (!surface || !surface->text_input_active || !surface->text_input_state_set)
            return;

        const auto &state = surface->text_input_state;
        const auto text_end = static_cast<nk_text_position>(
            static_cast<uint64_t>(state.text_start) + utf8_codepoints(surface->text_input_text));
        const bool has_composition = state.composition_start != NK_TEXT_POSITION_NONE &&
                                     state.composition_end != NK_TEXT_POSITION_NONE &&
                                     state.composition_start <= state.composition_end &&
                                     state.composition_start >= state.text_start &&
                                     state.composition_end <= text_end;
        nk_text_position replace_start = state.selection_start;
        nk_text_position replace_end = state.selection_end;
        nk_text_position selection_start = state.selection_start;
        nk_text_position selection_end = state.selection_end;
        nk_text_position composition_start = state.composition_start;
        nk_text_position composition_end = state.composition_end;
        nk_text_edit_action action = NK_TEXT_EDIT_COMMIT;
        std::string text = event.text ? event.text : "";

        switch (event.type) {
        case nk::web::TextInputEventType::compose:
            if (has_composition) {
                replace_start = state.composition_start;
                replace_end = state.composition_end;
            }
            selection_start = replace_start + utf8_codepoints(text);
            selection_end = selection_start;
            composition_start = replace_start;
            composition_end = selection_start;
            action = NK_TEXT_EDIT_COMPOSE;
            break;
        case nk::web::TextInputEventType::paste:
        case nk::web::TextInputEventType::commit:
            if (has_composition) {
                replace_start = state.composition_start;
                replace_end = state.composition_end;
            }
            selection_start = replace_start + utf8_codepoints(text);
            selection_end = selection_start;
            composition_start = NK_TEXT_POSITION_NONE;
            composition_end = NK_TEXT_POSITION_NONE;
            action = NK_TEXT_EDIT_COMMIT;
            break;
        case nk::web::TextInputEventType::delete_backward:
            action = NK_TEXT_EDIT_DELETE;
            if (replace_start == replace_end) {
                if (replace_start <= state.text_start)
                    return;
                --replace_start;
                replace_end = replace_start + 1;
            }
            selection_start = replace_start;
            selection_end = replace_start;
            composition_start = NK_TEXT_POSITION_NONE;
            composition_end = NK_TEXT_POSITION_NONE;
            break;
        case nk::web::TextInputEventType::delete_forward:
            action = NK_TEXT_EDIT_DELETE;
            if (replace_start == replace_end) {
                if (replace_end >= text_end)
                    return;
                replace_end++;
            }
            selection_end = replace_start;
            selection_start = replace_start;
            composition_start = NK_TEXT_POSITION_NONE;
            composition_end = NK_TEXT_POSITION_NONE;
            break;
        case nk::web::TextInputEventType::finish_composition:
            replace_start = state.selection_start;
            replace_end = replace_start;
            selection_start = replace_start;
            selection_end = replace_start;
            composition_start = NK_TEXT_POSITION_NONE;
            composition_end = NK_TEXT_POSITION_NONE;
            action = NK_TEXT_EDIT_FINISH_COMPOSITION;
            text.clear();
            break;
        case nk::web::TextInputEventType::selection: {
            const auto relative_start =
                std::min(event.selection_start, text_end - state.text_start);
            const auto relative_end = std::min(event.selection_end, text_end - state.text_start);
            selection_start = state.text_start + std::min(relative_start, relative_end);
            selection_end = state.text_start + std::max(relative_start, relative_end);
            replace_start = state.selection_start;
            replace_end = state.selection_end;
            action = NK_TEXT_EDIT_SET_SELECTION;
            break;
        }
        }

        queue_text_edit(*surface, action, text, replace_start, replace_end, selection_start,
                        selection_end, composition_start, composition_end,
                        event.type == nk::web::TextInputEventType::paste);
    });
}

static void on_focus(bool focused, void *user_data) {
    nk::core::callback_boundary([&] {
        auto *window = static_cast<WebWindowResource *>(user_data);
        if (!window || !nk::core::is_runtime_generation(window->generation))
            return;
        if (!focused)
            release_pressed_input(*window);
        if (window->focused != focused) {
            window->focused = focused;
            queue_window_state(*window);
        }
    });
}

static void on_context(bool restored, void *user_data) {
    nk::core::callback_boundary([&] {
        auto *window = static_cast<WebWindowResource *>(user_data);
        if (!window || !nk::core::is_runtime_generation(window->generation))
            return;
        for (const nk_handle surface_handle : window->surfaces) {
            auto surface = get_surface(surface_handle);
            if (!surface)
                continue;
            surface->context_lost = !restored;
            nk::core::QueuedEvent event;
            event.kind = restored ? NK_EVENT_SURFACE_READY : NK_EVENT_SURFACE_LOST;
            event.source = surface->handle;
            nk::core::push_event(std::move(event));
        }
    });
}

static void on_pointer_lock(bool active, void *user_data) {
    nk::core::callback_boundary([&] {
        auto *window = static_cast<WebWindowResource *>(user_data);
        if (!window || !nk::core::is_runtime_generation(window->generation))
            return;
        if (!active && window->cursor_mode != NK_CURSOR_MODE_NORMAL) {
            window->cursor_mode = NK_CURSOR_MODE_NORMAL;
            apply_cursor(*window);
        }
    });
}

static void on_display_orientation(nk_orientation orientation, void *user_data) {
    nk::core::callback_boundary([&] {
        auto *window = static_cast<WebWindowResource *>(user_data);
        if (!window || !nk::core::is_runtime_generation(window->generation) ||
            orientation == NK_ORIENTATION_UNKNOWN ||
            orientation == window->last_display_orientation)
            return;
        window->last_display_orientation = orientation;
        const nk_orientation_event payload{sizeof(payload), orientation, 0, {0, 0}};
        nk::core::QueuedEvent event;
        event.kind = NK_EVENT_DISPLAY_ORIENTATION_CHANGED;
        event.source = window->handle;
        event.data = bytes_of(payload);
        nk::core::push_event(std::move(event));
    });
}

static void on_drop(const nk::web::ResourceDropEvent &event, void *user_data) {
    nk::core::callback_boundary([&] {
        auto *window = static_cast<WebWindowResource *>(user_data);
        if (!window || !window->drops_enabled ||
            !nk::core::is_runtime_generation(window->generation))
            return;
        const std::string uri_list = event.uris ? event.uris : "";
        const auto resources =
            nk::platform::resources_from_uri_list(uri_list, NK_RESOURCE_READABLE);
        const std::string text = event.text ? event.text : "";
        if (resources.empty() && text.empty())
            return;
        nk::core::QueuedEvent queued;
        queued.kind = NK_EVENT_RESOURCE_DROP;
        queued.source = window->handle;
        queued.data_count = static_cast<uint32_t>(resources.size());
        queued.data = nk::platform::resource_drop_payload(event.x, event.y, text, resources);
        nk::core::push_event(std::move(queued));
    });
}

static void on_gamepad(const nk::web::GamepadStateEvent &event, void *) {
    if (nk::web_hooks::gamepad_event)
        nk::web_hooks::gamepad_event(event);
}

bool install_window_callbacks(WebWindowResource &window) {
    nk::web::HostCallbacks callbacks{};
    callbacks.resize = on_resize;
    callbacks.key = on_key;
    callbacks.pointer = on_pointer;
    callbacks.touch = on_touch;
    callbacks.text_input = on_text_input;
    callbacks.focus = on_focus;
    callbacks.context = on_context;
    callbacks.pointer_lock = on_pointer_lock;
    callbacks.device_orientation = on_device_orientation;
    callbacks.display_orientation = on_display_orientation;
    callbacks.drop = on_drop;
    callbacks.resource_dialog = on_resource_dialog;
    callbacks.notification = on_notification;
    callbacks.gamepad = on_gamepad;
    callbacks.accessibility_action = on_accessibility_action;
    return nk::web::install_callbacks(window.selector.c_str(), window.handle, callbacks, &window);
}

} // namespace nk::web_backend

using namespace nk::web_backend;

extern "C" {

nk_result NK_CALL nk_surface_set_text_input_state(nk_handle handle,
                                                  const nk_text_input_state *state) {
    if (const auto result = nk::core::require_ui_thread(); result != NK_OK)
        return result;
    if (!state || state->struct_size < sizeof(nk_text_input_state))
        return invalid_argument("text input state is missing or too small");
    const std::string text = state->text ? state->text : "";
    uint32_t codepoints = utf8_codepoints(text);
    const uint64_t text_end = static_cast<uint64_t>(state->text_start) + codepoints;
    const bool no_composition = state->composition_start == NK_TEXT_POSITION_NONE &&
                                state->composition_end == NK_TEXT_POSITION_NONE;
    const bool valid_composition = state->composition_start != NK_TEXT_POSITION_NONE &&
                                   state->composition_end != NK_TEXT_POSITION_NONE &&
                                   state->composition_start <= state->composition_end &&
                                   state->composition_start >= state->text_start &&
                                   state->composition_end <= text_end;
    const bool valid_cursor = std::isfinite(state->cursor_x) && std::isfinite(state->cursor_y) &&
                              std::isfinite(state->cursor_width) &&
                              std::isfinite(state->cursor_height) && state->cursor_width >= 0.0f &&
                              state->cursor_height >= 0.0f;
    if (text_end > std::numeric_limits<nk_text_position>::max() ||
        state->text_start > state->document_length || text_end > state->document_length ||
        state->selection_start > state->selection_end ||
        state->selection_start < state->text_start || state->selection_end > text_end ||
        (!no_composition && !valid_composition) || state->input_type > NK_TEXT_INPUT_PASSWORD ||
        (state->flags & ~(NK_TEXT_INPUT_MULTILINE | NK_TEXT_INPUT_AUTOCORRECT |
                          NK_TEXT_INPUT_CAPITALIZE_SENTENCES)) != 0 ||
        state->action > NK_TEXT_INPUT_ACTION_NONE || !valid_cursor)
        return invalid_argument("text input ranges are inconsistent with the supplied text");
    auto surface = get_surface(handle);
    if (!surface)
        return invalid_handle("invalid web text-input surface handle");
    surface->text_input_text = text;
    surface->text_input_state = *state;
    surface->text_input_state.text = surface->text_input_text.c_str();
    surface->text_input_selection_rects.clear();
    surface->text_input_composition_rects.clear();
    surface->text_input_selection_range_rects.clear();
    surface->text_input_composition_range_rects.clear();
    surface->text_input_state_set = true;
    if (surface->text_input_active)
        configure_text_input(*surface);
    return NK_OK;
}

nk_result NK_CALL nk_surface_set_text_input_geometry(
    nk_handle handle, nk_text_position selection_start, nk_text_position selection_end,
    nk_text_position composition_start, nk_text_position composition_end,
    const uint8_t *selection_rects, uint32_t selection_rect_bytes, const uint8_t *composition_rects,
    uint32_t composition_rect_bytes) {
    if (const auto result = nk::core::require_ui_thread(); result != NK_OK)
        return result;
    auto surface = get_surface(handle);
    if (!surface)
        return invalid_handle("invalid web text-input surface handle");
    if (!surface->text_input_state_set)
        return invalid_argument("text input state must be set first");
    nk::core::TextInputGeometry geometry;
    const auto decode_result = nk::core::result_boundary(
        "unexpected error while decoding web text input geometry", [&]() -> nk_result {
            if (!nk::core::decode_text_input_geometry(
                    selection_start, selection_end, composition_start, composition_end,
                    selection_rects, selection_rect_bytes, composition_rects,
                    composition_rect_bytes, &geometry) ||
                !nk::core::text_input_geometry_matches_state(geometry, surface->text_input_state))
                return invalid_argument(
                    "text input geometry ranges do not match the current state");
            return NK_OK;
        });
    if (decode_result != NK_OK)
        return decode_result;
    surface->text_input_selection_rects = std::move(geometry.selection_rects);
    surface->text_input_composition_rects = std::move(geometry.composition_rects);
    surface->text_input_selection_range_rects = std::move(geometry.selection_range_rects);
    surface->text_input_composition_range_rects = std::move(geometry.composition_range_rects);
    if (surface->text_input_active)
        configure_text_input(*surface);
    return NK_OK;
}

nk_result NK_CALL nk_surface_set_text_input_active(nk_handle handle, nk_bool active) {
    if (const auto result = nk::core::require_ui_thread(); result != NK_OK)
        return result;
    if (active > 1)
        return invalid_argument("text input active state must be zero or one");
    auto surface = get_surface(handle);
    if (!surface)
        return invalid_handle("invalid web text-input surface handle");
    auto window = get_window(surface->parent);
    if (!window)
        return invalid_handle("invalid web text-input window handle");
    if (active) {
        if (window->text_input_surface != NK_INVALID_HANDLE &&
            window->text_input_surface != surface->handle) {
            auto previous = get_surface(window->text_input_surface);
            if (previous) {
                previous->text_input_active = false;
                configure_text_input(*previous);
            }
        }
        window->text_input_surface = surface->handle;
        surface->text_input_active = true;
        configure_text_input(*surface);
    } else {
        surface->text_input_active = false;
        if (window->text_input_surface == surface->handle) {
            window->text_input_surface = NK_INVALID_HANDLE;
            configure_text_input(*surface);
        }
    }
    return NK_OK;
}

} // extern "C"
