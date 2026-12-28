#include "core/accessibility_tree.hpp"
#include "core/boundary.hpp"
#include "core/event_queue.hpp"
#include "core/frame_request.hpp"
#include "core/gamepad_mapping.hpp"
#include "core/gamepad_mappings_generated.hpp"
#include "core/graphics_frame_target.hpp"
#include "core/handle_registry.hpp"
#include "core/text_input_geometry.hpp"
#include "core/text_edit_transaction.hpp"
#include "core/vulkan_internal.hpp"
#include "core/worker_pool.hpp"
#include "nativekit_accessibility.h"
#include "nativekit_clipboard.h"
#include "nativekit_file_watch.h"
#include "nativekit_joystick.h"
#include "nativekit_sensor.h"
#include "nativekit_system.h"
#include "nativekit_task.h"
#include "nativekit_window.h"

#include <atomic>
#include <cassert>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <new>
#include <mutex>
#include <stdexcept>

#define NK_CHECK(expression)                                                                       \
    do {                                                                                           \
        if (!(expression)) {                                                                       \
            std::fprintf(stderr, "CHECK failed at %s:%d: %s\n", __FILE__, __LINE__, #expression);  \
            std::abort();                                                                          \
        }                                                                                          \
    } while (false)

namespace {
struct Dummy final : nk::core::Resource {};
struct ReentrantResource final : nk::core::Resource {
    nk::core::HandleRegistry &registry;
    bool &destroyed;
    nk_handle own = NK_INVALID_HANDLE;
    nk_handle peer = NK_INVALID_HANDLE;
    ReentrantResource(nk::core::HandleRegistry &registry, bool &destroyed)
        : registry(registry), destroyed(destroyed) {}
    ~ReentrantResource() override {
        NK_CHECK(!registry.get(own, nk::core::ResourceType::window));
        NK_CHECK(!registry.erase(own, nk::core::ResourceType::window));
        (void)registry.handles_of_type(nk::core::ResourceType::window);
        if (peer != NK_INVALID_HANDLE)
            NK_CHECK(!registry.get(peer, nk::core::ResourceType::window));
        destroyed = true;
    }
};

static_assert(NK_ACCESSIBILITY_SCROLL_AREA == 12);
static_assert(NK_ACCESSIBILITY_DIALOG == 13);
static_assert(NK_ACCESSIBILITY_ALERT == 35);
static_assert(NK_ACCESSIBILITY_EXPANDED == (1u << 8));
static_assert(NK_ACCESSIBILITY_MODAL == (1u << 9));
static_assert(NK_ACCESSIBILITY_HAS_POPUP == (1u << 13));
static_assert(NK_ACCESSIBILITY_CAN_MOVE_PREVIOUS == (1u << 9));
static_assert(NK_ACCESSIBILITY_CAN_TOGGLE == (1u << 10));
static_assert(NK_ACCESSIBILITY_CAN_SCROLL_INTO_VIEW == (1u << 17));
static_assert(NK_ACCESSIBILITY_ACTION_MOVE_PREVIOUS == 11);
static_assert(NK_ACCESSIBILITY_ACTION_TOGGLE == 12);
static_assert(NK_ACCESSIBILITY_ACTION_SCROLL_INTO_VIEW == 19);
static_assert(offsetof(nk_accessibility_node, set_size) ==
              offsetof(nk_accessibility_node, selection_end) + sizeof(uint32_t));
static_assert(offsetof(nk_accessibility_node, orientation) >
              offsetof(nk_accessibility_node, hierarchy_level));
static_assert(sizeof(nk_text_input_rect) == 20);
static_assert(sizeof(nk_text_input_range_rect) == 32);
} // namespace

namespace {
void text_input_geometry_contract() {
    const nk_text_input_range_rect selection_rect{
        sizeof(nk_text_input_range_rect), 0.f, 0.f, 20.f, 10.f, 3, 5, 1};
    const nk_text_input_range_rect composition_rect{
        sizeof(nk_text_input_range_rect), 20.f, 0.f, 10.f, 10.f, 4, 5, 1};
    nk::core::TextInputGeometry geometry;
    NK_CHECK(nk::core::decode_text_input_geometry(
        3, 5, 4, 5, reinterpret_cast<const uint8_t *>(&selection_rect), sizeof(selection_rect),
        reinterpret_cast<const uint8_t *>(&composition_rect), sizeof(composition_rect), &geometry));
    nk_text_input_state state{};
    state.selection_start = 3;
    state.selection_end = 5;
    state.composition_start = 4;
    state.composition_end = 5;
    state.cursor_x = 31.f;
    state.cursor_width = 2.f;
    NK_CHECK(nk::core::text_input_geometry_matches_state(geometry, state));
    NK_CHECK(geometry.selection_rects.size() == 1 && geometry.selection_range_rects.size() == 1 &&
             geometry.composition_rects.size() == 1 &&
             geometry.composition_range_rects.size() == 1);
    const auto anchor = nk::core::text_input_anchor_rect(state, geometry.selection_rects);
    NK_CHECK(anchor.x == state.cursor_x && anchor.width == state.cursor_width);
    const auto left_hit = nk::core::text_input_hit_test_range_rects(
        geometry.selection_range_rects, geometry.composition_range_rects, 22.f, 5.f);
    const auto right_hit = nk::core::text_input_hit_test_range_rects(
        geometry.selection_range_rects, geometry.composition_range_rects, 28.f, 5.f);
    NK_CHECK(left_hit.matched && left_hit.position == 4);
    NK_CHECK(right_hit.matched && right_hit.position == 5);
    const nk_text_input_range_rect rtl_rect{
        sizeof(nk_text_input_range_rect), 0.f, 0.f, 20.f, 10.f, 6, 8, 0};
    const auto rtl_left_hit = nk::core::text_input_hit_test_range_rects({rtl_rect}, {}, 2.f, 5.f);
    const auto rtl_right_hit = nk::core::text_input_hit_test_range_rects({rtl_rect}, {}, 18.f, 5.f);
    NK_CHECK(rtl_left_hit.matched && rtl_left_hit.position == 8);
    NK_CHECK(rtl_right_hit.matched && rtl_right_hit.position == 6);

    const nk_text_input_range_rect outside_range{
        sizeof(nk_text_input_range_rect), 0.f, 0.f, 20.f, 10.f, 2, 5, 1};
    NK_CHECK(
        !nk::core::decode_text_input_geometry(3, 5, NK_TEXT_POSITION_NONE, NK_TEXT_POSITION_NONE,
                                              reinterpret_cast<const uint8_t *>(&outside_range),
                                              sizeof(outside_range), nullptr, 0, &geometry));
    const nk_text_input_range_rect invalid_direction{
        sizeof(nk_text_input_range_rect), 0.f, 0.f, 20.f, 10.f, 3, 5, 2};
    NK_CHECK(
        !nk::core::decode_text_input_geometry(3, 5, NK_TEXT_POSITION_NONE, NK_TEXT_POSITION_NONE,
                                              reinterpret_cast<const uint8_t *>(&invalid_direction),
                                              sizeof(invalid_direction), nullptr, 0, &geometry));
}

void text_edit_history_contract() {
    using nk::core::infer_text_edit_history_kind;

    NK_CHECK(infer_text_edit_history_kind(NK_TEXT_EDIT_COMPOSE, 4, 4, 4, 4) ==
             NK_TEXT_EDIT_HISTORY_COMPOSITION);
    NK_CHECK(infer_text_edit_history_kind(NK_TEXT_EDIT_COMMIT, 4, 4, 4, 4) ==
             NK_TEXT_EDIT_HISTORY_TYPING);
    NK_CHECK(infer_text_edit_history_kind(NK_TEXT_EDIT_COMMIT, 4, 4, 4, 4, true) ==
             NK_TEXT_EDIT_HISTORY_COMPOSITION);
    NK_CHECK(infer_text_edit_history_kind(NK_TEXT_EDIT_COMMIT, 4, 6, 4, 6) ==
             NK_TEXT_EDIT_HISTORY_GENERIC);
    NK_CHECK(infer_text_edit_history_kind(NK_TEXT_EDIT_COMMIT, 4, 4, 3, 4) ==
             NK_TEXT_EDIT_HISTORY_GENERIC);

    NK_CHECK(infer_text_edit_history_kind(NK_TEXT_EDIT_DELETE, 5, 5, 4, 5) ==
             NK_TEXT_EDIT_HISTORY_DELETE_BACKWARD);
    NK_CHECK(infer_text_edit_history_kind(NK_TEXT_EDIT_DELETE, 5, 5, 5, 6) ==
             NK_TEXT_EDIT_HISTORY_DELETE_FORWARD);
    NK_CHECK(infer_text_edit_history_kind(NK_TEXT_EDIT_DELETE, 4, 6, 4, 6) ==
             NK_TEXT_EDIT_HISTORY_GENERIC);
    NK_CHECK(infer_text_edit_history_kind(NK_TEXT_EDIT_DELETE, 5, 5, 3, 4) ==
             NK_TEXT_EDIT_HISTORY_GENERIC);
    NK_CHECK(infer_text_edit_history_kind(NK_TEXT_EDIT_COMMIT, NK_TEXT_POSITION_NONE,
                                          NK_TEXT_POSITION_NONE, 0,
                                          0) == NK_TEXT_EDIT_HISTORY_GENERIC);
}
} // namespace

/* A node a relative descendant resolves through, as a backend keeps it. */
struct AccessibilityBoundsNode {
    nk_accessibility_node_id parent = NK_ACCESSIBILITY_ROOT;
    nk_accessibility_node_flags flags = 0;
    float x = 0, y = 0, width = 0, height = 0;
    float clip_x = 0, clip_y = 0, clip_width = 0, clip_height = 0;
};

/* Descendants are clipped to an ancestor's clip rectangle, which need not be its own edges, on the
   axes it clips. */
static void accessibility_clip_contract() {
    std::unordered_map<nk_accessibility_node_id, AccessibilityBoundsNode> nodes;
    auto &panel = nodes[1];
    panel.flags = NK_ACCESSIBILITY_NODE_CLIPS_HORIZONTALLY | NK_ACCESSIBILITY_NODE_CLIPS_VERTICALLY;
    panel.x = 10;
    panel.y = 10;
    panel.width = 50;
    panel.height = 40;
    // Clipped to a container wider than the panel: from 0 to 100 across, 5 to 65 down.
    panel.clip_x = -10;
    panel.clip_y = -5;
    panel.clip_width = 100;
    panel.clip_height = 60;
    auto &row = nodes[2];
    row.parent = 1;
    row.flags = NK_ACCESSIBILITY_NODE_RELATIVE_BOUNDS;
    row.x = -20;
    row.width = 200;
    row.height = 20;
    auto bounds = nk::core::accessibility_bounds(nodes, 2);
    NK_CHECK(bounds.x == 0 && bounds.y == 10 && bounds.width == 100 && bounds.height == 20);
    nodes[1].flags = NK_ACCESSIBILITY_NODE_CLIPS_VERTICALLY;
    bounds = nk::core::accessibility_bounds(nodes, 2);
    NK_CHECK(bounds.x == -10 && bounds.width == 200);
    // The node itself is clipped too: to 0..30 across, it keeps 20 of its 50.
    nodes[1].flags = NK_ACCESSIBILITY_NODE_CLIPS_HORIZONTALLY;
    nodes[1].clip_width = 30;
    bounds = nk::core::accessibility_bounds(nodes, 1);
    NK_CHECK(bounds.x == 10 && bounds.width == 20 && bounds.height == 40);

    nk_accessibility_node node{};
    node.clip_width = 1;
    NK_CHECK(nk::core::accessibility_clip_valid(node));
    node.clip_height = -1;
    NK_CHECK(!nk::core::accessibility_clip_valid(node));
}

int main() {
    text_input_geometry_contract();
    accessibility_clip_contract();
    text_edit_history_contract();
    nk_accessibility_node accessibility_node{};
    accessibility_node.struct_size = sizeof(accessibility_node);
    accessibility_node.role = NK_ACCESSIBILITY_COLLECTION_ITEM;
    accessibility_node.set_size = 10000;
    accessibility_node.position_in_set = 4231;
    accessibility_node.row_index = NK_ACCESSIBILITY_INDEX_NONE;
    accessibility_node.column_index = NK_ACCESSIBILITY_INDEX_NONE;
    accessibility_node.orientation = NK_ACCESSIBILITY_ORIENTATION_VERTICAL;
    NK_CHECK(accessibility_node.struct_size == sizeof(accessibility_node));
    NK_CHECK(accessibility_node.position_in_set <= accessibility_node.set_size);
    NK_CHECK(accessibility_node.row_index == NK_ACCESSIBILITY_INDEX_NONE);
    NK_CHECK(accessibility_node.orientation == NK_ACCESSIBILITY_ORIENTATION_VERTICAL);
    nk_accessibility_update invalid_update{};
    invalid_update.struct_size = sizeof(invalid_update);
    const uint8_t malformed_removed_ids[] = {1, 2, 3};
    NK_CHECK(nk_surface_accessibility_update_with_removed_ids(
                 NK_INVALID_HANDLE, &invalid_update, malformed_removed_ids,
                 sizeof(malformed_removed_ids)) == NK_ERROR_INVALID_ARGUMENT);

    nk_surface_frame_target old_frame_target{};
    old_frame_target.struct_size = nk::core::surface_frame_target_v1_size;
    old_frame_target.native_device = 0xfeedbeef;
    NK_CHECK(nk::core::surface_frame_target_output_valid(&old_frame_target));
    nk_surface_frame_target frame_target{};
    frame_target.api = NK_GRAPHICS_OPENGL;
    frame_target.width = 640;
    frame_target.height = 480;
    nk::core::write_surface_frame_target(&old_frame_target, frame_target);
    NK_CHECK(old_frame_target.api == NK_GRAPHICS_OPENGL);
    NK_CHECK(old_frame_target.width == 640 && old_frame_target.height == 480);
    NK_CHECK(old_frame_target.native_device == 0xfeedbeef);
    old_frame_target.struct_size = nk::core::surface_frame_target_v1_size - 1;
    NK_CHECK(!nk::core::surface_frame_target_output_valid(&old_frame_target));

    nk::core::FrameRequestState frame_requests;
    NK_CHECK(frame_requests.continuous());
    NK_CHECK(frame_requests.should_draw());
    frame_requests.set_continuous(false);
    NK_CHECK(!frame_requests.pending());
    NK_CHECK(!frame_requests.should_draw());
    frame_requests.request();
    frame_requests.request();
    NK_CHECK(frame_requests.pending());
    NK_CHECK(frame_requests.should_draw());
    frame_requests.begin_frame();
    NK_CHECK(!frame_requests.pending());
    NK_CHECK(!frame_requests.should_draw());
    /* A request recorded while a frame renders schedules the next frame. */
    frame_requests.begin_frame();
    frame_requests.request();
    NK_CHECK(frame_requests.should_draw());
    frame_requests.set_continuous(true);
    NK_CHECK(frame_requests.should_draw());

    NK_CHECK(std::strcmp(nk::core::vulkan::platform_extension(NK_NATIVE_WINDOW_X11),
                         "VK_KHR_xlib_surface") == 0);
    NK_CHECK(std::strcmp(nk::core::vulkan::platform_extension(NK_NATIVE_WINDOW_WAYLAND),
                         "VK_KHR_wayland_surface") == 0);
    NK_CHECK(nk::core::vulkan::platform_extension(NK_NATIVE_WINDOW_COCOA) == nullptr);
    NK_CHECK(nk::core::result_boundary("direct result propagation", []() -> nk_result {
                 return NK_ERROR_INVALID_ARGUMENT;
             }) == NK_ERROR_INVALID_ARGUMENT);
    NK_CHECK(nk::core::result_boundary("allocation translation", []() -> nk_result {
                 throw std::bad_alloc();
             }) == NK_ERROR_OUT_OF_MEMORY);
    NK_CHECK(nk::core::result_boundary("exception translation", []() -> nk_result {
                 throw std::runtime_error("boundary failure");
             }) == NK_ERROR_UNKNOWN);
    bool callback_returned = false;
    nk::core::callback_boundary([&] { callback_returned = true; });
    NK_CHECK(callback_returned);
    NK_CHECK(!nk::core::callback_boundary_or(false, []() -> bool { return false; }));
    NK_CHECK(nk::core::callback_boundary_or(false, [] { return true; }));
    NK_CHECK(nk::core::callback_boundary_or(
                 17, []() -> int { throw std::runtime_error("callback failure"); }) == 17);

    nk::core::gamepad::Mapping mapping;
    NK_CHECK(nk::core::gamepad::parse_mapping(
        "03000000112200003344000055660000,Test Pad,a:b0,b:+a1,x:-a1~,dpup:h0.1,"
        "leftx:a0,lefty:a0~,lefttrigger:+a2,righttrigger:b1,platform:Linux,",
        mapping));
    NK_CHECK(mapping.name == "Test Pad");
    NK_CHECK(mapping.platform == "Linux");
    nk_gamepad_state gamepad_state{};
    gamepad_state.struct_size = sizeof(gamepad_state);
    NK_CHECK(nk::core::gamepad::apply_mapping(mapping, {0.25f, 0.75f, 0.5f}, {1, 0}, {1},
                                              gamepad_state));
    NK_CHECK(gamepad_state.buttons[NK_GAMEPAD_BUTTON_A] == 1);
    NK_CHECK(gamepad_state.buttons[NK_GAMEPAD_BUTTON_B] == 1);
    NK_CHECK(gamepad_state.buttons[NK_GAMEPAD_BUTTON_X] == 0);
    NK_CHECK(gamepad_state.buttons[NK_GAMEPAD_BUTTON_DPAD_UP] == 1);
    NK_CHECK(gamepad_state.axes[NK_GAMEPAD_AXIS_LEFT_X] == 0.25f);
    NK_CHECK(gamepad_state.axes[NK_GAMEPAD_AXIS_LEFT_Y] == -0.25f);
    NK_CHECK(gamepad_state.axes[NK_GAMEPAD_AXIS_LEFT_TRIGGER] == 0.f);
    NK_CHECK(gamepad_state.axes[NK_GAMEPAD_AXIS_RIGHT_TRIGGER] == -1.f);
    gamepad_state.axes[NK_GAMEPAD_AXIS_LEFT_X] = 0.1f;
    gamepad_state.axes[NK_GAMEPAD_AXIS_LEFT_Y] = 0.f;
    gamepad_state.axes[NK_GAMEPAD_AXIS_RIGHT_X] = 0.6f;
    gamepad_state.axes[NK_GAMEPAD_AXIS_RIGHT_Y] = 0.f;
    gamepad_state.axes[NK_GAMEPAD_AXIS_LEFT_TRIGGER] = 0.f;
    gamepad_state.axes[NK_GAMEPAD_AXIS_RIGHT_TRIGGER] = -1.f;
    nk::core::gamepad::normalize_state(gamepad_state, 0.2f, 0.1f, NK_GAMEPAD_TRIGGER_ZERO_TO_ONE);
    NK_CHECK(gamepad_state.axes[NK_GAMEPAD_AXIS_LEFT_X] == 0.f);
    NK_CHECK(gamepad_state.axes[NK_GAMEPAD_AXIS_RIGHT_X] > 0.499f);
    NK_CHECK(gamepad_state.axes[NK_GAMEPAD_AXIS_RIGHT_X] < 0.501f);
    NK_CHECK(gamepad_state.axes[NK_GAMEPAD_AXIS_LEFT_TRIGGER] > 0.44f);
    NK_CHECK(gamepad_state.axes[NK_GAMEPAD_AXIS_LEFT_TRIGGER] < 0.45f);
    NK_CHECK(gamepad_state.axes[NK_GAMEPAD_AXIS_RIGHT_TRIGGER] == 0.f);
    NK_CHECK(!nk::core::gamepad::parse_mapping("not-a-guid,Pad,a:b0", mapping));
    NK_CHECK(
        !nk::core::gamepad::parse_mapping("03000000112200003344000055660000,Pad,a:q0", mapping));
    bool has_xbox = false;
    bool has_playstation = false;
    bool has_switch = false;
    bool has_steam = false;
    std::size_t builtin_count = 0;
    for (const auto *text : nk_builtin_gamepad_mappings) {
        nk::core::gamepad::Mapping builtin;
        NK_CHECK(nk::core::gamepad::parse_mapping(text, builtin));
        NK_CHECK(builtin.platform == "Linux");
        has_xbox = has_xbox || builtin.name.find("Xbox") != std::string::npos;
        has_playstation = has_playstation || builtin.name.find("PlayStation") != std::string::npos;
        has_switch = has_switch || builtin.name.find("Switch") != std::string::npos;
        has_steam = has_steam || builtin.name.find("Steam") != std::string::npos;
        ++builtin_count;
    }
    NK_CHECK(builtin_count > 700);
    NK_CHECK(has_xbox && has_playstation && has_switch && has_steam);

    nk::core::HandleRegistry handles;
    const auto first = handles.insert(nk::core::ResourceType::window, std::make_shared<Dummy>());
    NK_CHECK(first != NK_INVALID_HANDLE);
    NK_CHECK(handles.get(first, nk::core::ResourceType::window));
    NK_CHECK(!handles.get(first, nk::core::ResourceType::webview));
    NK_CHECK(handles.erase(first, nk::core::ResourceType::window));
    NK_CHECK(!handles.get(first, nk::core::ResourceType::window));
    const auto second = handles.insert(nk::core::ResourceType::window, std::make_shared<Dummy>());
    NK_CHECK(second != first);

    // Resource destructors may re-enter the registry after their handles are invalidated.
    bool erased = false, cleared_one = false, cleared_two = false;
    nk::core::HandleRegistry reentrant;
    auto resource = std::make_shared<ReentrantResource>(reentrant, erased);
    resource->own = reentrant.insert(nk::core::ResourceType::window, resource);
    const auto removed = resource->own;
    resource.reset();
    NK_CHECK(reentrant.erase(removed, nk::core::ResourceType::window));
    NK_CHECK(erased);
    auto left = std::make_shared<ReentrantResource>(reentrant, cleared_one);
    auto right = std::make_shared<ReentrantResource>(reentrant, cleared_two);
    left->own = reentrant.insert(nk::core::ResourceType::window, left);
    right->own = reentrant.insert(nk::core::ResourceType::window, right);
    left->peer = right->own;
    right->peer = left->own;
    left.reset();
    right.reset();
    reentrant.clear();
    NK_CHECK(cleared_one && cleared_two);

    nk::core::HandleRegistry generation_handles;
    const auto stale =
        generation_handles.insert(nk::core::ResourceType::window, std::make_shared<Dummy>());
    NK_CHECK(generation_handles.erase(stale, nk::core::ResourceType::window));
    for (int cycle = 0; cycle != 4094; ++cycle) {
        const auto current =
            generation_handles.insert(nk::core::ResourceType::window, std::make_shared<Dummy>());
        NK_CHECK(current != NK_INVALID_HANDLE);
        NK_CHECK(current != stale);
        NK_CHECK(generation_handles.erase(current, nk::core::ResourceType::window));
    }
    NK_CHECK(!generation_handles.get(stale, nk::core::ResourceType::window));
    const auto after_exhaustion =
        generation_handles.insert(nk::core::ResourceType::window, std::make_shared<Dummy>());
    NK_CHECK(after_exhaustion != NK_INVALID_HANDLE);
    NK_CHECK(after_exhaustion != stale);
    NK_CHECK(!generation_handles.get(stale, nk::core::ResourceType::window));

    /* Slots with no generations left are used again, but only once enough of them wait: the table
     * stays bounded, and a stale handle stays invalid for quarantine * generations inserts. */
    {
        constexpr std::uint32_t quarantine = 4;
        constexpr int generations = 4095;
        nk::core::HandleRegistry recycled(quarantine);
        const auto resource = std::make_shared<Dummy>();
        const auto live = recycled.insert(nk::core::ResourceType::window, resource);
        const auto old = recycled.insert(nk::core::ResourceType::window, resource);
        NK_CHECK(recycled.erase(old, nk::core::ResourceType::window));
        for (int cycle = 1; cycle != static_cast<int>(quarantine) * generations; ++cycle) {
            const auto current = recycled.insert(nk::core::ResourceType::window, resource);
            NK_CHECK(current != NK_INVALID_HANDLE && current != old && current != live);
            NK_CHECK(!recycled.get(old, nk::core::ResourceType::window));
            NK_CHECK(!recycled.erase(old, nk::core::ResourceType::window));
            NK_CHECK(recycled.erase(current, nk::core::ResourceType::window));
        }
        NK_CHECK(recycled.slot_count() == quarantine + 1);
        for (int cycle = 0; cycle != 200000; ++cycle) {
            const auto current = recycled.insert(nk::core::ResourceType::window, resource);
            NK_CHECK(current != NK_INVALID_HANDLE && current != live);
            NK_CHECK(recycled.get(current, nk::core::ResourceType::window));
            NK_CHECK(recycled.erase(current, nk::core::ResourceType::window));
            NK_CHECK(!recycled.get(current, nk::core::ResourceType::window));
        }
        NK_CHECK(recycled.slot_count() <= quarantine + 2);
        NK_CHECK(recycled.get(live, nk::core::ResourceType::window));
        recycled.clear();
        NK_CHECK(!recycled.get(live, nk::core::ResourceType::window));
        NK_CHECK(recycled.insert(nk::core::ResourceType::window, resource) != live);
    }

    nk::core::EventQueue queue(1);
    nk::core::QueuedEvent queued;
    queued.kind = NK_EVENT_WEBVIEW_MESSAGE;
    const char payload[] = "hello";
    const auto *begin = reinterpret_cast<const std::byte *>(payload);
    queued.data.assign(begin, begin + sizeof(payload) - 1);
    NK_CHECK(queue.push(std::move(queued)) == NK_OK);
    NK_CHECK(queue.push({}) == NK_ERROR_QUEUE_FULL);
    nk::core::QueuedEvent terminal;
    terminal.kind = NK_EVENT_WEBVIEW_EVAL_COMPLETE;
    terminal.request_id = 42;
    terminal.result = NK_ERROR_INVALID_REQUEST;
    NK_CHECK(queue.push(std::move(terminal)) == NK_OK);
    nk::core::QueuedEvent notification_terminal;
    notification_terminal.kind = NK_EVENT_NOTIFICATION_FAILED;
    notification_terminal.request_id = 43;
    NK_CHECK(queue.push(std::move(notification_terminal)) == NK_OK);

    nk::core::EventQueue completion_queue(1);
    nk::core::QueuedEvent occupied;
    occupied.kind = NK_EVENT_WEBVIEW_MESSAGE;
    assert(completion_queue.push(std::move(occupied)) == NK_OK);
    nk::core::QueuedEvent audio_completion;
    audio_completion.kind = NK_EVENT_AUDIO_VOICE_COMPLETE;
    audio_completion.source = first;
    assert(completion_queue.push(std::move(audio_completion)) == NK_OK);
    nk_event completion_event{};
    completion_event.struct_size = sizeof(completion_event);
    assert(completion_queue.poll(completion_event) == NK_OK);
    nk_event_release(&completion_event);
    completion_event.struct_size = sizeof(completion_event);
    assert(completion_queue.poll(completion_event) == NK_OK);
    assert(completion_event.kind == NK_EVENT_AUDIO_VOICE_COMPLETE);
    assert(completion_event.source == first);
    nk_event_release(&completion_event);

    for (const auto kind : {NK_EVENT_AUDIO_VOICE_READY, NK_EVENT_AUDIO_VOICE_LOAD_FAILED,
                            NK_EVENT_AUDIO_VOICE_STREAM_FAILED}) {
        nk::core::EventQueue audio_lifecycle_queue(1);
        nk::core::QueuedEvent lifecycle_occupied;
        lifecycle_occupied.kind = NK_EVENT_WEBVIEW_MESSAGE;
        assert(audio_lifecycle_queue.push(std::move(lifecycle_occupied)) == NK_OK);
        nk::core::QueuedEvent lifecycle_event;
        lifecycle_event.kind = kind;
        assert(audio_lifecycle_queue.push(std::move(lifecycle_event)) == NK_OK);
    }

    for (const auto kind : {NK_EVENT_RESOURCE_CACHE_READY, NK_EVENT_RESOURCE_CACHE_LOAD_FAILED}) {
        nk::core::EventQueue resource_cache_queue(1);
        nk::core::QueuedEvent resource_cache_occupied;
        resource_cache_occupied.kind = NK_EVENT_WEBVIEW_MESSAGE;
        assert(resource_cache_queue.push(std::move(resource_cache_occupied)) == NK_OK);
        nk::core::QueuedEvent resource_cache_event;
        resource_cache_event.kind = kind;
        resource_cache_event.request_id = 44;
        assert(resource_cache_queue.push(std::move(resource_cache_event)) == NK_OK);
    }

    nk_event event{};

    nk::core::EventQueue readiness_queue(1);
    nk::core::QueuedEvent readiness_occupied;
    readiness_occupied.kind = NK_EVENT_WEBVIEW_MESSAGE;
    NK_CHECK(readiness_queue.push(std::move(readiness_occupied)) == NK_OK);
    nk::core::QueuedEvent readiness;
    readiness.kind = NK_EVENT_HTTP_DATA_AVAILABLE;
    readiness.source = first;
    readiness.request_id = 99;
    NK_CHECK(readiness_queue.push(std::move(readiness)) == NK_OK);
    NK_CHECK(!readiness_queue.empty());
    event = {};
    event.struct_size = sizeof(event);
    NK_CHECK(readiness_queue.poll(event) == NK_OK);
    NK_CHECK(event.kind == NK_EVENT_WEBVIEW_MESSAGE);
    nk_event_release(&event);
    event.struct_size = sizeof(event);
    NK_CHECK(readiness_queue.poll(event) == NK_OK);
    NK_CHECK(event.kind == NK_EVENT_HTTP_DATA_AVAILABLE);
    NK_CHECK(event.source == first);
    nk_event_release(&event);

    /* Readiness remains discoverable even when an accepted terminal payload
     * has already exceeded the byte budget. */
    nk::core::EventQueue byte_pressure_queue(1, 1);
    nk::core::QueuedEvent oversized_completion;
    oversized_completion.kind = NK_EVENT_HTTP_COMPLETE;
    oversized_completion.source = first;
    oversized_completion.request_id = 100;
    oversized_completion.data.resize(2);
    NK_CHECK(byte_pressure_queue.push(std::move(oversized_completion)) == NK_OK);
    nk::core::QueuedEvent pressured_readiness;
    pressured_readiness.kind = NK_EVENT_HTTP_DATA_AVAILABLE;
    pressured_readiness.source = first;
    pressured_readiness.request_id = 100;
    NK_CHECK(byte_pressure_queue.push(std::move(pressured_readiness)) == NK_OK);
    event = {};
    event.struct_size = sizeof(event);
    NK_CHECK(byte_pressure_queue.poll(event) == NK_OK);
    NK_CHECK(event.kind == NK_EVENT_HTTP_COMPLETE);
    nk_event_release(&event);
    event.struct_size = sizeof(event);
    NK_CHECK(byte_pressure_queue.poll(event) == NK_OK);
    NK_CHECK(event.kind == NK_EVENT_HTTP_DATA_AVAILABLE);
    nk_event_release(&event);

    /* An overflow notification must not evict an accepted completion. */
    nk::core::EventQueue overflow_terminal_queue(1);
    nk::core::QueuedEvent accepted_completion;
    accepted_completion.kind = NK_EVENT_HTTP_COMPLETE;
    accepted_completion.source = first;
    accepted_completion.request_id = 101;
    NK_CHECK(overflow_terminal_queue.push(std::move(accepted_completion)) == NK_OK);
    nk::core::QueuedEvent terminal_overflow;
    terminal_overflow.kind = NK_EVENT_FILE_WATCH_OVERFLOW;
    NK_CHECK(overflow_terminal_queue.push(std::move(terminal_overflow)) == NK_OK);
    event = {};
    event.struct_size = sizeof(event);
    NK_CHECK(overflow_terminal_queue.poll(event) == NK_OK);
    NK_CHECK(event.kind == NK_EVENT_HTTP_COMPLETE);
    nk_event_release(&event);
    event.struct_size = sizeof(event);
    NK_CHECK(overflow_terminal_queue.poll(event) == NK_OK);
    NK_CHECK(event.kind == NK_EVENT_FILE_WATCH_OVERFLOW);
    nk_event_release(&event);

    /* Deferred response headers stay ahead of that request's completion. */
    nk::core::EventQueue ordered_http_queue(1);
    nk::core::QueuedEvent unrelated;
    unrelated.kind = NK_EVENT_WEBVIEW_MESSAGE;
    NK_CHECK(ordered_http_queue.push(std::move(unrelated)) == NK_OK);
    nk::core::QueuedEvent deferred_headers;
    deferred_headers.kind = NK_EVENT_HTTP_HEADERS;
    deferred_headers.source = first;
    deferred_headers.request_id = 102;
    NK_CHECK(ordered_http_queue.push(std::move(deferred_headers)) == NK_OK);
    nk::core::QueuedEvent ordered_completion;
    ordered_completion.kind = NK_EVENT_HTTP_COMPLETE;
    ordered_completion.source = first;
    ordered_completion.request_id = 102;
    NK_CHECK(ordered_http_queue.push(std::move(ordered_completion)) == NK_OK);
    event = {};
    event.struct_size = sizeof(event);
    NK_CHECK(ordered_http_queue.poll(event) == NK_OK);
    NK_CHECK(event.kind == NK_EVENT_WEBVIEW_MESSAGE);
    nk_event_release(&event);
    event.struct_size = sizeof(event);
    NK_CHECK(ordered_http_queue.poll(event) == NK_OK);
    NK_CHECK(event.kind == NK_EVENT_HTTP_HEADERS);
    nk_event_release(&event);
    event.struct_size = sizeof(event);
    NK_CHECK(ordered_http_queue.poll(event) == NK_OK);
    NK_CHECK(event.kind == NK_EVENT_HTTP_COMPLETE);
    nk_event_release(&event);

    // The OS stamp of an input travels with its event to the poll, and a coalesced move keeps the
    // oldest stamp, so the age reported when it is polled is that of the oldest input not yet
    // delivered.
    nk::core::EventQueue stamp_queue(8);
    for (const std::uint64_t stamp : {100u, 150u, 200u}) {
        nk::core::QueuedEvent move;
        move.kind = NK_EVENT_POINTER_MOVE;
        move.source = first;
        move.os_time_ns = stamp;
        NK_CHECK(stamp_queue.push(std::move(move)) == NK_OK);
    }
    nk::core::QueuedEvent stamped_key;
    stamped_key.kind = NK_EVENT_KEY;
    stamped_key.source = first;
    stamped_key.os_time_ns = 120;
    NK_CHECK(stamp_queue.push(std::move(stamped_key)) == NK_OK);
    for (const std::uint64_t stamp : {0u, 300u}) {
        nk::core::QueuedEvent move;
        move.kind = NK_EVENT_POINTER_MOVE;
        move.source = first;
        move.os_time_ns = stamp;
        NK_CHECK(stamp_queue.push(std::move(move)) == NK_OK);
    }
    std::uint64_t polled_stamp = 1;
    event = {};
    event.struct_size = sizeof(event);
    NK_CHECK(stamp_queue.poll(event, &polled_stamp) == NK_OK);
    NK_CHECK(event.kind == NK_EVENT_POINTER_MOVE && polled_stamp == 100);
    nk_event_release(&event);
    event.struct_size = sizeof(event);
    NK_CHECK(stamp_queue.poll(event, &polled_stamp) == NK_OK);
    NK_CHECK(event.kind == NK_EVENT_KEY && polled_stamp == 120);
    nk_event_release(&event);
    // An unstamped move that a stamped one replaces leaves the stamp of the newer.
    event.struct_size = sizeof(event);
    NK_CHECK(stamp_queue.poll(event, &polled_stamp) == NK_OK);
    NK_CHECK(event.kind == NK_EVENT_POINTER_MOVE && polled_stamp == 300);
    nk_event_release(&event);
    event.struct_size = sizeof(event);
    NK_CHECK(stamp_queue.poll(event) == NK_OK && event.kind == NK_EVENT_NONE);

    event.struct_size = sizeof(event);
    NK_CHECK(queue.poll(event) == NK_OK);
    NK_CHECK(event.kind == NK_EVENT_WEBVIEW_MESSAGE);
    NK_CHECK(event.data_size == 5);
    NK_CHECK(std::memcmp(event.data, "hello", 5) == 0);
    nk_event_release(&event);
    event.struct_size = sizeof(event);
    NK_CHECK(queue.poll(event) == NK_OK);
    NK_CHECK(event.kind == NK_EVENT_WEBVIEW_EVAL_COMPLETE);
    NK_CHECK(event.request_id == 42);
    NK_CHECK(event.result == NK_ERROR_INVALID_REQUEST);
    nk_event_release(&event);

    nk::core::EventQueue resize_queue(1);
    nk::core::QueuedEvent first_resize;
    first_resize.kind = NK_EVENT_WINDOW_RESIZE;
    first_resize.source = first;
    nk::core::QueuedEvent latest_resize = first_resize;
    const nk_window_resize_event latest_size{800, 600};
    const auto *size_begin = reinterpret_cast<const std::byte *>(&latest_size);
    latest_resize.data.assign(size_begin, size_begin + sizeof(latest_size));
    NK_CHECK(resize_queue.push(std::move(first_resize)) == NK_OK);
    NK_CHECK(resize_queue.push(std::move(latest_resize)) == NK_OK);
    event = {};
    event.struct_size = sizeof(event);
    NK_CHECK(resize_queue.poll(event) == NK_OK);
    NK_CHECK(event.data_size == sizeof(latest_size));
    NK_CHECK(std::memcmp(event.data, &latest_size, sizeof(latest_size)) == 0);
    nk_event_release(&event);

    nk::core::EventQueue motion_queue(1);
    nk::core::QueuedEvent first_motion;
    first_motion.kind = NK_EVENT_POINTER_MOVE;
    first_motion.source = first;
    nk::core::QueuedEvent latest_motion = first_motion;
    NK_CHECK(motion_queue.push(std::move(first_motion)) == NK_OK);
    NK_CHECK(motion_queue.push(std::move(latest_motion)) == NK_OK);
    event = {};
    event.struct_size = sizeof(event);
    NK_CHECK(motion_queue.poll(event) == NK_OK);
    NK_CHECK(event.kind == NK_EVENT_POINTER_MOVE);
    nk_event_release(&event);

    nk::core::EventQueue orientation_queue(1);
    const nk_orientation_event portrait{
        sizeof(nk_orientation_event), NK_ORIENTATION_PORTRAIT, 0, {0, 0}};
    const nk_orientation_event landscape{
        sizeof(nk_orientation_event), NK_ORIENTATION_LANDSCAPE_RIGHT, 0, {0, 0}};
    auto queue_orientation = [&](const nk_orientation_event &payload) {
        nk::core::QueuedEvent item;
        item.kind = NK_EVENT_DISPLAY_ORIENTATION_CHANGED;
        item.source = first;
        const auto *payload_begin = reinterpret_cast<const std::byte *>(&payload);
        item.data.assign(payload_begin, payload_begin + sizeof(payload));
        NK_CHECK(orientation_queue.push(std::move(item)) == NK_OK);
    };
    queue_orientation(portrait);
    queue_orientation(landscape);
    event = {};
    event.struct_size = sizeof(event);
    NK_CHECK(orientation_queue.poll(event) == NK_OK);
    NK_CHECK(event.kind == NK_EVENT_DISPLAY_ORIENTATION_CHANGED);
    NK_CHECK(static_cast<const nk_orientation_event *>(event.data)->orientation ==
             NK_ORIENTATION_LANDSCAPE_RIGHT);
    nk_event_release(&event);

    nk::core::EventQueue axis_queue(3);
    const nk_joystick_axis_event axis_zero{0, 0.25f};
    const nk_joystick_axis_event axis_zero_latest{0, 0.75f};
    const nk_joystick_axis_event axis_one{1, -0.5f};
    auto queue_axis = [&](const nk_joystick_axis_event &payload) {
        nk::core::QueuedEvent item;
        item.kind = NK_EVENT_JOYSTICK_AXIS;
        item.source = first;
        const auto *payload_begin = reinterpret_cast<const std::byte *>(&payload);
        item.data.assign(payload_begin, payload_begin + sizeof(payload));
        NK_CHECK(axis_queue.push(std::move(item)) == NK_OK);
    };
    queue_axis(axis_zero);
    queue_axis(axis_zero_latest);
    queue_axis(axis_one);
    event = {};
    event.struct_size = sizeof(event);
    NK_CHECK(axis_queue.poll(event) == NK_OK);
    NK_CHECK(static_cast<const nk_joystick_axis_event *>(event.data)->value == 0.75f);
    nk_event_release(&event);
    event.struct_size = sizeof(event);
    NK_CHECK(axis_queue.poll(event) == NK_OK);
    NK_CHECK(static_cast<const nk_joystick_axis_event *>(event.data)->axis == 1);
    nk_event_release(&event);
    nk::core::EventQueue sensor_queue(2);
    auto queue_sensor = [&](nk_sensor sensor, std::uint64_t sequence) {
        nk_sensor_sample sample{sizeof(sample),
                                NK_SENSOR_ACCELEROMETER,
                                NK_SENSOR_ACCURACY_HIGH,
                                NK_SENSOR_COORDINATE_DEVICE,
                                100 + sequence,
                                sequence,
                                {static_cast<float>(sequence), 0, 0, 0},
                                {0, 0}};
        nk::core::QueuedEvent item;
        item.kind = NK_EVENT_SENSOR_UPDATE;
        item.source = sensor;
        const auto *payload_begin = reinterpret_cast<const std::byte *>(&sample);
        item.data.assign(payload_begin, payload_begin + sizeof(sample));
        NK_CHECK(sensor_queue.push(std::move(item)) == NK_OK);
    };
    queue_sensor(11, 1);
    queue_sensor(12, 1);
    queue_sensor(11, 2);
    event = {};
    event.struct_size = sizeof(event);
    NK_CHECK(sensor_queue.poll(event) == NK_OK);
    NK_CHECK(event.source == 11);
    NK_CHECK(static_cast<const nk_sensor_sample *>(event.data)->sequence == 2);
    nk_event_release(&event);
    event.struct_size = sizeof(event);
    NK_CHECK(sensor_queue.poll(event) == NK_OK);
    NK_CHECK(event.source == 12);
    nk_event_release(&event);

    nk::core::EventQueue task_progress_queue(2);
    nk::core::QueuedEvent task_progress_first;
    task_progress_first.kind = NK_EVENT_TASK_PROGRESS;
    task_progress_first.source = 77;
    task_progress_first.data = {std::byte{1}};
    nk::core::QueuedEvent task_progress_latest = task_progress_first;
    task_progress_latest.data = {std::byte{2}};
    nk::core::QueuedEvent task_progress_other;
    task_progress_other.kind = NK_EVENT_TASK_PROGRESS;
    task_progress_other.source = 78;
    task_progress_other.data = {std::byte{3}};
    NK_CHECK(task_progress_queue.push(std::move(task_progress_first)) == NK_OK);
    NK_CHECK(task_progress_queue.push(std::move(task_progress_other)) == NK_OK);
    NK_CHECK(task_progress_queue.push(std::move(task_progress_latest)) == NK_OK);
    event = {};
    event.struct_size = sizeof(event);
    NK_CHECK(task_progress_queue.poll(event) == NK_OK);
    NK_CHECK(event.kind == NK_EVENT_TASK_PROGRESS && event.source == 77);
    NK_CHECK(static_cast<const std::byte *>(event.data)[0] == std::byte{2});
    nk_event_release(&event);

    nk::core::EventQueue task_terminal_queue(1);
    nk::core::QueuedEvent task_ordinary;
    task_ordinary.kind = NK_EVENT_TASK_PROGRESS;
    task_ordinary.source = 88;
    NK_CHECK(task_terminal_queue.push(std::move(task_ordinary)) == NK_OK);
    nk::core::QueuedEvent task_terminal;
    task_terminal.kind = NK_EVENT_TASK_COMPLETE;
    task_terminal.source = 88;
    NK_CHECK(task_terminal_queue.push(std::move(task_terminal)) == NK_OK);
    event = {};
    event.struct_size = sizeof(event);
    NK_CHECK(task_terminal_queue.poll(event) == NK_OK);
    nk_event_release(&event);
    event.struct_size = sizeof(event);
    NK_CHECK(task_terminal_queue.poll(event) == NK_OK);
    NK_CHECK(event.kind == NK_EVENT_TASK_COMPLETE);
    nk_event_release(&event);

    nk::core::EventQueue clipboard_queue(1);
    nk::core::QueuedEvent clipboard_first;
    clipboard_first.kind = NK_EVENT_CLIPBOARD_CHANGED;
    clipboard_first.source = first;
    const nk_clipboard_changed_event clipboard_payload{1, NK_CLIPBOARD_FORMAT_TEXT, 0};
    const auto *clipboard_begin = reinterpret_cast<const std::byte *>(&clipboard_payload);
    clipboard_first.data.assign(clipboard_begin, clipboard_begin + sizeof(clipboard_payload));
    nk::core::QueuedEvent clipboard_latest = clipboard_first;
    const nk_clipboard_changed_event clipboard_latest_payload{2, NK_CLIPBOARD_FORMAT_FILES, 0};
    const auto *clipboard_latest_begin =
        reinterpret_cast<const std::byte *>(&clipboard_latest_payload);
    clipboard_latest.data.assign(clipboard_latest_begin,
                                 clipboard_latest_begin + sizeof(clipboard_latest_payload));
    NK_CHECK(clipboard_queue.push(std::move(clipboard_first)) == NK_OK);
    NK_CHECK(clipboard_queue.push(std::move(clipboard_latest)) == NK_OK);
    event = {};
    event.struct_size = sizeof(event);
    NK_CHECK(clipboard_queue.poll(event) == NK_OK);
    NK_CHECK(static_cast<const nk_clipboard_changed_event *>(event.data)->sequence == 2);
    nk_event_release(&event);

    nk::core::EventQueue file_queue(1);
    nk::core::QueuedEvent file_first;
    file_first.kind = NK_EVENT_FILE_CHANGED;
    file_first.source = first;
    nk_file_changed_event file_header{
        NK_FILE_CHANGE_MODIFIED, NK_FILE_ITEM_FILE, 0, sizeof(nk_file_changed_event), 9, 0, 0};
    const char file_path[] = "/tmp/item";
    const auto *file_begin = reinterpret_cast<const std::byte *>(&file_header);
    file_first.data.assign(file_begin, file_begin + sizeof(file_header));
    file_first.data.insert(file_first.data.end(), reinterpret_cast<const std::byte *>(file_path),
                           reinterpret_cast<const std::byte *>(file_path) + sizeof(file_path));
    nk::core::QueuedEvent file_latest = file_first;
    NK_CHECK(file_queue.push(std::move(file_first)) == NK_OK);
    NK_CHECK(file_queue.push(std::move(file_latest)) == NK_OK);
    event = {};
    event.struct_size = sizeof(event);
    NK_CHECK(file_queue.poll(event) == NK_OK);
    NK_CHECK(event.kind == NK_EVENT_FILE_CHANGED);
    nk_event_release(&event);

    nk::core::EventQueue overflow_queue(1);
    nk::core::QueuedEvent ordinary;
    ordinary.kind = NK_EVENT_WEBVIEW_MESSAGE;
    NK_CHECK(overflow_queue.push(std::move(ordinary)) == NK_OK);
    nk::core::QueuedEvent overflow;
    overflow.kind = NK_EVENT_FILE_WATCH_OVERFLOW;
    NK_CHECK(overflow_queue.push(std::move(overflow)) == NK_OK);
    event = {};
    event.struct_size = sizeof(event);
    NK_CHECK(overflow_queue.poll(event) == NK_OK);
    NK_CHECK(event.kind == NK_EVENT_FILE_WATCH_OVERFLOW);
    nk_event_release(&event);
    nk::core::EventQueue empty_overflow_queue(0);
    nk::core::QueuedEvent empty_overflow;
    empty_overflow.kind = NK_EVENT_FILE_WATCH_OVERFLOW;
    NK_CHECK(empty_overflow_queue.push(std::move(empty_overflow)) == NK_OK);

    nk::core::EventQueue multi_overflow_queue(1);
    nk::core::QueuedEvent completion;
    completion.kind = NK_EVENT_HTTP_COMPLETE;
    completion.request_id = 1;
    NK_CHECK(multi_overflow_queue.push(std::move(completion)) == NK_OK);
    nk::core::QueuedEvent overflow_one;
    overflow_one.kind = NK_EVENT_FILE_WATCH_OVERFLOW;
    overflow_one.source = 11;
    NK_CHECK(multi_overflow_queue.push(std::move(overflow_one)) == NK_OK);
    nk::core::QueuedEvent overflow_two;
    overflow_two.kind = NK_EVENT_FILE_WATCH_OVERFLOW;
    overflow_two.source = 22;
    NK_CHECK(multi_overflow_queue.push(std::move(overflow_two)) == NK_OK);
    event = {};
    event.struct_size = sizeof(event);
    NK_CHECK(multi_overflow_queue.poll(event) == NK_OK);
    NK_CHECK(event.kind == NK_EVENT_HTTP_COMPLETE);
    nk_event_release(&event);
    event.struct_size = sizeof(event);
    NK_CHECK(multi_overflow_queue.poll(event) == NK_OK);
    NK_CHECK(event.kind == NK_EVENT_FILE_WATCH_OVERFLOW && event.source == 11);
    nk_event_release(&event);
    event.struct_size = sizeof(event);
    NK_CHECK(multi_overflow_queue.poll(event) == NK_OK);
    NK_CHECK(event.kind == NK_EVENT_FILE_WATCH_OVERFLOW && event.source == 22);
    nk_event_release(&event);

    nk::core::EventQueue readiness_limit_queue(1);
    nk::core::QueuedEvent deferred_occupied;
    deferred_occupied.kind = NK_EVENT_WEBVIEW_MESSAGE;
    NK_CHECK(readiness_limit_queue.push(std::move(deferred_occupied)) == NK_OK);
    constexpr nk_handle deferred_readiness_count = 1100;
    for (nk_handle source = 1; source <= deferred_readiness_count; ++source) {
        nk::core::QueuedEvent readiness;
        readiness.kind = NK_EVENT_HTTP_DATA_AVAILABLE;
        readiness.source = source;
        readiness.request_id = source;
        NK_CHECK(readiness_limit_queue.push(std::move(readiness)) == NK_OK);
    }
    event = {};
    event.struct_size = sizeof(event);
    NK_CHECK(readiness_limit_queue.poll(event) == NK_OK);
    nk_event_release(&event);
    for (nk_handle source = 1; source <= deferred_readiness_count; ++source) {
        event.struct_size = sizeof(event);
        NK_CHECK(readiness_limit_queue.poll(event) == NK_OK);
        NK_CHECK(event.kind == NK_EVENT_HTTP_DATA_AVAILABLE && event.source == source);
        nk_event_release(&event);
    }
    std::atomic<int> worker_runs{0};
    std::atomic<int> worker_cleanups{0};
    std::mutex worker_mutex;
    std::condition_variable worker_condition;
    assert(
        nk::core::submit_worker_task([&] { worker_runs.fetch_add(1, std::memory_order_relaxed); },
                                     [&] {
                                         std::lock_guard lock(worker_mutex);
                                         worker_cleanups.fetch_add(1, std::memory_order_release);
                                         worker_condition.notify_one();
                                     }) == NK_OK);
    std::unique_lock worker_lock(worker_mutex);
    assert(worker_condition.wait_for(worker_lock, std::chrono::seconds(2), [&] {
        return worker_cleanups.load(std::memory_order_acquire) == 1;
    }));
    assert(worker_runs.load(std::memory_order_acquire) == 1);
    worker_lock.unlock();

    nk::core::WorkerTaskState reusable_worker;
    std::atomic<int> reusable_runs{0};
    std::atomic<int> reusable_cleanups{0};
    std::mutex reusable_mutex;
    std::condition_variable reusable_condition;
    assert(nk::core::initialize_worker_task(
               reusable_worker,
               [&] {
                   if (reusable_runs.fetch_add(1, std::memory_order_acq_rel) == 0)
                       assert(nk::core::schedule_worker_task(reusable_worker) == NK_OK);
               },
               [&] {
                   std::lock_guard lock(reusable_mutex);
                   reusable_cleanups.fetch_add(1, std::memory_order_release);
                   reusable_condition.notify_one();
               }) == NK_OK);
    assert(nk::core::schedule_worker_task(reusable_worker) == NK_OK);
    std::unique_lock reusable_lock(reusable_mutex);
    assert(reusable_condition.wait_for(reusable_lock, std::chrono::seconds(2), [&] {
        return reusable_cleanups.load(std::memory_order_acquire) == 2;
    }));
    assert(reusable_runs.load(std::memory_order_acquire) == 2);
    reusable_lock.unlock();
    nk::core::shutdown_worker_pool();
    return 0;
}
