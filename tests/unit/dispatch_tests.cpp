#include "nativekit.h"

#include <cassert>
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

} // namespace

int main() {
    check_render_thread_choice();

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
