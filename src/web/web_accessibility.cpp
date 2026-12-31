#include "web/web_internal.h"

namespace nk::web_backend {

static bool decode_utf8(const char *value, uint32_t *out_count) {
    if (!value)
        value = "";
    const auto *bytes = reinterpret_cast<const unsigned char *>(value);
    uint64_t count = 0;
    for (std::size_t offset = 0; bytes[offset];) {
        const unsigned char first = bytes[offset];
        uint32_t codepoint = 0;
        std::size_t length = 0;
        if (first <= 0x7fu) {
            codepoint = first;
            length = 1;
        } else if (first >= 0xc2u && first <= 0xdfu) {
            codepoint = first & 0x1fu;
            length = 2;
        } else if (first >= 0xe0u && first <= 0xefu) {
            codepoint = first & 0x0fu;
            length = 3;
        } else if (first >= 0xf0u && first <= 0xf4u) {
            codepoint = first & 0x07u;
            length = 4;
        } else {
            return false;
        }
        for (std::size_t index = 1; index < length; ++index) {
            const unsigned char next = bytes[offset + index];
            if ((next & 0xc0u) != 0x80u)
                return false;
            codepoint = (codepoint << 6) | (next & 0x3fu);
        }
        if ((length == 2 && codepoint < 0x80u) || (length == 3 && codepoint < 0x800u) ||
            (length == 4 && codepoint < 0x10000u) || codepoint > 0x10ffffu ||
            (codepoint >= 0xd800u && codepoint <= 0xdfffu))
            return false;
        ++count;
        if (count > std::numeric_limits<uint32_t>::max())
            return false;
        offset += length;
    }
    if (out_count)
        *out_count = static_cast<uint32_t>(count);
    return true;
}

constexpr nk_accessibility_states web_accessibility_states =
    NK_ACCESSIBILITY_FOCUSABLE | NK_ACCESSIBILITY_FOCUSED | NK_ACCESSIBILITY_SELECTED |
    NK_ACCESSIBILITY_CHECKED | NK_ACCESSIBILITY_DISABLED | NK_ACCESSIBILITY_READ_ONLY |
    NK_ACCESSIBILITY_MULTILINE | NK_ACCESSIBILITY_PASSWORD | NK_ACCESSIBILITY_EXPANDED |
    NK_ACCESSIBILITY_MODAL | NK_ACCESSIBILITY_REQUIRED | NK_ACCESSIBILITY_INVALID |
    NK_ACCESSIBILITY_BUSY | NK_ACCESSIBILITY_HAS_POPUP;

constexpr nk_accessibility_actions web_accessibility_actions =
    NK_ACCESSIBILITY_CAN_ACTIVATE | NK_ACCESSIBILITY_CAN_FOCUS | NK_ACCESSIBILITY_CAN_SET_VALUE |
    NK_ACCESSIBILITY_CAN_SET_SELECTION | NK_ACCESSIBILITY_CAN_INCREMENT |
    NK_ACCESSIBILITY_CAN_DECREMENT | NK_ACCESSIBILITY_CAN_SCROLL_FORWARD |
    NK_ACCESSIBILITY_CAN_SCROLL_BACKWARD | NK_ACCESSIBILITY_CAN_MOVE_NEXT |
    NK_ACCESSIBILITY_CAN_MOVE_PREVIOUS | NK_ACCESSIBILITY_CAN_TOGGLE | NK_ACCESSIBILITY_CAN_SELECT |
    NK_ACCESSIBILITY_CAN_DESELECT | NK_ACCESSIBILITY_CAN_EXPAND | NK_ACCESSIBILITY_CAN_COLLAPSE |
    NK_ACCESSIBILITY_CAN_DISMISS | NK_ACCESSIBILITY_CAN_SHOW_CONTEXT_MENU |
    NK_ACCESSIBILITY_CAN_SCROLL_INTO_VIEW;

static bool copy_web_accessibility_node(const nk_accessibility_node &node,
                                 const WebAccessibilityTree::Check &check,
                                 WebAccessibilityNode &copy) {
    const auto invalid_node = [](const char *message) {
        nk::core::set_error(message);
        return false;
    };
    nk::core::clear_error();
    uint32_t value_codepoints = 0;
    if (!decode_utf8(node.value, &value_codepoints))
        return invalid_node("Web accessibility node value is not valid UTF-8");
    if (!decode_utf8(node.label, nullptr))
        return invalid_node("Web accessibility node label is not valid UTF-8");
    if (node.struct_size < sizeof(node))
        return invalid_node("Web accessibility node struct is too small");
    if (node.id == NK_ACCESSIBILITY_ROOT)
        return invalid_node("Web accessibility node ID is the reserved root ID");
    if (node.role > NK_ACCESSIBILITY_ALERT)
        return invalid_node("Web accessibility node role is invalid");
    if (node.orientation > NK_ACCESSIBILITY_ORIENTATION_VERTICAL)
        return invalid_node("Web accessibility node orientation is invalid");
    if (node.states & ~web_accessibility_states)
        return invalid_node("Web accessibility node has unknown state flags");
    if (node.actions & ~web_accessibility_actions)
        return invalid_node("Web accessibility node has unknown action flags");
    if (node.flags & ~nk::core::accessibility_node_flags)
        return invalid_node("Web accessibility node has unknown node flags");
    if (!std::isfinite(node.x) || !std::isfinite(node.y) || !std::isfinite(node.width) ||
        !std::isfinite(node.height) || node.width < 0 || node.height < 0 ||
        !nk::core::accessibility_clip_valid(node))
        return invalid_node("Web accessibility node geometry is invalid");
    if (!std::isfinite(node.numeric_value) || !std::isfinite(node.numeric_minimum) ||
        !std::isfinite(node.numeric_maximum))
        return invalid_node("Web accessibility node numeric metadata is invalid");
    if (node.role == NK_ACCESSIBILITY_SLIDER &&
        (node.numeric_minimum > node.numeric_maximum || node.numeric_value < node.numeric_minimum ||
         node.numeric_value > node.numeric_maximum))
        return invalid_node("Web accessibility slider value is outside its range");

    const uint64_t text_end = static_cast<uint64_t>(node.text_start) + value_codepoints;
    const bool no_selection = node.selection_start == NK_ACCESSIBILITY_TEXT_POSITION_NONE &&
                              node.selection_end == NK_ACCESSIBILITY_TEXT_POSITION_NONE;
    const bool valid_selection = node.selection_start != NK_ACCESSIBILITY_TEXT_POSITION_NONE &&
                                 node.selection_end != NK_ACCESSIBILITY_TEXT_POSITION_NONE &&
                                 node.selection_start <= node.selection_end &&
                                 node.selection_start >= node.text_start &&
                                 node.selection_end <= text_end;
    if (text_end > node.document_length)
        return invalid_node("Web accessibility node value exceeds its document length");
    if (!no_selection && !valid_selection)
        return invalid_node("Web accessibility node selection is invalid");
    if (node.parent_id != NK_ACCESSIBILITY_ROOT && !check.exists(node.parent_id))
        return invalid_node("Web accessibility node parent is missing");
    if (!check.may_attach(node.id, node.parent_id))
        return invalid_node("Web accessibility node contains an ancestor cycle");

    copy.id = node.id;
    copy.parent = node.parent_id;
    copy.child_index = node.child_index;
    copy.role = node.role;
    copy.states = node.states;
    copy.actions = node.actions;
    copy.flags = node.flags;
    copy.x = node.x;
    copy.y = node.y;
    copy.width = node.width;
    copy.height = node.height;
    copy.clip_x = node.clip_x;
    copy.clip_y = node.clip_y;
    copy.clip_width = node.clip_width;
    copy.clip_height = node.clip_height;
    copy.label = node.label ? node.label : "";
    copy.value = node.value ? node.value : "";
    copy.numeric_value = node.numeric_value;
    copy.numeric_minimum = node.numeric_minimum;
    copy.numeric_maximum = node.numeric_maximum;
    copy.text_start = node.text_start;
    copy.document_length = node.document_length;
    copy.selection_start = node.selection_start;
    copy.selection_end = node.selection_end;
    copy.set_size = node.set_size;
    copy.position_in_set = node.position_in_set;
    copy.row_count = node.row_count;
    copy.column_count = node.column_count;
    copy.row_index = node.row_index;
    copy.column_index = node.column_index;
    copy.row_span = node.row_span;
    copy.column_span = node.column_span;
    copy.hierarchy_level = node.hierarchy_level;
    copy.orientation = node.orientation;
    return true;
}

constexpr WebAccessibilityActionSpec web_accessibility_action_specs[] = {
    {NK_ACCESSIBILITY_ACTION_ACTIVATE, NK_ACCESSIBILITY_CAN_ACTIVATE, "activate"},
    {NK_ACCESSIBILITY_ACTION_FOCUS, NK_ACCESSIBILITY_CAN_FOCUS, "focus"},
    {NK_ACCESSIBILITY_ACTION_CLEAR_FOCUS, NK_ACCESSIBILITY_CAN_FOCUS, "clear_focus"},
    {NK_ACCESSIBILITY_ACTION_SET_VALUE, NK_ACCESSIBILITY_CAN_SET_VALUE, "set_value"},
    {NK_ACCESSIBILITY_ACTION_SET_SELECTION, NK_ACCESSIBILITY_CAN_SET_SELECTION, "set_selection"},
    {NK_ACCESSIBILITY_ACTION_INCREMENT, NK_ACCESSIBILITY_CAN_INCREMENT, "increment"},
    {NK_ACCESSIBILITY_ACTION_DECREMENT, NK_ACCESSIBILITY_CAN_DECREMENT, "decrement"},
    {NK_ACCESSIBILITY_ACTION_SCROLL_FORWARD, NK_ACCESSIBILITY_CAN_SCROLL_FORWARD, "scroll_forward"},
    {NK_ACCESSIBILITY_ACTION_SCROLL_BACKWARD, NK_ACCESSIBILITY_CAN_SCROLL_BACKWARD,
     "scroll_backward"},
    {NK_ACCESSIBILITY_ACTION_MOVE_NEXT, NK_ACCESSIBILITY_CAN_MOVE_NEXT, "move_next"},
    {NK_ACCESSIBILITY_ACTION_MOVE_PREVIOUS, NK_ACCESSIBILITY_CAN_MOVE_PREVIOUS, "move_previous"},
    {NK_ACCESSIBILITY_ACTION_TOGGLE, NK_ACCESSIBILITY_CAN_TOGGLE, "toggle"},
    {NK_ACCESSIBILITY_ACTION_SELECT, NK_ACCESSIBILITY_CAN_SELECT, "select"},
    {NK_ACCESSIBILITY_ACTION_DESELECT, NK_ACCESSIBILITY_CAN_DESELECT, "deselect"},
    {NK_ACCESSIBILITY_ACTION_EXPAND, NK_ACCESSIBILITY_CAN_EXPAND, "expand"},
    {NK_ACCESSIBILITY_ACTION_COLLAPSE, NK_ACCESSIBILITY_CAN_COLLAPSE, "collapse"},
    {NK_ACCESSIBILITY_ACTION_DISMISS, NK_ACCESSIBILITY_CAN_DISMISS, "dismiss"},
    {NK_ACCESSIBILITY_ACTION_SHOW_CONTEXT_MENU, NK_ACCESSIBILITY_CAN_SHOW_CONTEXT_MENU,
     "show_context_menu"},
    {NK_ACCESSIBILITY_ACTION_SCROLL_INTO_VIEW, NK_ACCESSIBILITY_CAN_SCROLL_INTO_VIEW,
     "scroll_into_view"},
};

static nk_accessibility_actions web_accessibility_action_bit(nk_accessibility_action action) {
    for (const auto &spec : web_accessibility_action_specs)
        if (spec.action == action)
            return spec.bit;
    return 0;
}

static const char *web_accessibility_role_name(nk_accessibility_role role) {
    switch (role) {
    case NK_ACCESSIBILITY_GROUP:
        return "group";
    case NK_ACCESSIBILITY_BUTTON:
        return "button";
    case NK_ACCESSIBILITY_CHECKBOX:
        return "checkbox";
    case NK_ACCESSIBILITY_RADIO:
        return "radio";
    case NK_ACCESSIBILITY_TEXT:
        return "text";
    case NK_ACCESSIBILITY_TEXT_FIELD:
        return "text_field";
    case NK_ACCESSIBILITY_LINK:
        return "link";
    case NK_ACCESSIBILITY_IMAGE:
        return "image";
    case NK_ACCESSIBILITY_HEADING:
        return "heading";
    case NK_ACCESSIBILITY_LIST:
        return "list";
    case NK_ACCESSIBILITY_LIST_ITEM:
        return "list_item";
    case NK_ACCESSIBILITY_SLIDER:
        return "slider";
    case NK_ACCESSIBILITY_SCROLL_AREA:
        return "scroll_area";
    case NK_ACCESSIBILITY_DIALOG:
        return "dialog";
    case NK_ACCESSIBILITY_MENU:
        return "menu";
    case NK_ACCESSIBILITY_MENU_BAR:
        return "menu_bar";
    case NK_ACCESSIBILITY_MENU_ITEM:
        return "menu_item";
    case NK_ACCESSIBILITY_TAB_LIST:
        return "tab_list";
    case NK_ACCESSIBILITY_TAB:
        return "tab";
    case NK_ACCESSIBILITY_TAB_PANEL:
        return "tab_panel";
    case NK_ACCESSIBILITY_SWITCH:
        return "switch";
    case NK_ACCESSIBILITY_PROGRESS_BAR:
        return "progress_bar";
    case NK_ACCESSIBILITY_COMBO_BOX:
        return "combo_box";
    case NK_ACCESSIBILITY_COLLECTION:
        return "collection";
    case NK_ACCESSIBILITY_COLLECTION_ITEM:
        return "collection_item";
    case NK_ACCESSIBILITY_GRID:
        return "grid";
    case NK_ACCESSIBILITY_ROW:
        return "row";
    case NK_ACCESSIBILITY_CELL:
        return "cell";
    case NK_ACCESSIBILITY_COLUMN_HEADER:
        return "column_header";
    case NK_ACCESSIBILITY_ROW_HEADER:
        return "row_header";
    case NK_ACCESSIBILITY_TREE:
        return "tree";
    case NK_ACCESSIBILITY_TREE_ITEM:
        return "tree_item";
    case NK_ACCESSIBILITY_SEPARATOR:
        return "separator";
    case NK_ACCESSIBILITY_TOOLBAR:
        return "toolbar";
    case NK_ACCESSIBILITY_STATUS:
        return "status";
    case NK_ACCESSIBILITY_ALERT:
        return "alert";
    default:
        return "group";
    }
}

static const char *web_accessibility_orientation_name(nk_accessibility_orientation orientation) {
    switch (orientation) {
    case NK_ACCESSIBILITY_ORIENTATION_HORIZONTAL:
        return "horizontal";
    case NK_ACCESSIBILITY_ORIENTATION_VERTICAL:
        return "vertical";
    default:
        return nullptr;
    }
}

static void publish_web_accessibility(WebSurfaceResource &surface,
                               const WebAccessibilityTree::Change *change,
                               std::initializer_list<nk_accessibility_node_id> also);

static void publish_web_accessibility_thunk(void *surface, const void *change,
                                     std::initializer_list<nk_accessibility_node_id> also) {
    publish_web_accessibility(*static_cast<WebSurfaceResource *>(surface),
                              static_cast<const WebAccessibilityTree::Change *>(change), also);
}

/*
 * Sends the JavaScript host what changed: the nodes `change` added or set, the nodes in `also`
 * (whose rendering depends on more than their own record, as focus), the ids it removed and the
 * children of the parents it reordered; every node when the host holds none yet. An empty tree is
 * cleared.
 */
static void publish_web_accessibility(WebSurfaceResource &surface,
                               const WebAccessibilityTree::Change *change,
                               std::initializer_list<nk_accessibility_node_id> also) {
    nk::web_hooks::accessibility_publish = &publish_web_accessibility_thunk;
    nk::web_hooks::accessibility_clear = &nk::web::clear_accessibility_tree;
    nk::web_hooks::accessibility_visible = &nk::web::set_accessibility_visible;
    const auto &tree = surface.accessibility;
    if (tree.nodes.empty()) {
        if (surface.accessibility_shown)
            nk::web::clear_accessibility_tree(surface.handle);
        surface.accessibility_shown = false;
        return;
    }
    auto window = get_window(surface.parent);
    if (!window)
        return;
    const bool reset = !surface.accessibility_shown;
    std::vector<nk::web::AccessibilityNodeView> nodes;
    std::vector<nk::web::AccessibilityOrder> order;
    const auto append_node = [&](const WebAccessibilityNode &node) {
        nodes.push_back({&node, web_accessibility_role_name(node.role), node.label.c_str(),
                         node.value.c_str(), web_accessibility_orientation_name(node.orientation),
                         node.text_ranges.data(), static_cast<uint32_t>(node.text_ranges.size())});
    };
    const auto append_order = [&](nk_accessibility_node_id parent) {
        const auto &children = tree.children(parent);
        order.push_back({parent, children.data(), static_cast<uint32_t>(children.size())});
    };
    if (reset) {
        nodes.reserve(tree.nodes.size());
        append_order(NK_ACCESSIBILITY_ROOT);
        for (const auto &[id, node] : tree.nodes) {
            append_node(node);
            if (!tree.children(id).empty())
                append_order(id);
        }
    } else {
        std::unordered_set<nk_accessibility_node_id> seen;
        const auto add = [&](nk_accessibility_node_id id) {
            const auto found = tree.nodes.find(id);
            if (found != tree.nodes.end() && seen.insert(id).second)
                append_node(found->second);
        };
        if (change) {
            nodes.reserve(change->added.size() + change->updated.size() + also.size());
            order.reserve(change->reordered.size());
            for (const auto id : change->added)
                add(id);
            for (const auto id : change->updated)
                add(id);
            for (const auto parent : change->reordered)
                append_order(parent);
        }
        for (const auto id : also)
            add(id);
    }
    const auto *removed = !reset && change ? &change->removed : nullptr;
    const bool visible = surface.visible && window->visible;
    nk::web::set_accessibility_tree(
        window->selector.c_str(), window->handle, surface.handle, surface.width, surface.height,
        visible, surface.accessibility_focus, reset, nodes, order, removed,
        web_accessibility_action_specs, std::size(web_accessibility_action_specs));
    surface.accessibility_shown = true;
}

static nk_result emit_web_accessibility_action(
    WebSurfaceResource &surface, nk_accessibility_node_id node, nk_accessibility_action action,
    const std::string &value = {},
    nk_accessibility_text_position selection_start = NK_ACCESSIBILITY_TEXT_POSITION_NONE,
    nk_accessibility_text_position selection_end = NK_ACCESSIBILITY_TEXT_POSITION_NONE,
    nk_accessibility_text_granularity granularity = 0) noexcept {
    return nk::core::callback_boundary_or<nk_result>(NK_ERROR_UNKNOWN, [&]() -> nk_result {
        const auto found = surface.accessibility.nodes.find(node);
        const auto required = web_accessibility_action_bit(action);
        if (found == surface.accessibility.nodes.end() || !required ||
            !(found->second.actions & required))
            return NK_ERROR_UNSUPPORTED;
        const auto previous_focus = surface.accessibility_focus;
        if (action == NK_ACCESSIBILITY_ACTION_FOCUS)
            surface.accessibility_focus = node;
        else if (action == NK_ACCESSIBILITY_ACTION_CLEAR_FOCUS &&
                 surface.accessibility_focus == node)
            surface.accessibility_focus = NK_ACCESSIBILITY_ROOT;
        nk_accessibility_action_event payload{};
        payload.node_id = node;
        payload.action = action;
        payload.value_offset = value.empty() ? 0u : sizeof(payload);
        payload.value_length = static_cast<uint32_t>(value.size());
        payload.selection_start = selection_start;
        payload.selection_end = selection_end;
        payload.granularity = granularity;
        nk::core::QueuedEvent event;
        event.kind = NK_EVENT_ACCESSIBILITY_ACTION;
        event.source = surface.handle;
        event.data.resize(sizeof(payload) + value.size() + (value.empty() ? 0u : 1u));
        std::memcpy(event.data.data(), &payload, sizeof(payload));
        if (!value.empty())
            std::memcpy(event.data.data() + sizeof(payload), value.c_str(), value.size() + 1);
        const auto result = nk::core::push_event(std::move(event));
        if (result == NK_OK && (action == NK_ACCESSIBILITY_ACTION_FOCUS ||
                                action == NK_ACCESSIBILITY_ACTION_CLEAR_FOCUS))
            if (nk::web_hooks::accessibility_publish)
                nk::web_hooks::accessibility_publish(&surface, nullptr, {previous_focus, node});
        return result;
    });
}

void on_accessibility_action(const nk::web::AccessibilityActionEvent &event, void *user_data) {
    nk::core::callback_boundary([&] {
        auto *window = static_cast<WebWindowResource *>(user_data);
        if (!window || !nk::core::is_runtime_generation(window->generation))
            return;
        auto surface = get_surface(event.surface);
        if (!surface || surface->parent != window->handle)
            return;
        const std::string value = event.value ? event.value : "";
        emit_web_accessibility_action(*surface, event.node, event.action, value,
                                      event.selection_start, event.selection_end,
                                      event.granularity);
    });
}

} // namespace nk::web_backend

using namespace nk::web_backend;

extern "C" {

nk_result NK_CALL nk_surface_accessibility_set_node(nk_handle handle,
                                                    const nk_accessibility_node *node) {
    return nk::core::result_boundary(
        "unexpected error while setting a Web accessibility node", [&]() -> nk_result {
            if (const auto result = nk::core::require_ui_thread(); result != NK_OK)
                return result;
            auto surface = get_surface(handle);
            if (!surface)
                return invalid_handle("invalid web accessibility surface handle");
            if (!node)
                return invalid_argument("Web accessibility node is missing");
            WebAccessibilityTree::Check check(surface->accessibility);
            std::vector<WebAccessibilityNode> set_nodes(1);
            if (!copy_web_accessibility_node(*node, check, set_nodes[0]))
                return NK_ERROR_INVALID_ARGUMENT;
            const auto change = surface->accessibility.apply(check.removed(), set_nodes);
            publish_web_accessibility(*surface, &change, {});
            return NK_OK;
        });
}

nk_result NK_CALL nk_surface_accessibility_remove_node(nk_handle handle,
                                                       nk_accessibility_node_id node) {
    return nk::core::result_boundary(
        "unexpected error while removing a Web accessibility node", [&]() -> nk_result {
            if (const auto result = nk::core::require_ui_thread(); result != NK_OK)
                return result;
            auto surface = get_surface(handle);
            if (!surface)
                return invalid_handle("invalid web accessibility surface handle");
            if (!node ||
                surface->accessibility.nodes.find(node) == surface->accessibility.nodes.end())
                return invalid_argument("invalid or unknown Web accessibility node");
            WebAccessibilityTree::Check check(surface->accessibility);
            check.remove(node);
            std::vector<WebAccessibilityNode> none;
            const auto change = surface->accessibility.apply(check.removed(), none);
            if (surface->accessibility.nodes.find(surface->accessibility_focus) ==
                surface->accessibility.nodes.end())
                surface->accessibility_focus = NK_ACCESSIBILITY_ROOT;
            publish_web_accessibility(*surface, &change, {});
            return NK_OK;
        });
}

nk_result NK_CALL nk_surface_accessibility_clear(nk_handle handle) {
    return nk::core::result_boundary(
        "unexpected error while clearing Web accessibility nodes", [&]() -> nk_result {
            if (const auto result = nk::core::require_ui_thread(); result != NK_OK)
                return result;
            auto surface = get_surface(handle);
            if (!surface)
                return invalid_handle("invalid web accessibility surface handle");
            surface->accessibility.clear();
            surface->accessibility_focus = NK_ACCESSIBILITY_ROOT;
            publish_web_accessibility(*surface, nullptr, {});
            return NK_OK;
        });
}

nk_result NK_CALL nk_surface_accessibility_set_focus(nk_handle handle,
                                                     nk_accessibility_node_id node) {
    return nk::core::result_boundary(
        "unexpected error while focusing a Web accessibility node", [&]() -> nk_result {
            if (const auto result = nk::core::require_ui_thread(); result != NK_OK)
                return result;
            auto surface = get_surface(handle);
            if (!surface)
                return invalid_handle("invalid web accessibility surface handle");
            if (node != NK_ACCESSIBILITY_ROOT &&
                surface->accessibility.nodes.find(node) == surface->accessibility.nodes.end())
                return invalid_argument("cannot focus an unknown Web accessibility node");
            const auto previous = surface->accessibility_focus;
            surface->accessibility_focus = node;
            publish_web_accessibility(*surface, nullptr, {previous, node});
            return NK_OK;
        });
}

nk_result NK_CALL nk_surface_accessibility_update(nk_handle handle,
                                                  const nk_accessibility_update *update) {
    return nk::core::result_boundary(
        "unexpected error while updating Web accessibility nodes", [&]() -> nk_result {
            if (const auto result = nk::core::require_ui_thread(); result != NK_OK)
                return result;
            auto surface = get_surface(handle);
            if (!surface)
                return invalid_handle("invalid web accessibility surface handle");
            if (!update || update->struct_size < sizeof(*update) ||
                (update->flags & ~NK_ACCESSIBILITY_UPDATE_FOCUS) ||
                (update->node_count && !update->nodes) ||
                (update->removed_node_count && !update->removed_nodes))
                return invalid_argument("invalid Web accessibility update");
            // Checked in full before anything changes, so an invalid update leaves the tree as it
            // was.
            WebAccessibilityTree::Check check(surface->accessibility);
            for (uint32_t index = 0; index < update->removed_node_count; ++index)
                if (!check.remove(update->removed_nodes[index]))
                    return invalid_argument("Web accessibility update removes an unknown node");
            std::vector<WebAccessibilityNode> set_nodes(update->node_count);
            for (uint32_t index = 0; index < update->node_count; ++index) {
                const auto &node = update->nodes[index];
                if (!copy_web_accessibility_node(node, check, set_nodes[index]))
                    return NK_ERROR_INVALID_ARGUMENT;
                check.set(node.id, node.parent_id);
            }
            if ((update->flags & NK_ACCESSIBILITY_UPDATE_FOCUS) &&
                update->focus != NK_ACCESSIBILITY_ROOT && !check.exists(update->focus))
                return invalid_argument("Web accessibility update focuses an unknown node");
            const auto change = surface->accessibility.apply(check.removed(), set_nodes);
            const auto previous_focus = surface->accessibility_focus;
            if (update->flags & NK_ACCESSIBILITY_UPDATE_FOCUS)
                surface->accessibility_focus = update->focus;
            else if (surface->accessibility_focus != NK_ACCESSIBILITY_ROOT &&
                     surface->accessibility.nodes.find(surface->accessibility_focus) ==
                         surface->accessibility.nodes.end())
                surface->accessibility_focus = NK_ACCESSIBILITY_ROOT;
            if (previous_focus != surface->accessibility_focus)
                publish_web_accessibility(*surface, &change,
                                          {previous_focus, surface->accessibility_focus});
            else
                publish_web_accessibility(*surface, &change, {});
            return NK_OK;
        });
}

nk_result NK_CALL nk_surface_accessibility_set_text_ranges(
    nk_handle handle, nk_accessibility_node_id node, const nk_accessibility_text_range *ranges,
    uint32_t range_count) {
    return nk::core::result_boundary(
        "unexpected error while setting Web accessibility text ranges", [&]() -> nk_result {
            if (const auto result = nk::core::require_ui_thread(); result != NK_OK)
                return result;
            auto surface = get_surface(handle);
            if (!surface)
                return invalid_handle("invalid web accessibility surface handle");
            const auto found = surface->accessibility.nodes.find(node);
            if (!node || found == surface->accessibility.nodes.end() || (range_count && !ranges))
                return invalid_argument("invalid Web accessibility text ranges");
            std::vector<WebAccessibilityTextRange> copy;
            copy.reserve(range_count);
            nk_accessibility_text_position previous = 0;
            for (uint32_t index = 0; index < range_count; ++index) {
                const auto &range = ranges[index];
                if (range.start >= range.end || range.start < previous ||
                    range.end > found->second.document_length || !std::isfinite(range.x) ||
                    !std::isfinite(range.y) || !std::isfinite(range.width) ||
                    !std::isfinite(range.height) || range.width < 0 || range.height < 0)
                    return invalid_argument("invalid or unordered Web accessibility text ranges");
                copy.push_back(
                    {range.start, range.end, range.x, range.y, range.width, range.height});
                previous = range.end;
            }
            found->second.text_ranges = std::move(copy);
            publish_web_accessibility(*surface, nullptr, {node});
            return NK_OK;
        });
}

} // extern "C"
