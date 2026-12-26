/*
 * Finishing a surface's completed frame must release its frame steps before
 * poll_frame_completion() drains completed_frames, while still delivering
 * NK_EVENT_SURFACE_FRAME_COMPLETE for non-standalone frames and suppressing it
 * for standalone frames.
 */
#include "nativekit.h"
#include "nativekit_graphics.h"
#include "nativekit_window.h"

#include "core/frame_backend.hpp"

#include <atomic>
#include <cassert>
#include <chrono>
#include <memory>
#include <thread>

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

struct ModuleStepState {
    nk_surface surface = NK_INVALID_HANDLE;
    nk_result execute_result = NK_OK;
    std::atomic<int> executed{0};
    std::atomic<int> released{0};
    bool reentrant_step_ok = false;
};

nk_result NK_CALL run_module_step(void *user_data, const nk_surface_frame_target *target) {
    auto *state = static_cast<ModuleStepState *>(user_data);
    if (state->execute_result == NK_OK) {
        const nk_result submitted = nk_frame_backend_submit(target);
        if (submitted != NK_OK) {
            state->executed.fetch_add(1);
            return submitted;
        }
        nk::core::mark_frame_render_submitted(target->frame);
    }
    state->executed.fetch_add(1);
    return state->execute_result;
}

nk_result NK_CALL noop_step(void *, const nk_surface_frame_target *) {
    return NK_OK;
}

void NK_CALL release_module_step(void *user_data) {
    auto *state = static_cast<ModuleStepState *>(user_data);
    /* Releasing a finished step must not hold frame_mutex, so re-entrant step
       registration and open-frame checks cannot deadlock. */
    assert(!nk::core::surface_has_open_frame(state->surface));
    nk_surface_frame_step probe = NK_INVALID_HANDLE;
    const nk_result created = nk_surface_frame_step_create(&noop_step, nullptr, nullptr, &probe);
    const nk_result destroyed =
        created == NK_OK ? nk_surface_frame_step_destroy(probe) : NK_ERROR_UNKNOWN;
    state->reentrant_step_ok = created == NK_OK && destroyed == NK_OK;
    state->released.fetch_add(1);
}

struct StandalonePayload {
    std::atomic<int> executed{0};
    std::atomic<int> completed{0};
    std::atomic<int> *destroyed = nullptr;
    nk_result completed_result = NK_ERROR_UNKNOWN;

    ~StandalonePayload() {
        if (destroyed)
            destroyed->fetch_add(1);
    }
};

void wait_until_completion_pending(const std::atomic<int> &executed) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while ((executed.load() == 0 || !nk::core::frame_completions_pending()) &&
           std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    assert(executed.load() == 1);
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

void poll_expect_no_frame_complete(nk_surface_frame frame) {
    for (int iteration = 0; iteration < 32; ++iteration) {
        nk_event event{};
        event.struct_size = sizeof(event);
        assert(nk_poll_event(&event) == NK_OK);
        assert(!(event.kind == NK_EVENT_SURFACE_FRAME_COMPLETE && event.request_id == frame));
        const nk_event_kind kind = event.kind;
        nk_event_release(&event);
        if (kind == NK_EVENT_NONE)
            break;
    }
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
    window_options.title = "NativeKit frame step release test";
    nk_window window = NK_INVALID_HANDLE;
    assert(nk_window_create(&window_options, &window) == NK_OK);
    const nk_surface surface = create_surface(window);
    pump_events(20);

    const bool dedicated = render_thread == NK_RENDER_THREAD_DEDICATED;

    /* 1. Successful non-standalone frame: step releases during finish_surface_frame_completions()
          (or immediately on UI-thread submit), BEFORE poll_frame_completion() runs. */
    {
        nk_surface_frame frame = NK_INVALID_HANDLE;
        nk_surface_frame_target target{};
        target.struct_size = sizeof(target);
        assert(nk_surface_acquire_frame(surface, &frame, &target) == NK_OK);

        ModuleStepState state{};
        state.surface = surface;
        state.execute_result = NK_OK;
        nk_surface_frame_step step = NK_INVALID_HANDLE;
        assert(nk_surface_frame_step_create(&run_module_step, &release_module_step, &state,
                                            &step) == NK_OK);
        assert(nk_surface_frame_submit(frame, &step, 1) == NK_OK);

        if (dedicated) {
            wait_until_completion_pending(state.executed);
            assert(state.released.load() == 0);
            nk::core::finish_surface_frame_completions(surface);
        }

        assert(!nk::core::surface_has_open_frame(surface));
        assert(state.released.load() == 1);
        assert(state.reentrant_step_ok);

        /* Finishing again before polling must be idempotent. */
        nk::core::finish_surface_frame_completions(surface);
        assert(state.released.load() == 1);

        /* The completion event still arrives afterward with the exact surface, frame, and result.
         */
        poll_expect_frame_complete(surface, frame, NK_OK);
        assert(state.released.load() == 1);
    }

    /* 2. Failed non-standalone frame: step still releases before polling, and the failure result
          is preserved in NK_EVENT_SURFACE_FRAME_COMPLETE. */
    {
        nk_surface_frame frame = NK_INVALID_HANDLE;
        nk_surface_frame_target target{};
        target.struct_size = sizeof(target);
        assert(nk_surface_acquire_frame(surface, &frame, &target) == NK_OK);

        ModuleStepState state{};
        state.surface = surface;
        state.execute_result = NK_ERROR_UNKNOWN;
        nk_surface_frame_step step = NK_INVALID_HANDLE;
        assert(nk_surface_frame_step_create(&run_module_step, &release_module_step, &state,
                                            &step) == NK_OK);
        assert(nk_surface_frame_submit(frame, &step, 1) == NK_OK);

        if (dedicated) {
            wait_until_completion_pending(state.executed);
            assert(state.released.load() == 0);
            nk::core::finish_surface_frame_completions(surface);
        }

        assert(!nk::core::surface_has_open_frame(surface));
        assert(state.released.load() == 1);
        assert(state.reentrant_step_ok);

        poll_expect_frame_complete(surface, frame, NK_ERROR_UNKNOWN);
        assert(state.released.load() == 1);
    }

    /* 3. Standalone frame: clearing steps after completion must NOT flip standalone() to false;
          payload is released before polling and NO NK_EVENT_SURFACE_FRAME_COMPLETE is emitted. */
    {
        nk_surface_frame frame = NK_INVALID_HANDLE;
        nk_surface_frame_target target{};
        target.struct_size = sizeof(target);
        assert(nk_surface_acquire_frame(surface, &frame, &target) == NK_OK);

        std::atomic<int> destroyed{0};
        auto payload = std::make_shared<StandalonePayload>();
        payload->destroyed = &destroyed;
        auto *raw_payload = payload.get();

        auto execute = [](void *data, const nk::core::FrameTicket &ticket) -> nk_result {
            auto *p = static_cast<StandalonePayload *>(data);
            const nk_result submitted = ticket.backend.submit(ticket);
            if (submitted == NK_OK)
                nk::core::mark_frame_render_submitted(ticket.frame);
            p->executed.fetch_add(1);
            return submitted;
        };
        auto complete = [](void *data, nk_result result) noexcept {
            auto *p = static_cast<StandalonePayload *>(data);
            assert(p->destroyed->load() == 0);
            p->completed_result = result;
            p->completed.fetch_add(1);
        };

        nk_surface_frame_step step = NK_INVALID_HANDLE;
        assert(nk::core::register_frame_step({std::move(payload), execute, complete}, &step) ==
               NK_OK);
        assert(nk_surface_frame_submit(frame, &step, 1) == NK_OK);

        if (dedicated) {
            wait_until_completion_pending(raw_payload->executed);
            assert(destroyed.load() == 0);
            nk::core::finish_surface_frame_completions(surface);
        }

        assert(!nk::core::surface_has_open_frame(surface));
        assert(destroyed.load() == 1);
        poll_expect_no_frame_complete(frame);
    }

    assert(nk_surface_destroy(surface) == NK_OK);
    assert(nk_window_destroy(window) == NK_OK);
    nk_shutdown();
}

} // namespace

int main() {
    run_for_render_thread(NK_RENDER_THREAD_DEDICATED);
    run_for_render_thread(NK_RENDER_THREAD_UI);
    return 0;
}
