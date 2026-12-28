#include "nativekit.h"

#include "core/error.hpp"
#include "core/event_queue.hpp"
#include "core/executor.hpp"
#include "core/frame_backend.hpp"
#include "core/request.hpp"
#include "core/runtime.hpp"
#include "core/worker_pool.hpp"
#include "core/system_internal.hpp"
#include "core/trace.hpp"
#include "core/task.hpp"
#include "io/io_loop.hpp"
#include "io/io_net.hpp"
#include "net/http_server.hpp"
#include "net/net_backend.hpp"
#if defined(NK_BACKEND_WEB)
#include "web/host.h"
#endif

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <mutex>
#include <new>
#include <thread>
#include <utility>
#include <vector>

namespace {
std::mutex state_mutex;
std::unique_ptr<nk::core::EventQueue> event_queue;
nk::core::HandleRegistry handle_registry;
std::atomic<nk_request_id> next_request{1};
std::atomic<std::uint64_t> generation_counter{0};
std::atomic<std::uint64_t> active_generation{0};
std::atomic<std::uint64_t> event_wake_sequence{0};
std::mutex event_wake_mutex;
std::condition_variable event_wake_condition;
/* Set by the push that wakes the application thread, cleared by that thread before it looks at the
 * queue for the last time. Pushes in between need no wake: that look finds them. */
std::atomic<bool> event_wake_pending{false};
constexpr std::uint32_t default_queue_capacity = 1024;
/* Polls answered from the queue since the last pump; nk_poll_event runs on the UI thread only. */
std::uint32_t polls_since_pump = 0;
constexpr std::uint32_t max_polls_between_pumps = 64;
std::mutex shutdown_hook_mutex;
std::vector<nk::core::RuntimeShutdownHook> shutdown_hooks;

nk_result queue_event(nk::core::QueuedEvent event, bool &coalesced) noexcept {
    if (event.kind == NK_EVENT_SURFACE_LOST)
        nk::core::mark_surface_frames_lost(event.source);
    coalesced = false;
    nk_result result = NK_ERROR_NOT_INITIALIZED;
    {
        std::lock_guard lock(state_mutex);
        if (event_queue) {
#if NK_ENABLE_NO_EXCEPTIONS
            result = event_queue->push(std::move(event), &coalesced);
#else
            try {
                result = event_queue->push(std::move(event), &coalesced);
            } catch (const std::bad_alloc &) {
                result = NK_ERROR_OUT_OF_MEMORY;
            } catch (...) {
                result = NK_ERROR_UNKNOWN;
            }
#endif
        }
    }
    return result;
}

bool valid_event_struct(const nk_event *event) {
    return event && event->struct_size >= sizeof(nk_event);
}
} // namespace

namespace nk::core {

nk_capabilities optional_capabilities() noexcept {
    nk_capabilities capabilities = dynamic_library_capabilities() | nk::net::capabilities() |
                                   nk::http_server::capabilities() | nk::io_net::capabilities();
#if !defined(NK_HEADLESS)
    capabilities |= NK_CAP_TRANSPORT;
#endif
    return capabilities;
}

nk_result require_ui_thread() noexcept {
    /* Platform and application APIs stay on the nk_init() thread; physical
       render backends use the dedicated RENDER executor. */
    return require_executor(NK_EXECUTOR_APP);
}

HandleRegistry &handles() noexcept {
    return handle_registry;
}

nk_result push_event(QueuedEvent event) noexcept {
    bool coalesced = false;
    return push_event(std::move(event), coalesced);
}

nk_result push_event(QueuedEvent event, bool &coalesced) noexcept {
    const nk_result result = queue_event(std::move(event), coalesced);
    if (result == NK_OK && !coalesced)
        wake_for_events();
    return result;
}

nk_result push_event_deferring_wake(QueuedEvent event) noexcept {
    bool coalesced = false;
    return queue_event(std::move(event), coalesced);
}

void wake_for_events() noexcept {
#if defined(NK_BACKEND_WEB)
    /* The browser host schedules its next tick from this call: it keeps every one. */
    event_wake_condition.notify_all();
    nk::web::wake_app();
#else
    if (event_wake_pending.exchange(true, std::memory_order_acq_rel))
        return;
    {
        /* A waiter between its check and its sleep holds the mutex: the notification waits. */
        std::lock_guard lock(event_wake_mutex);
    }
    event_wake_condition.notify_all();
#if defined(NK_BACKEND_GTK) || defined(NK_BACKEND_WINDOWS)
    nk::backend::wake_event_wait();
#endif
#endif
}

void rearm_event_wake() noexcept {
    /* An exchange, not a store: it synchronizes with every push that saw the flag set, so the check
     * that follows sees their events. */
    event_wake_pending.exchange(false, std::memory_order_acq_rel);
}

nk_request_id next_request_id() noexcept {
    auto request = next_request.fetch_add(1, std::memory_order_relaxed);
    if (request == NK_INVALID_REQUEST_ID)
        request = next_request.fetch_add(1, std::memory_order_relaxed);
    return request;
}

std::uint64_t runtime_generation() noexcept {
    return active_generation.load(std::memory_order_acquire);
}

bool is_runtime_generation(std::uint64_t generation) noexcept {
    return generation != 0 && generation == runtime_generation();
}

bool events_pending() noexcept {
    std::lock_guard lock(state_mutex);
    return event_queue && !event_queue->empty();
}

std::uint64_t wake_sequence() noexcept {
    return event_wake_sequence.load(std::memory_order_acquire);
}

bool wait_for_wake(std::uint64_t sequence, std::chrono::milliseconds timeout) noexcept {
    std::unique_lock lock(event_wake_mutex);
    return event_wake_condition.wait_for(lock, timeout, [sequence] {
        return event_wake_sequence.load(std::memory_order_acquire) != sequence || events_pending();
    });
}

void wake_events() noexcept {
    event_wake_sequence.fetch_add(1, std::memory_order_release);
    event_wake_condition.notify_all();
#if defined(NK_BACKEND_GTK) || defined(NK_BACKEND_WINDOWS)
    nk::backend::wake_event_wait();
#elif defined(NK_BACKEND_WEB)
    nk::web::wake_app();
#endif
}

void register_runtime_shutdown_hook(RuntimeShutdownHook hook) noexcept {
    if (!hook)
        return;
    std::lock_guard lock(shutdown_hook_mutex);
    if (std::find(shutdown_hooks.begin(), shutdown_hooks.end(), hook) == shutdown_hooks.end())
        shutdown_hooks.push_back(hook);
}

void run_runtime_shutdown_hooks() noexcept {
    std::vector<RuntimeShutdownHook> hooks;
    {
        std::lock_guard lock(shutdown_hook_mutex);
        hooks = shutdown_hooks;
    }
    for (const auto hook : hooks)
        if (hook)
            hook();
}

} // namespace nk::core

extern "C" {

uint32_t NK_CALL nk_api_version(void) {
    return NK_API_VERSION;
}

uint64_t NK_CALL nk_runtime_generation(void) {
    return nk::core::runtime_generation();
}

nk_result NK_CALL nk_init(const nk_init_options *options) {
    nk::core::clear_error();
    constexpr auto init_prefix_size = offsetof(nk_init_options, application_id);
    if (!options || options->struct_size < init_prefix_size) {
        nk::core::set_error("nk_init_options is missing or too small");
        return NK_ERROR_INVALID_ARGUMENT;
    }
    if (options->api_version != NK_API_VERSION) {
        nk::core::set_error("unsupported NativeKit API version");
        return NK_ERROR_UNSUPPORTED;
    }
    std::lock_guard lock(state_mutex);
    if (event_queue) {
        nk::core::set_error("NativeKit is already initialized");
        return NK_ERROR_ALREADY_INITIALIZED;
    }
    const auto capacity =
        options->event_queue_capacity == 0 ? default_queue_capacity : options->event_queue_capacity;
    nk::core::system_initialize(options);
    event_queue = std::make_unique<nk::core::EventQueue>(capacity);
    nk::core::bind_main_thread();
    const auto render_result = nk::core::start_render_executor(options->render_thread);
    if (render_result != NK_OK) {
        nk::core::unbind_main_thread();
        event_queue.reset();
        nk::core::system_shutdown();
        /* An unsupported or unknown choice keeps its own message. */
        if (render_result != NK_ERROR_UNSUPPORTED && render_result != NK_ERROR_INVALID_ARGUMENT)
            nk::core::set_error("could not initialize the render executor");
        return render_result;
    }
    auto generation = generation_counter.fetch_add(1, std::memory_order_relaxed) + 1;
    if (generation == 0)
        generation = generation_counter.fetch_add(1, std::memory_order_relaxed) + 1;
    active_generation.store(generation, std::memory_order_release);
    const auto task_result = nk::core::task_runtime_initialize(generation);
    if (task_result != NK_OK) {
        active_generation.store(0, std::memory_order_release);
        nk::core::stop_render_executor();
        nk::core::unbind_main_thread();
        event_queue.reset();
        nk::core::system_shutdown();
        nk::core::set_error("could not initialize the native task executor");
        return task_result;
    }
    return NK_OK;
}

void NK_CALL nk_shutdown(void) {
    /* Stop accepting task work before any backend teardown can produce
     * callbacks. The task runtime joins native workers and drops queued
     * cooperative work for this generation. */
    nk::core::task_runtime_shutdown();
    /* Audio streaming jobs use the reusable signal pool and must be joined
     * before backend resources and their owning handles are released. */
    nk::core::shutdown_worker_pool();
    nk::core::stop_render_executor();
    nk::core::run_runtime_shutdown_hooks();
    /* Close any acquired physical frame before a backend destroys its
       surface/window resources.  This also handles render work discarded
       while the dedicated executor was stopping. */
    nk::core::clear_frame_tickets();
    nk::net::shutdown();
    nk::http_server::shutdown();
    nk::io_net::shutdown();
    nk::io::shutdown();
    nk::core::clear_app_tasks();
    /* Backend resources are still valid while system leases are released. */
    nk::core::system_shutdown();
    nk::backend::shutdown();
    nk::core::clear_resource_loads();
    nk::core::requests().clear();
    std::lock_guard lock(state_mutex);
    handle_registry.clear();
    event_queue.reset();
    active_generation.store(0, std::memory_order_release);
    nk::core::unbind_main_thread();
    nk::net::backend_shutdown();
    nk::core::clear_error();
}

const char *NK_CALL nk_last_error(void) {
    return nk::core::last_error();
}

nk_result NK_CALL nk_poll_event(nk_event *event) {
    nk::core::clear_error();
    if (!valid_event_struct(event)) {
        nk::core::set_error("nk_event is missing or too small");
        return NK_ERROR_INVALID_ARGUMENT;
    }
    if (event->data) {
        nk::core::set_error("nk_event contains unreleased data");
        return NK_ERROR_INVALID_ARGUMENT;
    }
    const auto thread_result = nk::core::require_ui_thread();
    if (thread_result != NK_OK)
        return thread_result;
    nk::core::drain_app_tasks();
    if (nk::core::poll_frame_completion(*event))
        return NK_OK;
    /* Return the events already queued before pumping again: a pump can render frames, and
     * rendering between the events of one burst delays the rest of it. Background threads keep
     * queueing too, so the pump never waits for more than a bounded number of polls. */
    if (!nk::core::events_pending() || ++polls_since_pump >= max_polls_between_pumps) {
        polls_since_pump = 0;
        nk::backend::pump_events();
    }
    nk::core::run_cooperative_tasks();
    if (nk::core::poll_frame_completion(*event))
        return NK_OK;
    nk_result result = NK_OK;
    std::uint64_t os_time_ns = 0;
    {
        std::lock_guard lock(state_mutex);
        result = event_queue->poll(*event, &os_time_ns);
        if (result == NK_OK && event->kind == NK_EVENT_NONE) {
            nk::core::rearm_event_wake();
            result = event_queue->poll(*event, &os_time_ns);
        }
    }
    if (result == NK_OK) {
        switch (event->kind) {
        case NK_EVENT_POINTER_MOVE:
            NK_TRACE_EVENT(NK_TRACE_EVENT_POLLED_MOVE, os_time_ns, 0, 0);
            break;
        case NK_EVENT_POINTER_BUTTON:
            NK_TRACE_EVENT(NK_TRACE_EVENT_POLLED_BUTTON, os_time_ns, 0, 0);
            break;
        case NK_EVENT_KEY:
            NK_TRACE_EVENT(NK_TRACE_EVENT_POLLED_KEY, os_time_ns, 0, 0);
            break;
        case NK_EVENT_WINDOW_RESIZE:
        case NK_EVENT_SURFACE_RESIZE:
            /* Both payloads start with the new width and height. */
            if (NK_TRACE_ACTIVE() && event->data && event->data_size >= 2 * sizeof(std::int32_t)) {
                std::int32_t size[2];
                std::memcpy(size, event->data, sizeof(size));
                NK_TRACE_EVENT(event->kind == NK_EVENT_WINDOW_RESIZE
                                   ? NK_TRACE_EVENT_POLLED_WINDOW_RESIZE
                                   : NK_TRACE_EVENT_POLLED_SURFACE_RESIZE,
                               0, size[0], size[1]);
            }
            break;
        default:
            break;
        }
    }
    if (result == NK_OK && nk::core::dispatch_resource_data_event(*event))
        nk_event_release(event);
    return result;
}

void NK_CALL nk_event_release(nk_event *event) {
    if (!event)
        return;
    delete[] static_cast<const std::byte *>(event->data);
    const auto size = event->struct_size;
    *event = {};
    event->struct_size = size;
}
}
