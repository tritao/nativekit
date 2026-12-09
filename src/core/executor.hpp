#pragma once

#include "nativekit.h"
#include "core/internal_api.hpp"

#include <cstddef>
#include <cstdint>

namespace nk::core {

/** One unit of work queued for the application executor. */
struct AppTask {
    /** Logical destination retained for the future physical executor queues. */
    nk_executor executor = NK_EXECUTOR_APP;
    nk_task_fn fn = nullptr;
    void *user_data = nullptr;
    /** NativeKit-owned cleanup for user_data when a task is run or discarded. */
    void (*cleanup)(void *) noexcept = nullptr;
    /** Bytes charged against the bounded executor queue. */
    std::size_t bytes = 0;
};

/** Binds the calling thread as the platform/application executor. */
void bind_main_thread() noexcept;

/** Releases the executor binding; no thread is bound afterwards. */
void unbind_main_thread() noexcept;

/** Starts the render executor on the thread `choice` names (nk_render_thread), and stops
 * it. */
nk_result start_render_executor(nk_render_thread choice) noexcept;
void stop_render_executor() noexcept;

/** Enables strict render affinity after the UI handoff has moved to RENDER. */
void set_render_executor_exclusive(bool exclusive) noexcept;

/** Whether this runtime has a physical render thread. */
NK_INTERNAL_API bool render_executor_physical() noexcept;

/** Enables the test-only guard used to prove RENDER does not call platform APIs. */
NK_INTERNAL_API void set_render_surface_api_guard(bool enabled) noexcept;

/** Clears and reads platform/surface-affine calls attempted from RENDER. */
NK_INTERNAL_API void reset_render_surface_api_violations() noexcept;
NK_INTERNAL_API std::uint64_t render_surface_api_violations() noexcept;

/** Returns the logical executor of the calling thread, or NK_EXECUTOR_WORKER. */
nk_executor executor_current() noexcept;

/** Reports whether the calling thread satisfies `executor`'s affinity. */
bool executor_satisfies(nk_executor executor) noexcept;

/** Validates that the calling thread satisfies `executor`'s affinity. */
nk_result require_executor(nk_executor executor) noexcept;

/** Queues one task for the application executor without invoking it. */
nk_result dispatch_to_app(nk_task_fn fn, void *user_data) noexcept;

/**
 * Queues owned work for a logical executor. RENDER is routed to its physical
 * queue when the selected backend has a dedicated render thread; otherwise it
 * remains in the application queue without changing callers or the ABI.
 */
NK_INTERNAL_API nk_result dispatch_to_executor(nk_executor executor, nk_task_fn fn, void *user_data,
                                               void (*cleanup)(void *) noexcept,
                                               std::size_t bytes) noexcept;

/** Queues owned work on the physical render executor. */
NK_INTERNAL_API nk_result dispatch_to_render(nk_task_fn fn, void *user_data,
                                             void (*cleanup)(void *) noexcept,
                                             std::size_t bytes) noexcept;

/**
 * Runs `fn(user_data)` on the physical render executor after all previously queued
 * render tasks finish, bypassing queue capacity limits, and blocks until it runs or
 * the render executor stops. Returns true once completed (or when no physical render
 * executor is running / it is already stopping), and false only on deadlock-safety
 * rejection (called from the render thread) or allocation failure.
 */
NK_INTERNAL_API bool flush_render_executor(nk_task_fn fn = nullptr,
                                           void *user_data = nullptr) noexcept;

/** Test-only one-shot failure for a RENDER-to-PLATFORM dispatch. */
NK_INTERNAL_API void fail_next_platform_dispatch() noexcept;

/** Runs the tasks queued so far on the application executor. */
void drain_app_tasks() noexcept;

/** Reports whether tasks are queued on the application executor. */
bool app_tasks_pending() noexcept;

/** Discards queued tasks without invoking them. */
void clear_app_tasks() noexcept;

} // namespace nk::core
