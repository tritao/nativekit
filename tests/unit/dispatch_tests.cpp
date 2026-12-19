#include "nativekit.h"
#include "nativekit_graphics.h"

#include <atomic>
#include <cassert>
#include <chrono>
#include <thread>

namespace {

struct TaskRecord {
    int runs = 0;
    nk_executor executor = NK_EXECUTOR_WORKER;
    std::thread::id thread;
};

void NK_CALL record_task(void *user_data) {
    auto *record = static_cast<TaskRecord *>(user_data);
    record->runs++;
    record->executor = nk_executor_current();
    record->thread = std::this_thread::get_id();
}

int nested_runs = 0;

void NK_CALL nested_task(void *) {
    nested_runs++;
}

void NK_CALL dispatch_nested_task(void *) {
    assert(nk_dispatch_to_app(&nested_task, nullptr) == NK_OK);
}

nk_event_kind poll_once() {
    nk_event event{};
    event.struct_size = sizeof(event);
    assert(nk_poll_event(&event) == NK_OK);
    const nk_event_kind kind = event.kind;
    nk_event_release(&event);
    return kind;
}

/* Starts a runtime on `render_thread`; returns nk_init's result, with the runtime shut down again.
   A dedicated render thread is not the init thread; the UI thread is. */
nk_result init_rendering_on(nk_render_thread render_thread) {
    nk_init_options options{};
    options.struct_size = sizeof(options);
    options.api_version = NK_API_VERSION;
    options.render_thread = render_thread;
    const nk_result result = nk_init(&options);
    if (result != NK_OK) {
        assert(nk_runtime_generation() == 0);
        return result;
    }
    assert(nk_executor_is_current(NK_EXECUTOR_RENDER) ==
           (render_thread == NK_RENDER_THREAD_UI ? 1 : 0));
    nk_shutdown();
    return result;
}

void check_render_thread_choice() {
    /* Every backend has one of the two; the web only the UI thread, and the backends without GTK's
       copy only a dedicated one. */
    const nk_result dedicated = init_rendering_on(NK_RENDER_THREAD_DEDICATED);
    const nk_result ui = init_rendering_on(NK_RENDER_THREAD_UI);
    assert(dedicated == NK_OK || dedicated == NK_ERROR_UNSUPPORTED);
    assert(ui == NK_OK || ui == NK_ERROR_UNSUPPORTED);
    assert(dedicated == NK_OK || ui == NK_OK);
    if (dedicated == NK_OK)
        assert(init_rendering_on(NK_RENDER_THREAD_DEFAULT) == NK_OK);
    assert(init_rendering_on(static_cast<nk_render_thread>(42)) == NK_ERROR_INVALID_ARGUMENT);
}

struct RenderTaskRecord {
    std::atomic<int> runs{0};
    std::atomic<int> cleanups{0};
    std::atomic<int> executor{NK_EXECUTOR_WORKER};
    std::thread::id thread;
};

void NK_CALL record_render_task(void *user_data) {
    auto *record = static_cast<RenderTaskRecord *>(user_data);
    record->thread = std::this_thread::get_id();
    record->executor = nk_executor_current();
    record->runs++;
}

void NK_CALL record_render_cleanup(void *user_data) {
    auto *record = static_cast<RenderTaskRecord *>(user_data);
    /* Cleanup follows the task, on the same executor. */
    assert(record->runs == 1 || record->runs == 0);
    record->cleanups++;
}

bool wait_for(const std::atomic<int> &value, int expected) {
    for (int attempt = 0; attempt < 2000 && value.load() != expected; ++attempt)
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    return value.load() == expected;
}

nk_result start_rendering_on(nk_render_thread render_thread) {
    nk_init_options options{};
    options.struct_size = sizeof(options);
    options.api_version = NK_API_VERSION;
    options.render_thread = render_thread;
    return nk_init(&options);
}

void check_render_dispatch() {
    RenderTaskRecord idle;
    assert(nk_dispatch_to_render(&record_render_task, &record_render_cleanup, &idle) ==
           NK_ERROR_NOT_INITIALIZED);
    assert(idle.cleanups == 0);

    if (start_rendering_on(NK_RENDER_THREAD_DEDICATED) == NK_OK) {
        assert(nk_dispatch_to_render(nullptr, nullptr, nullptr) == NK_ERROR_INVALID_ARGUMENT);
        /* The render thread runs the task, then its cleanup, without a poll on the init thread. */
        RenderTaskRecord record;
        assert(nk_dispatch_to_render(&record_render_task, &record_render_cleanup, &record) ==
               NK_OK);
        assert(wait_for(record.cleanups, 1));
        assert(record.runs == 1);
        assert(record.executor == NK_EXECUTOR_RENDER);
        assert(record.thread != std::this_thread::get_id());
        /* A task without a cleanup runs alone. */
        RenderTaskRecord bare;
        assert(nk_dispatch_to_render(&record_render_task, nullptr, &bare) == NK_OK);
        assert(wait_for(bare.runs, 1));
        assert(bare.cleanups == 0);
        nk_shutdown();
    }

    if (start_rendering_on(NK_RENDER_THREAD_UI) == NK_OK) {
        /* RENDER aliases the application executor: the task waits for the next poll there. */
        RenderTaskRecord record;
        assert(nk_dispatch_to_render(&record_render_task, &record_render_cleanup, &record) ==
               NK_OK);
        assert(record.runs == 0);
        assert(poll_once() == NK_EVENT_NONE);
        assert(record.runs == 1);
        assert(record.cleanups == 1);
        assert(record.thread == std::this_thread::get_id());
        /* Shutdown discards a queued task but still runs its cleanup. */
        RenderTaskRecord discarded;
        assert(nk_dispatch_to_render(&record_render_task, &record_render_cleanup, &discarded) ==
               NK_OK);
        nk_shutdown();
        assert(discarded.runs == 0);
        assert(discarded.cleanups == 1);
    }
}

int step_runs = 0;
int step_releases = 0;

nk_result NK_CALL count_step(void *, const nk_surface_frame_target *) {
    step_runs++;
    return NK_OK;
}

void NK_CALL count_step_release(void *user_data) {
    assert(user_data == &step_releases);
    step_releases++;
}

void check_module_frame_steps() {
    nk_surface_frame_step step = 0;
    assert(nk_surface_frame_step_create(nullptr, nullptr, nullptr, &step) ==
           NK_ERROR_INVALID_ARGUMENT);
    assert(nk_surface_frame_step_create(&count_step, nullptr, nullptr, nullptr) ==
           NK_ERROR_INVALID_ARGUMENT);
    assert(start_rendering_on(NK_RENDER_THREAD_DEFAULT) == NK_OK);
    /* A step destroyed unsubmitted never runs, and releases its data once. */
    assert(nk_surface_frame_step_create(&count_step, &count_step_release, &step_releases, &step) ==
           NK_OK);
    assert(step != 0);
    assert(step_releases == 0);
    assert(nk_surface_frame_step_destroy(step) == NK_OK);
    assert(step_runs == 0);
    assert(step_releases == 1);
    assert(nk_surface_frame_step_destroy(step) == NK_ERROR_INVALID_HANDLE);
    assert(step_releases == 1);
    /* Creation is platform-executor work. */
    std::thread worker([] {
        nk_surface_frame_step other = 0;
        assert(nk_surface_frame_step_create(&count_step, &count_step_release, &step_releases,
                                            &other) != NK_OK);
    });
    worker.join();
    assert(step_releases == 1);
    nk_shutdown();
}

} // namespace

int main() {
    check_render_thread_choice();
    check_render_dispatch();
    check_module_frame_steps();

    TaskRecord record;
    assert(nk_runtime_generation() == 0);
    assert(nk_executor_current() == NK_EXECUTOR_WORKER);
    assert(nk_executor_is_current(NK_EXECUTOR_APP) == 0);
    assert(nk_dispatch_to_app(&record_task, &record) == NK_ERROR_NOT_INITIALIZED);

    nk_init_options options{};
    options.struct_size = sizeof(options);
    options.api_version = NK_API_VERSION;
    options.application_id = "dev.nativekit.dispatch-tests";
    assert(nk_init(&options) == NK_OK);
    assert(nk_runtime_generation() != 0);

    const std::thread::id app_thread = std::this_thread::get_id();
    assert(nk_executor_current() == NK_EXECUTOR_APP);
    /* PLATFORM and APP stay on the init thread. */
    assert(nk_executor_is_current(NK_EXECUTOR_PLATFORM) == 1);
    assert(nk_executor_is_current(NK_EXECUTOR_APP) == 1);
    assert(nk_executor_is_current(NK_EXECUTOR_WORKER) == 0);
    assert(nk_executor_is_current(static_cast<nk_executor>(42)) == 0);
    assert(nk_dispatch_to_app(nullptr, nullptr) == NK_ERROR_INVALID_ARGUMENT);

    std::thread worker([&] {
        assert(nk_executor_current() == NK_EXECUTOR_WORKER);
        assert(nk_executor_is_current(NK_EXECUTOR_WORKER) == 1);
        assert(nk_executor_is_current(NK_EXECUTOR_APP) == 0);
        for (int task = 0; task < 3; ++task)
            assert(nk_dispatch_to_app(&record_task, &record) == NK_OK);
        /* Queuing never runs the task on the calling thread. */
        assert(record.runs == 0);
    });
    worker.join();
    assert(record.runs == 0);

    assert(poll_once() == NK_EVENT_NONE);
    assert(record.runs == 3);
    assert(record.executor == NK_EXECUTOR_APP);
    assert(record.thread == app_thread);

    /* Work queued from inside a task runs on the following poll. */
    assert(nk_dispatch_to_app(&dispatch_nested_task, nullptr) == NK_OK);
    assert(poll_once() == NK_EVENT_NONE);
    assert(nested_runs == 0);
    assert(poll_once() == NK_EVENT_NONE);
    assert(nested_runs == 1);

    /* Shutdown discards queued work instead of running it. */
    const int runs_before_shutdown = record.runs;
    assert(nk_dispatch_to_app(&record_task, &record) == NK_OK);
    nk_shutdown();
    assert(record.runs == runs_before_shutdown);
    assert(nk_runtime_generation() == 0);
    assert(nk_executor_current() == NK_EXECUTOR_WORKER);
    assert(nk_dispatch_to_app(&record_task, &record) == NK_ERROR_NOT_INITIALIZED);
    return 0;
}
