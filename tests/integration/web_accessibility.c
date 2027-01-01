#include "nativekit.h"
#include "nativekit_accessibility.h"
#include "nativekit_graphics.h"
#include "nativekit_input.h"
#include "nativekit_window.h"

#include <assert.h>
#include <stdint.h>

#ifdef __EMSCRIPTEN__
#include <emscripten/emscripten.h>
#endif

static nk_accessibility_node make_node(uint32_t id, uint32_t parent, uint32_t role,
                                       uint32_t actions, const char *label, const char *value) {
    nk_accessibility_node node = {0};
    node.struct_size = sizeof(node);
    node.id = id;
    node.parent_id = parent;
    node.role = role;
    node.states = NK_ACCESSIBILITY_FOCUSABLE;
    node.actions = actions;
    node.width = 160;
    node.height = 32;
    node.label = label;
    node.value = value;
    node.document_length = value ? 5 : 0;
    node.selection_start = value ? 1 : NK_ACCESSIBILITY_TEXT_POSITION_NONE;
    node.selection_end = value ? 3 : NK_ACCESSIBILITY_TEXT_POSITION_NONE;
    return node;
}

int main(void) {
    nk_init_options init = {0};
    init.struct_size = sizeof(init);
    init.api_version = NK_API_VERSION;
    assert(nk_init(&init) == NK_OK);
    assert((nk_get_capabilities() & NK_CAP_ACCESSIBILITY) != 0);

    nk_window_options window_options = {0};
    window_options.struct_size = sizeof(window_options);
    window_options.width = 320;
    window_options.height = 240;
    nk_window window = NK_INVALID_HANDLE;
    assert(nk_window_create(&window_options, &window) == NK_OK);

    nk_window second_window = NK_INVALID_HANDLE;
    window_options.flags = NK_WINDOW_HIDDEN;
    assert(nk_window_create(&window_options, &second_window) == NK_OK);
    assert(nk_window_set_opacity(second_window, 0.5f) == NK_OK);
#ifdef __EMSCRIPTEN__
    // Consecutive size queries reuse the measurement until a resize notification.
    EM_ASM({
        const canvas = document.querySelector("canvas[data-nativekit-owned='1']");
        window.nkMeasuredCanvas = canvas;
        window.nkSizeReads = 0;
        canvas.getBoundingClientRect = function() {
            ++window.nkSizeReads;
            return Element.prototype.getBoundingClientRect.call(this);
        };
        window.dispatchEvent(new Event("resize"));
    });
    int32_t width, height;
    assert(nk_window_get_size(second_window, &width, &height) == NK_OK);
    assert(nk_window_get_size(second_window, &width, &height) == NK_OK);
    // clang-format off
    assert(EM_ASM_INT({
        delete window.nkMeasuredCanvas.getBoundingClientRect;
        return window.nkSizeReads === 1 ? 1 : 0;
    }) == 1);
    // clang-format on
    assert(EM_ASM_INT({
               const owned = document.querySelectorAll("canvas[data-nativekit-owned='1']");
               return owned.length >= 1 && owned[0].style.opacity == "0.5" ? 1 : 0;
           }) == 1);
#endif

    nk_surface_options surface_options = {0};
    surface_options.struct_size = sizeof(surface_options);
    surface_options.api = NK_GRAPHICS_OPENGL_ES;
    surface_options.width = 320;
    surface_options.height = 240;
    nk_surface surface = NK_INVALID_HANDLE;
    assert(nk_surface_create(window, &surface_options, &surface) == NK_OK);
    nk_surface shared_surface = NK_INVALID_HANDLE;
    surface_options.share_surface = surface;
    assert(nk_surface_create(window, &surface_options, &shared_surface) == NK_OK);
    assert(nk_surface_make_current(shared_surface) == NK_OK);

    nk_accessibility_node root = make_node(1, NK_ACCESSIBILITY_ROOT, NK_ACCESSIBILITY_GROUP,
                                           NK_ACCESSIBILITY_CAN_FOCUS, "Document", NULL);
    nk_accessibility_node button =
        make_node(2, 1, NK_ACCESSIBILITY_BUTTON,
                  NK_ACCESSIBILITY_CAN_ACTIVATE | NK_ACCESSIBILITY_CAN_FOCUS, "Continue", NULL);
    nk_accessibility_node field =
        make_node(3, 1, NK_ACCESSIBILITY_TEXT_FIELD,
                  NK_ACCESSIBILITY_CAN_FOCUS | NK_ACCESSIBILITY_CAN_SET_VALUE |
                      NK_ACCESSIBILITY_CAN_SET_SELECTION,
                  "Name", "Hello");
    assert(nk_surface_accessibility_set_node(surface, &root) == NK_OK);
    assert(nk_surface_accessibility_set_node(surface, &button) == NK_OK);
    assert(nk_surface_accessibility_set_node(surface, &field) == NK_OK);
    assert(nk_surface_accessibility_set_focus(surface, 2) == NK_OK);
    nk_accessibility_text_range range = {0, 5, 0, 0, 80, 24};
    assert(nk_surface_accessibility_set_text_ranges(surface, 3, &range, 1) == NK_OK);

#ifdef __EMSCRIPTEN__
    /* Updates patch the DOM in place: an element stays while its node does, and children follow
       child_index. */
    // clang-format off
    assert(EM_ASM_INT({
        const parent = document.querySelector("[data-nativekit-accessibility-node='1']");
        const ids = Array.from(parent.children).map(element => element.dataset.nativekitAccessibilityNode).join(",");
        window.nkAccessibilityContainer = parent.parentElement;
        window.nkAccessibilityObserver = parent.parentElement._nkResizeObserver;
        window.nkAccessibilityLayout = parent.parentElement._nkLayout;
        window.nkAccessibilityButton = document.querySelector("[data-nativekit-accessibility-node='2']");
        return ids === "2,3" ? 1 : 0;
    }) == 1);
    // clang-format on
    nk_accessibility_node renamed = button;
    renamed.label = "Go";
    renamed.child_index = 5;
    nk_accessibility_update update = {0};
    update.struct_size = sizeof(update);
    update.nodes = &renamed;
    update.node_count = 1;
    assert(nk_surface_accessibility_update(surface, &update) == NK_OK);
    // clang-format off
    assert(EM_ASM_INT({
        const button = document.querySelector("[data-nativekit-accessibility-node='2']");
        const parent = document.querySelector("[data-nativekit-accessibility-node='1']");
        const ids = Array.from(parent.children).map(element => element.dataset.nativekitAccessibilityNode).join(",");
        return button === window.nkAccessibilityButton && button.getAttribute("aria-label") === "Go" &&
               ids === "3,2" ? 1 : 0;
    }) == 1);
    // clang-format on
    // The host must preserve small slider values and own the label after the call.
    char label[] = "Volume";
    nk_accessibility_node slider = make_node(4, 1, NK_ACCESSIBILITY_SLIDER, 0, label, NULL);
    slider.orientation = NK_ACCESSIBILITY_ORIENTATION_VERTICAL;
    slider.set_size = 7;
    slider.position_in_set = 2;
    slider.numeric_minimum = -1;
    slider.numeric_maximum = 1;
    slider.numeric_value = 0.000000125;
    assert(nk_surface_accessibility_set_node(surface, &slider) == NK_OK);
    label[0] = 'X';
    // clang-format off
    assert(EM_ASM_INT({
        const slider = document.querySelector("[data-nativekit-accessibility-node='4']");
        return slider.getAttribute("aria-label") === "Volume" &&
               slider.getAttribute("aria-orientation") === "vertical" &&
               slider.getAttribute("aria-setsize") === "7" &&
               slider.getAttribute("aria-posinset") === "2" &&
               Number(slider.getAttribute("aria-valuenow")) === 0.000000125 &&
               slider.getAttribute("aria-valuemin") === "-1" &&
               slider.getAttribute("aria-valuemax") === "1" ? 1 : 0;
    }) == 1);
    // clang-format on
    assert(nk_surface_accessibility_remove_node(surface, 4) == NK_OK);
    // Resetting properties must also clear their attributes on the retained element.
    renamed.states |= NK_ACCESSIBILITY_BUSY;
    renamed.x = 2.5f;
    assert(nk_surface_accessibility_update(surface, &update) == NK_OK);
    // clang-format off
    assert(EM_ASM_INT({
        const button = window.nkAccessibilityButton;
        const field = document.querySelector("[data-nativekit-accessibility-node='3']");
        const uncanceled = (target, key) => target.dispatchEvent(
            new KeyboardEvent("keydown", {key: key, bubbles: true, cancelable: true}));
        const ranges = JSON.parse(field.getAttribute("data-nativekit-accessibility-text-ranges"));
        return ranges.length === 1 && ranges[0].start === 0 && ranges[0].end === 5 &&
               ranges[0].width === 80 && ranges[0].height === 24 &&
               uncanceled(button, "Enter") && uncanceled(button, " ") && uncanceled(field, "ArrowLeft") &&
               button.getAttribute("aria-busy") === "true" && button._nkNode.x === 2.5 &&
               field.selectionStart === 1 && field.selectionEnd === 3 ? 1 : 0;
    }) == 1);
    // clang-format on
    renamed.states &= ~NK_ACCESSIBILITY_BUSY;
    renamed.label = "";
    assert(nk_surface_accessibility_update(surface, &update) == NK_OK);
    // clang-format off
    assert(EM_ASM_INT({
        const button = window.nkAccessibilityButton;
        return button.isConnected && !button.hasAttribute("aria-busy") &&
               !button.hasAttribute("aria-label") ? 1 : 0;
    }) == 1);
    // clang-format on
    renamed.label = "Go";
    assert(nk_surface_accessibility_update(surface, &update) == NK_OK);
    const nk_accessibility_node_id removed = 3;
    update.nodes = NULL;
    update.node_count = 0;
    update.removed_nodes = &removed;
    update.removed_node_count = 1;
    assert(nk_surface_accessibility_update(surface, &update) == NK_OK);
    // clang-format off
    assert(EM_ASM_INT({
        return !document.querySelector("[data-nativekit-accessibility-node='3']") &&
               document.querySelector("[data-nativekit-accessibility-node='2']") === window.nkAccessibilityButton
                   ? 1 : 0;
    }) == 1);
    // clang-format on

    /* Relative bounds nest: a row is placed in the content, which moves alone when it scrolls,
       inside a viewport that clips it. */
    nk_accessibility_node scroll[3];
    scroll[0] = make_node(10, 1, NK_ACCESSIBILITY_SCROLL_AREA, 0, "Viewport", NULL);
    scroll[0].child_index = 9;
    scroll[0].x = 10;
    scroll[0].y = 20;
    scroll[0].width = 100;
    scroll[0].height = 50;
    scroll[0].flags =
        NK_ACCESSIBILITY_NODE_RELATIVE_BOUNDS | NK_ACCESSIBILITY_NODE_CLIPS_VERTICALLY;
    scroll[0].clip_width = 100;
    scroll[0].clip_height = 50;
    scroll[1] = make_node(11, 10, NK_ACCESSIBILITY_GROUP, 0, "Content", NULL);
    scroll[1].width = 100;
    scroll[1].height = 200;
    scroll[1].flags = NK_ACCESSIBILITY_NODE_RELATIVE_BOUNDS;
    scroll[2] =
        make_node(12, 11, NK_ACCESSIBILITY_BUTTON, NK_ACCESSIBILITY_CAN_ACTIVATE, "Row", NULL);
    scroll[2].x = 5;
    scroll[2].y = 30;
    scroll[2].width = 150;
    scroll[2].height = 40;
    scroll[2].flags = NK_ACCESSIBILITY_NODE_RELATIVE_BOUNDS;
    update.nodes = scroll;
    update.node_count = 3;
    update.removed_nodes = NULL;
    update.removed_node_count = 0;
    assert(nk_surface_accessibility_update(surface, &update) == NK_OK);
    // clang-format off
    assert(EM_ASM_INT({
        const at = id => document.querySelector("[data-nativekit-accessibility-node='" + id + "']");
        const viewport = at(10).getBoundingClientRect();
        const row = at(12).getBoundingClientRect();
        window.nkScrollChanges = new MutationObserver(() => {});
        window.nkScrollChanges.observe(at(11), {subtree: true, attributes: true, characterData: true});
        const scale = viewport.width / 100;
        const near = (a, b) => Math.abs(a - b) < 0.5;
        return near(row.left - viewport.left, 5 * scale) && near(row.top - viewport.top, 30 * scale) &&
               getComputedStyle(at(10)).overflowY === "clip" && getComputedStyle(at(10)).overflowX !== "clip"
                   ? 1 : 0;
    }) == 1);
    // clang-format on
    nk_accessibility_node scrolled = scroll[1];
    scrolled.y = -25;
    update.nodes = &scrolled;
    update.node_count = 1;
    assert(nk_surface_accessibility_update(surface, &update) == NK_OK);
    // clang-format off
    assert(EM_ASM_INT({
        const at = id => document.querySelector("[data-nativekit-accessibility-node='" + id + "']");
        const viewport = at(10).getBoundingClientRect();
        const row = at(12).getBoundingClientRect();
        const scale = viewport.width / 100;
        const container = window.nkAccessibilityContainer;
        const changes = window.nkScrollChanges.takeRecords();
        window.nkScrollChanges.disconnect();
        if (!changes.length || changes.some(change => change.attributeName !== "style"))
            return 0;
        if (!container._nkLayout || container._nkLayout !== window.nkAccessibilityLayout ||
            container._nkResizeObserver !== window.nkAccessibilityObserver)
            return 0;
        if (Math.abs(row.top - viewport.top - 5 * scale) >= 0.5)
            return 0;
        // The original listener must lay out nodes added after it was registered, at their latest bounds.
        at(11).style.top = "0px";
        window.dispatchEvent(new Event("scroll"));
        return Math.abs(at(12).getBoundingClientRect().top - viewport.top - 5 * scale) < 0.5 ? 1 : 0;
    }) == 1);
    // clang-format on
    // A second button starts with its own defaults. The same element can then switch
    // between surface and parent coordinates and clear a previously set clip.
    nk_accessibility_node row_patch = scroll[2];
    row_patch.flags = NK_ACCESSIBILITY_NODE_CLIPS_HORIZONTALLY;
    row_patch.clip_width = 150;
    row_patch.clip_height = 40;
    update.nodes = &row_patch;
    assert(nk_surface_accessibility_update(surface, &update) == NK_OK);
    // clang-format off
    assert(EM_ASM_INT({
        const row = document.querySelector("[data-nativekit-accessibility-node='12']");
        window.nkRowButton = row;
        return row !== window.nkAccessibilityButton && row.getAttribute("aria-label") === "Row" &&
               row.style.position === "fixed" && row.style.overflowX === "clip" ? 1 : 0;
    }) == 1);
    // clang-format on
    row_patch.flags = NK_ACCESSIBILITY_NODE_RELATIVE_BOUNDS;
    assert(nk_surface_accessibility_update(surface, &update) == NK_OK);
    // clang-format off
    assert(EM_ASM_INT({
        const row = window.nkRowButton;
        return row.isConnected && row.style.position === "absolute" &&
               row.style.overflowX === "visible" ? 1 : 0;
    }) == 1);
    // clang-format on
    // A clip rectangle other than its own edges clips by a path, not by overflow, and an axis
    // it does not clip stays open.
    row_patch.flags =
        NK_ACCESSIBILITY_NODE_RELATIVE_BOUNDS | NK_ACCESSIBILITY_NODE_CLIPS_HORIZONTALLY;
    row_patch.clip_x = -20;
    row_patch.clip_width = 80;
    assert(nk_surface_accessibility_update(surface, &update) == NK_OK);
    // clang-format off
    assert(EM_ASM_INT({
        const row = window.nkRowButton;
        return row.style.overflowX === "visible" && row.style.clipPath.startsWith("polygon(") ? 1 : 0;
    }) == 1);
    // clang-format on
    row_patch.clip_width = -1;
    assert(nk_surface_accessibility_update(surface, &update) != NK_OK);
    const nk_accessibility_node_id scroll_removed = 10;
    update.nodes = NULL;
    update.node_count = 0;
    update.removed_nodes = &scroll_removed;
    update.removed_node_count = 1;
    assert(nk_surface_accessibility_update(surface, &update) == NK_OK);

    // A replacement subtree gets fresh DOM identities. A retained sibling
    // must keep its element and keyboard focus.
    nk_accessibility_node batch[3];
    batch[0] = make_node(20, 1, NK_ACCESSIBILITY_GROUP, 0, "Previous", NULL);
    batch[0].states = NK_ACCESSIBILITY_BUSY;
    batch[0].flags = NK_ACCESSIBILITY_NODE_CLIPS_VERTICALLY;
    batch[0].clip_width = batch[0].width;
    batch[0].clip_height = batch[0].height;
    batch[0].position_in_set = 2;
    batch[1] = make_node(21, 20, NK_ACCESSIBILITY_TEXT, 0, "Old", "Hello");
    batch[1].states = 0;
    batch[2] =
        make_node(22, 20, NK_ACCESSIBILITY_BUTTON, NK_ACCESSIBILITY_CAN_ACTIVATE, "Old", NULL);
    update.nodes = batch;
    update.node_count = 3;
    update.removed_node_count = 0;
    update.removed_nodes = NULL;
    assert(nk_surface_accessibility_update(surface, &update) == NK_OK);
    // clang-format off
    EM_ASM({
        const at = id => document.querySelector("[data-nativekit-accessibility-node='" + id + "']");
        window.nkOldGroup = at(20);
        window.nkOldText = at(21);
        window.nkOldButton = at(22);
        at(2).focus();
    });
    // clang-format on
    const nk_accessibility_node_id previous_group = 20;
    update.removed_nodes = &previous_group;
    update.removed_node_count = 1;
    batch[0] = make_node(30, 1, NK_ACCESSIBILITY_GROUP, 0, NULL, NULL);
    batch[0].states = 0;
    batch[1] = make_node(31, 30, NK_ACCESSIBILITY_TEXT, 0, "New", NULL);
    batch[1].states = 0;
    batch[2] =
        make_node(32, 30, NK_ACCESSIBILITY_BUTTON, NK_ACCESSIBILITY_CAN_ACTIVATE, "New", NULL);
    assert(nk_surface_accessibility_update(surface, &update) == NK_OK);
    // clang-format off
    assert(EM_ASM_INT({
        const at = id => document.querySelector("[data-nativekit-accessibility-node='" + id + "']");
        const group = at(30);
        const text = at(31);
        return !at(20) && !at(21) && !at(22) &&
               group !== window.nkOldGroup && text !== window.nkOldText &&
               !group.hasAttribute("aria-label") && !group.hasAttribute("aria-busy") &&
               !group.hasAttribute("aria-posinset") && group.style.overflowY === "visible" &&
               group.childElementCount === 2 && text.parentElement === group &&
               text.dataset.nativekitAccessibilityParent === "30" &&
               text.getAttribute("aria-label") === "New" && !text.hasAttribute("aria-valuetext") &&
               !text.textContent && !window.nkOldButton.isConnected && at(32) !== window.nkOldButton &&
               at(2) === window.nkAccessibilityButton && document.activeElement === at(2) ? 1 : 0;
    }) == 1);
    // clang-format on
#endif

#ifdef __EMSCRIPTEN__
    EM_ASM({
        const node = document.querySelector("[data-nativekit-accessibility-node='2']");
        const text = document.querySelector("[data-nativekit-accessibility-node='31']");
        if (!node || !text) {
            document.documentElement.dataset.nativekitAccessibilityResult = "missing";
        } else {
            node.dispatchEvent(new MouseEvent("click", {bubbles : true}));
            text.dispatchEvent(new KeyboardEvent(
                "keydown", {key : "c", keyCode : 67, ctrlKey : true, bubbles : true, cancelable : true}));
        }
    });
#endif

    nk_event event = {0};
    event.struct_size = sizeof(event);
    int focus_seen = 0;
    int action_seen = 0;
    int copy_key_seen = 0;
    while (nk_poll_event(&event) == NK_OK && event.kind != NK_EVENT_NONE) {
        if (event.kind == NK_EVENT_ACCESSIBILITY_ACTION) {
            const nk_accessibility_action_event *action =
                (const nk_accessibility_action_event *)event.data;
            assert(action && action->node_id == 2);
            if (action->action == NK_ACCESSIBILITY_ACTION_FOCUS) {
                ++focus_seen;
            } else {
                assert(action->action == NK_ACCESSIBILITY_ACTION_ACTIVATE);
                ++action_seen;
            }
        } else if (event.kind == NK_EVENT_KEY) {
            const nk_key_event *key = (const nk_key_event *)event.data;
            if (key && key->action == NK_INPUT_PRESS && key->key == NK_KEY_C &&
                (key->modifiers & NK_MOD_CONTROL) != 0) {
                ++copy_key_seen;
            }
        }
        nk_event_release(&event);
        event.struct_size = sizeof(event);
    }
    nk_event_release(&event);
    assert(focus_seen == 1 && action_seen == 1);
#ifdef __EMSCRIPTEN__
    assert(copy_key_seen == 1);

    /* Accessibility updates must not yank DOM focus away from an unrelated external host element. */
    EM_ASM({
        const external = document.createElement("input");
        external.id = "external-host-input";
        document.body.appendChild(external);
        external.focus();
        window.nkExternalInput = external;
    });
    renamed.label = "Go external";
    update.nodes = &renamed;
    update.node_count = 1;
    update.removed_nodes = NULL;
    update.removed_node_count = 0;
    assert(nk_surface_accessibility_update(surface, &update) == NK_OK);
    // clang-format off
    assert(EM_ASM_INT({
        const kept = document.activeElement === window.nkExternalInput;
        window.nkExternalInput.remove();
        delete window.nkExternalInput;
        return kept ? 1 : 0;
    }) == 1);
    // clang-format on

    EM_ASM({ document.documentElement.dataset.nativekitAccessibilityResult = "passed"; });
#endif

    assert(nk_surface_accessibility_clear(surface) == NK_OK);
#ifdef __EMSCRIPTEN__
    assert(EM_ASM_INT({ return window.nkAccessibilityContainer.isConnected ? 0 : 1; }) == 1);
#endif
    assert(nk_surface_destroy(shared_surface) == NK_OK);
    assert(nk_surface_destroy(surface) == NK_OK);
    assert(nk_window_destroy(second_window) == NK_OK);
    assert(nk_window_destroy(window) == NK_OK);
    nk_shutdown();
    return 0;
}
