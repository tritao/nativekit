/*
 * Regression tests for surface teardown, multi-surface completion re-entrancy,
 * and callback-triggered surface destruction under both dedicated and UI render
 * threads.
 */
#include "nativekit.h"
#include "nativekit_graphics.h"
#include "nativekit_window.h"

#include "core/frame_backend.hpp"
#include "core/graphics_image_registry.h"
#include "core/runtime.hpp"

#include <atomic>
#include <cassert>
#include <chrono>
#include <memory>
#include <thread>
#include <vector>

namespace {

void pump_events(int iterations) {
    for (int iteration = 0; iteration < iterations; ++iteration) {
        nk_event event{};
        event.struct_size = sizeof(event);
        assert(nk_poll_event(&event) == NK_OK);
        nk_event_release(&event);
    }
}

nk_surface create_surface(nk_window window) {
    nk_surface_options options{};
    options.struct_size = sizeof(options);
    options.api = NK_GRAPHICS_OPENGL;
    options.width = 160;
    options.height = 120;
    nk_surface surface = NK_INVALID_HANDLE;
    assert(nk_surface_create(window, &options, &surface) == NK_OK);
    return surface;
}

void wait_until_true(const std::atomic<bool> &flag) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (!flag.load(std::memory_order_acquire) && std::chrono::steady_clock::now() < deadline)
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    assert(flag.load(std::memory_order_acquire));
}

void wait_until_completion_pending(const std::atomic<int> &executed, int expected) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while ((executed.load(std::memory_order_acquire) < expected ||
            !nk::core::frame_completions_pending()) &&
           std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    assert(executed.load(std::memory_order_acquire) >= expected);
    assert(nk::core::frame_completions_pending());
}

void poll_expect_frame_complete(nk_surface surface, nk_surface_frame frame,
                                nk_result expected_result) {
    bool found = false;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (!found && std::chrono::steady_clock::now() < deadline) {
        nk_event event{};
        event.struct_size = sizeof(event);
        assert(nk_poll_event(&event) == NK_OK);
        if (event.kind == NK_EVENT_SURFACE_FRAME_COMPLETE && event.request_id == frame) {
            assert(event.source == surface);
            assert(event.result == expected_result);
            found = true;
        }
        nk_event_release(&event);
        if (!found)
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    assert(found);
}

struct SimpleStepState {
    std::atomic<int> executed{0};
    std::atomic<int> released{0};
};

nk_result NK_CALL run_simple_step(void *user_data, const nk_surface_frame_target *target) {
    auto *state = static_cast<SimpleStepState *>(user_data);
    const nk_result submitted = nk_frame_backend_submit(target);
    if (submitted == NK_OK)
        nk::core::mark_frame_render_submitted(target->frame);
    state->executed.fetch_add(1, std::memory_order_release);
    return submitted;
}

void NK_CALL release_simple_step(void *user_data) {
    static_cast<SimpleStepState *>(user_data)->released.fetch_add(1, std::memory_order_release);
}

/* 1. Submitting, presenting, or cancelling an acquired frame after its surface
      is destroyed must fail cleanly without touching freed backend state. */
void test_submit_after_surface_destroy(nk_window window) {
    const nk_surface surface = create_surface(window);
    pump_events(10);

    nk_surface_frame frame = NK_INVALID_HANDLE;
    nk_surface_frame_target target{};
    target.struct_size = sizeof(target);
    assert(nk_surface_acquire_frame(surface, &frame, &target) == NK_OK);

    assert(nk_surface_destroy(surface) == NK_OK);

    SimpleStepState state{};
    nk_surface_frame_step step = NK_INVALID_HANDLE;
    assert(nk_surface_frame_step_create(&run_simple_step, &release_simple_step, &state, &step) ==
           NK_OK);
    assert(nk_surface_frame_submit(frame, &step, 1) == NK_ERROR_INVALID_HANDLE);
    assert(state.executed.load() == 0);
    assert(state.released.load() == 0);
    assert(nk_surface_frame_step_destroy(step) == NK_OK);
    assert(state.released.load() == 1);

    assert(nk_surface_present_frame(frame) == NK_ERROR_INVALID_HANDLE);
    assert(nk_surface_cancel_frame(frame) == NK_ERROR_INVALID_HANDLE);
}

struct InFlightImageState {
    nk_graphics_image image{};
    std::atomic<bool> started{false};
    std::atomic<int> step_released{0};
    std::atomic<int> image_released{0};
};

int NK_CALL release_test_image(nk_graphics_api, const void *runtime, nk_graphics_device, uint64_t) {
    auto *state =
        const_cast<InFlightImageState *>(static_cast<const InFlightImageState *>(runtime));
    state->image_released.fetch_add(1, std::memory_order_release);
    return 1;
}

nk_result NK_CALL run_slow_image_step(void *user_data, const nk_surface_frame_target *target) {
    auto *state = static_cast<InFlightImageState *>(user_data);
    state->started.store(true, std::memory_order_release);
    /* Hold the render thread briefly so nk_surface_destroy() enters while this
       frame is still executing. */
    std::this_thread::sleep_for(std::chrono::milliseconds(40));
    const nk_result submitted = nk_frame_backend_submit(target);
    if (submitted == NK_OK)
        nk::core::mark_frame_render_submitted(target->frame);
    return submitted;
}

void NK_CALL release_slow_image_step(void *user_data) {
    auto *state = static_cast<InFlightImageState *>(user_data);
    assert(nk_graphics_image_release(state->image) == NK_OK);
    state->step_released.fetch_add(1, std::memory_order_release);
}

/* 2. Destroying a surface while an in-flight frame retains a sampled image on
      the surface's device must flush the frame, release its step and deferred
      image before checking device references, and still deliver the completion
      event. */
void test_destroy_while_in_flight_retains_image(nk_window window, bool dedicated) {
    const nk_surface surface = create_surface(window);
    pump_events(10);

    nk_surface_frame frame = NK_INVALID_HANDLE;
    nk_surface_frame_target target{};
    target.struct_size = sizeof(target);
    assert(nk_surface_acquire_frame(surface, &frame, &target) == NK_OK);

    InFlightImageState state{};
    assert(nk_core_graphics_image_register(target.api, target.device, 16, 16, &state, 1,
                                           &release_test_image, &state.image) == NK_OK);
    nk_surface_frame_step step = NK_INVALID_HANDLE;
    assert(nk_surface_frame_step_create(&run_slow_image_step, &release_slow_image_step, &state,
                                        &step) == NK_OK);
    assert(nk_surface_frame_submit(frame, &step, 1) == NK_OK);

    if (dedicated)
        wait_until_true(state.started);

    assert(nk_surface_destroy(surface) == NK_OK);
    assert(state.step_released.load(std::memory_order_acquire) == 1);
    assert(state.image_released.load(std::memory_order_acquire) == 1);
    assert(!nk::core::surface_has_open_frame(surface));

    poll_expect_frame_complete(surface, frame, NK_OK);
}

struct ReentrantMultiSurfaceState {
    nk_surface other_surface = NK_INVALID_HANDLE;
    std::atomic<int> executed{0};
    std::atomic<int> released{0};
    std::atomic<int> *other_released = nullptr;
    bool other_closed_during_release = false;
};

nk_result NK_CALL run_multi_step(void *user_data, const nk_surface_frame_target *target) {
    auto *state = static_cast<ReentrantMultiSurfaceState *>(user_data);
    const nk_result submitted = nk_frame_backend_submit(target);
    if (submitted == NK_OK)
        nk::core::mark_frame_render_submitted(target->frame);
    state->executed.fetch_add(1, std::memory_order_release);
    return submitted;
}

void NK_CALL release_multi_step(void *user_data) {
    auto *state = static_cast<ReentrantMultiSurfaceState *>(user_data);
    state->released.fetch_add(1, std::memory_order_release);
    if (state->other_surface != NK_INVALID_HANDLE) {
        /* Surface B's completion precedes surface A's in completed_frames;
           re-entrantly finishing B from A's release callback must still see
           and finish B instead of hiding B on the outer stack. */
        nk::core::finish_surface_frame_completions(state->other_surface);
        state->other_closed_during_release =
            !nk::core::surface_has_open_frame(state->other_surface) &&
            state->other_released->load() == 1;
    }
}

/* 3. Multi-surface re-entrant finish_surface_frame_completions() must see
      other surfaces' queued completions and preserve FIFO polling order. */
void test_multi_surface_reentrant_finish_and_order(nk_window window) {
    const nk_surface surface_b = create_surface(window);
    const nk_surface surface_a = create_surface(window);
    pump_events(10);

    nk_surface_frame frame_b = NK_INVALID_HANDLE;
    nk_surface_frame_target target_b{};
    target_b.struct_size = sizeof(target_b);
    assert(nk_surface_acquire_frame(surface_b, &frame_b, &target_b) == NK_OK);

    ReentrantMultiSurfaceState state_b{};
    nk_surface_frame_step step_b = NK_INVALID_HANDLE;
    assert(nk_surface_frame_step_create(&run_multi_step, &release_multi_step, &state_b, &step_b) ==
           NK_OK);
    assert(nk_surface_frame_submit(frame_b, &step_b, 1) == NK_OK);
    wait_until_completion_pending(state_b.executed, 1);

    nk_surface_frame frame_a = NK_INVALID_HANDLE;
    nk_surface_frame_target target_a{};
    target_a.struct_size = sizeof(target_a);
    assert(nk_surface_acquire_frame(surface_a, &frame_a, &target_a) == NK_OK);

    ReentrantMultiSurfaceState state_a{};
    state_a.other_surface = surface_b;
    state_a.other_released = &state_b.released;
    nk_surface_frame_step step_a = NK_INVALID_HANDLE;
    assert(nk_surface_frame_step_create(&run_multi_step, &release_multi_step, &state_a, &step_a) ==
           NK_OK);
    assert(nk_surface_frame_submit(frame_a, &step_a, 1) == NK_OK);
    wait_until_completion_pending(state_a.executed, 1);

    nk::core::finish_surface_frame_completions(surface_a);
    assert(state_a.released.load() == 1);
    assert(state_b.released.load() == 1);
    assert(state_a.other_closed_during_release);

    /* Both completion events must still arrive in exact FIFO order: B then A. */
    std::vector<nk_surface_frame> order;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (order.size() < 2 && std::chrono::steady_clock::now() < deadline) {
        nk_event event{};
        event.struct_size = sizeof(event);
        assert(nk_poll_event(&event) == NK_OK);
        if (event.kind == NK_EVENT_SURFACE_FRAME_COMPLETE &&
            (event.request_id == frame_b || event.request_id == frame_a))
            order.push_back(event.request_id);
        nk_event_release(&event);
        if (order.size() < 2)
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    assert(order.size() == 2);
    assert(order[0] == frame_b);
    assert(order[1] == frame_a);

    assert(nk_surface_destroy(surface_a) == NK_OK);
    assert(nk_surface_destroy(surface_b) == NK_OK);
}

struct SelfDestroyCallbackState {
    nk_surface surface = NK_INVALID_HANDLE;
    nk_surface_frame submitted_frame = NK_INVALID_HANDLE;
    SimpleStepState step_state{};
    bool fired = false;
    nk_result destroy_result = NK_ERROR_UNKNOWN;
};

void NK_CALL on_frame_destroy_self(nk_surface surface, int32_t, int32_t, void *user_data) {
    auto *state = static_cast<SelfDestroyCallbackState *>(user_data);
    if (state->fired)
        return;
    state->fired = true;

    nk_surface_frame frame = NK_INVALID_HANDLE;
    nk_surface_frame_target target{};
    target.struct_size = sizeof(target);
    assert(nk_surface_acquire_frame(surface, &frame, &target) == NK_OK);
    nk_surface_frame_step step = NK_INVALID_HANDLE;
    assert(nk_surface_frame_step_create(&run_simple_step, &release_simple_step, &state->step_state,
                                        &step) == NK_OK);
    assert(nk_surface_frame_submit(frame, &step, 1) == NK_OK);
    state->submitted_frame = frame;

    /* Destroying the surface from inside its own frame callback must not cause
       on_surface_render() to dereference freed GtkSurfaceResource state. */
    state->destroy_result = nk_surface_destroy(surface);
}

/* 4. Frame callback destroys its own surface after submitting a frame. */
void test_frame_callback_destroys_surface(nk_window window) {
    const nk_surface surface = create_surface(window);
    assert(nk_surface_set_frame_overlap(surface, 1) == NK_OK);
    assert(nk_surface_set_frame_mode(surface, NK_SURFACE_FRAME_ON_DEMAND) == NK_OK);

    SelfDestroyCallbackState state{};
    state.surface = surface;
    assert(nk_surface_set_frame_callback(surface, &on_frame_destroy_self, &state) == NK_OK);
    assert(nk_surface_request_frame(surface) == NK_OK);

    bool frame_completed = false;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while ((!state.fired || !frame_completed) && std::chrono::steady_clock::now() < deadline) {
        nk_event event{};
        event.struct_size = sizeof(event);
        assert(nk_poll_event(&event) == NK_OK);
        if (state.fired && event.kind == NK_EVENT_SURFACE_FRAME_COMPLETE &&
            event.request_id == state.submitted_frame) {
            assert(event.source == surface);
            assert(event.result == NK_OK);
            frame_completed = true;
        }
        nk_event_release(&event);
        if (!state.fired || !frame_completed)
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    assert(state.fired);
    assert(state.destroy_result == NK_OK);
    assert(state.step_state.released.load() == 1);
    assert(frame_completed);
    /* Let the deferred high-priority idle widget destruction run cleanly. */
    pump_events(8);
}

struct WindowDestroyCallbackState {
    nk_window window = NK_INVALID_HANDLE;
    bool fired = false;
    nk_result destroy_result = NK_ERROR_UNKNOWN;
};

void NK_CALL on_frame_destroy_window(nk_surface, int32_t, int32_t, void *user_data) {
    auto *state = static_cast<WindowDestroyCallbackState *>(user_data);
    if (state->fired)
        return;
    state->fired = true;
    state->destroy_result = nk_window_destroy(state->window);
}

/* 4b. Frame callback destroys its parent window from inside GTK's render signal. */
void test_frame_callback_destroys_parent_window() {
    nk_window_options window_options{};
    window_options.struct_size = sizeof(window_options);
    window_options.width = 240;
    window_options.height = 180;
    window_options.title = "NativeKit parent window destroy in frame callback";
    nk_window window = NK_INVALID_HANDLE;
    assert(nk_window_create(&window_options, &window) == NK_OK);
    const nk_surface surface = create_surface(window);
    assert(nk_surface_set_frame_mode(surface, NK_SURFACE_FRAME_ON_DEMAND) == NK_OK);

    WindowDestroyCallbackState state{};
    state.window = window;
    assert(nk_surface_set_frame_callback(surface, &on_frame_destroy_window, &state) == NK_OK);
    assert(nk_surface_request_frame(surface) == NK_OK);

    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (!state.fired && std::chrono::steady_clock::now() < deadline) {
        pump_events(4);
        if (!state.fired)
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    assert(state.fired);
    assert(state.destroy_result == NK_OK);
    pump_events(8);
}

struct ReentrantDestroyState {
    nk_surface surface = NK_INVALID_HANDLE;
    std::atomic<int> executed{0};
    nk_result reentrant_destroy_result = NK_OK;
};

nk_result NK_CALL run_reentrant_destroy_step(void *user_data,
                                             const nk_surface_frame_target *target) {
    auto *state = static_cast<ReentrantDestroyState *>(user_data);
    const nk_result submitted = nk_frame_backend_submit(target);
    if (submitted == NK_OK)
        nk::core::mark_frame_render_submitted(target->frame);
    state->executed.fetch_add(1, std::memory_order_release);
    return submitted;
}

void NK_CALL release_reentrant_destroy_step(void *user_data) {
    auto *state = static_cast<ReentrantDestroyState *>(user_data);
    state->reentrant_destroy_result = nk_surface_destroy(state->surface);
}

/* 5. Re-entrantly calling nk_surface_destroy() from a step release callback
      invoked during nk_surface_destroy() must be rejected cleanly. */
void test_reentrant_surface_destroy_from_step_release(nk_window window, bool dedicated) {
    const nk_surface surface = create_surface(window);
    pump_events(10);

    nk_surface_frame frame = NK_INVALID_HANDLE;
    nk_surface_frame_target target{};
    target.struct_size = sizeof(target);
    assert(nk_surface_acquire_frame(surface, &frame, &target) == NK_OK);

    ReentrantDestroyState state{};
    state.surface = surface;
    nk_surface_frame_step step = NK_INVALID_HANDLE;
    assert(nk_surface_frame_step_create(&run_reentrant_destroy_step,
                                        &release_reentrant_destroy_step, &state, &step) == NK_OK);
    assert(nk_surface_frame_submit(frame, &step, 1) == NK_OK);

    if (dedicated) {
        wait_until_completion_pending(state.executed, 1);
        assert(nk_surface_destroy(surface) == NK_OK);
        assert(state.reentrant_destroy_result == NK_ERROR_INVALID_REQUEST);
    } else {
        /* On UI thread, step released inline during submit, so the surface was
           already destroyed re-entrantly during submit. */
        assert(state.reentrant_destroy_result == NK_OK);
        assert(nk_surface_destroy(surface) == NK_ERROR_INVALID_HANDLE);
    }
    poll_expect_frame_complete(surface, frame, NK_OK);
}

/* 6. Standalone frame on UI render thread must not leave an already-finished
      entry sitting in completed_frames. */
void test_ui_thread_standalone_no_stale_completion(nk_window window) {
    const nk_surface surface = create_surface(window);
    pump_events(10);

    nk_surface_frame frame = NK_INVALID_HANDLE;
    nk_surface_frame_target target{};
    target.struct_size = sizeof(target);
    assert(nk_surface_acquire_frame(surface, &frame, &target) == NK_OK);

    auto completed = std::make_shared<std::atomic<int>>(0);
    auto execute = [](void *, const nk::core::FrameTicket &ticket) -> nk_result {
        const nk_result submitted = ticket.backend.submit(ticket);
        if (submitted == NK_OK)
            nk::core::mark_frame_render_submitted(ticket.frame);
        return submitted;
    };
    auto complete = [](void *data, nk_result) noexcept {
        static_cast<std::atomic<int> *>(data)->fetch_add(1, std::memory_order_release);
    };
    nk_surface_frame_step step = NK_INVALID_HANDLE;
    assert(nk::core::register_frame_step({completed, execute, complete}, &step) == NK_OK);
    assert(nk_surface_frame_submit(frame, &step, 1) == NK_OK);
    assert(completed->load() == 1);
    assert(!nk::core::frame_completions_pending());

    assert(nk_surface_destroy(surface) == NK_OK);
}

/* 7. Acquiring a frame on surface B while surface A's handle is gone and A has
      a queue-owned frame awaiting completion must not prune A's ticket and
      corrupt A's completion result into NK_ERROR_INVALID_HANDLE. */
void test_prune_dead_surfaces_preserves_queue_owned_ticket(nk_window window) {
    const nk_surface surface_a = create_surface(window);
    const nk_surface surface_b = create_surface(window);
    pump_events(10);

    nk_surface_frame frame_a = NK_INVALID_HANDLE;
    nk_surface_frame_target target_a{};
    target_a.struct_size = sizeof(target_a);
    assert(nk_surface_acquire_frame(surface_a, &frame_a, &target_a) == NK_OK);

    SimpleStepState state_a{};
    nk_surface_frame_step step_a = NK_INVALID_HANDLE;
    assert(nk_surface_frame_step_create(&run_simple_step, &release_simple_step, &state_a,
                                        &step_a) == NK_OK);
    assert(nk_surface_frame_submit(frame_a, &step_a, 1) == NK_OK);
    wait_until_completion_pending(state_a.executed, 1);

    /* Simulate a surface handle disappearing before its queued completion is
       polled, then trigger prune_dead_surfaces() via surface B's acquire. */
    assert(nk::core::handles().erase(surface_a, nk::core::ResourceType::surface));

    nk_surface_frame frame_b = NK_INVALID_HANDLE;
    nk_surface_frame_target target_b{};
    target_b.struct_size = sizeof(target_b);
    assert(nk_surface_acquire_frame(surface_b, &frame_b, &target_b) == NK_OK);
    assert(nk_surface_cancel_frame(frame_b) == NK_OK);

    /* Surface A's completion must still finish with NK_OK and release its step,
       not NK_ERROR_INVALID_HANDLE. */
    poll_expect_frame_complete(surface_a, frame_a, NK_OK);
    assert(state_a.released.load() == 1);

    assert(nk_surface_destroy(surface_b) == NK_OK);
}

void run_for_render_thread(nk_render_thread render_thread) {
    nk_init_options init{};
    init.struct_size = sizeof(init);
    init.api_version = NK_API_VERSION;
    init.render_thread = render_thread;
    assert(nk_init(&init) == NK_OK);

    nk_window_options window_options{};
    window_options.struct_size = sizeof(window_options);
    window_options.width = 320;
    window_options.height = 240;
    window_options.title = "NativeKit surface teardown races test";
    nk_window window = NK_INVALID_HANDLE;
    assert(nk_window_create(&window_options, &window) == NK_OK);
    pump_events(10);

    const bool dedicated = render_thread == NK_RENDER_THREAD_DEDICATED;
    test_submit_after_surface_destroy(window);
    test_destroy_while_in_flight_retains_image(window, dedicated);
    if (dedicated) {
        test_multi_surface_reentrant_finish_and_order(window);
        test_prune_dead_surfaces_preserves_queue_owned_ticket(window);
    } else {
        test_ui_thread_standalone_no_stale_completion(window);
    }
    test_frame_callback_destroys_surface(window);
    test_frame_callback_destroys_parent_window();
    test_reentrant_surface_destroy_from_step_release(window, dedicated);

    assert(nk_window_destroy(window) == NK_OK);
    nk_shutdown();
}

} // namespace

int main() {
    run_for_render_thread(NK_RENDER_THREAD_DEDICATED);
    run_for_render_thread(NK_RENDER_THREAD_UI);
    return 0;
}
