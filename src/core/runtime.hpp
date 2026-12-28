#pragma once

#include "core/event_queue.hpp"
#include "core/handle_registry.hpp"
#include "core/internal_api.hpp"
#include "nativekit_window.h"
#include "nativekit_clipboard.h"
#include "nativekit_file_watch.h"

#include <cstdint>
#include <chrono>

namespace nk::core {

using RuntimeShutdownHook = void (*)() noexcept;
using ResourceDataHandler = void (*)(nk_request_id request, nk_result result, const void *data,
                                     uint64_t data_size, void *user_data) noexcept;
using ResourceDataHandlerCleanup = void (*)(void *user_data) noexcept;

NK_INTERNAL_API nk_result require_ui_thread() noexcept;
NK_INTERNAL_API HandleRegistry &handles() noexcept;
NK_INTERNAL_API nk_result push_event(QueuedEvent event) noexcept;
/** As push_event, and sets `coalesced` when a queued event stood for this one: then nothing was
 * queued and nothing was woken. */
nk_result push_event(QueuedEvent event, bool &coalesced) noexcept;
/** As push_event, without waking the application thread: the caller calls wake_for_events() once
 * after a batch, before it blocks. */
nk_result push_event_deferring_wake(QueuedEvent event) noexcept;
/** Wakes the application thread for queued events, unless it was woken for earlier ones and has not
 * looked at the queue since. */
void wake_for_events() noexcept;
/** The application thread calls it before it checks the queue for the last time and blocks, or
 * reports that nothing is queued: events pushed from now on wake it again. */
void rearm_event_wake() noexcept;
nk_request_id next_request_id() noexcept;
NK_INTERNAL_API std::uint64_t runtime_generation() noexcept;
NK_INTERNAL_API bool is_runtime_generation(std::uint64_t generation) noexcept;
nk_result register_resource_load(nk_request_id request, ResourceDataHandler handler,
                                 void *user_data, ResourceDataHandlerCleanup cleanup) noexcept;
void unregister_resource_load(nk_request_id request) noexcept;
bool is_resource_load_pending(nk_request_id request) noexcept;
bool dispatch_resource_data_event(const nk_event &event) noexcept;
void clear_resource_loads() noexcept;
nk_result cancel_resource_load(nk_request_id request) noexcept;
nk_result start_resource_load(const struct nk_resource *resource, nk_request_id *out_request,
                              ResourceDataHandler handler = nullptr, void *user_data = nullptr,
                              ResourceDataHandlerCleanup cleanup = nullptr) noexcept;
/** Capabilities supplied by optional modules compiled into this library. */
nk_capabilities optional_capabilities() noexcept;
/** Capability supplied by the platform dynamic-library abstraction. */
nk_capabilities dynamic_library_capabilities() noexcept;
bool events_pending() noexcept;
std::uint64_t wake_sequence() noexcept;
bool wait_for_wake(std::uint64_t sequence, std::chrono::milliseconds timeout) noexcept;
void wake_events() noexcept;
/** Registers a module-owned cleanup hook invoked during nk_shutdown(). */
NK_INTERNAL_API void register_runtime_shutdown_hook(RuntimeShutdownHook hook) noexcept;
/** Runs registered module cleanup after the render executor has stopped. */
void run_runtime_shutdown_hooks() noexcept;

} // namespace nk::core

namespace nk::backend {
void pump_events() noexcept;
#if defined(NK_BACKEND_GTK) || defined(NK_BACKEND_WINDOWS)
bool wait_events(std::uint64_t sequence, std::chrono::milliseconds timeout) noexcept;
void wake_event_wait() noexcept;
#endif
#if defined(NK_BACKEND_WINDOWS)
bool needs_fast_pump() noexcept;
#endif
void shutdown() noexcept;
void schedule_cooperative_tasks() noexcept;
void stop_cooperative_tasks() noexcept;
nk_result file_watch_create(const nk_file_watch_options *options,
                            nk_file_watch *out_watch) noexcept;
nk_result file_watch_add_directory(nk_file_watch watch, const char *path,
                                   nk_bool recursive) noexcept;
nk_result file_watch_remove_directory(nk_file_watch watch, const char *path) noexcept;
nk_result file_watch_exclude_directory(nk_file_watch watch, const char *path) noexcept;
nk_result file_watch_destroy(nk_file_watch watch) noexcept;
nk_result clipboard_watch_start(const nk_clipboard_watch_options *options,
                                nk_clipboard_watch *out_watch) noexcept;
nk_result clipboard_watch_stop(nk_clipboard_watch watch) noexcept;
nk_result load_resource_async(const struct nk_resource *resource, nk_request_id request) noexcept;
nk_result cancel_resource_load(nk_request_id request) noexcept;
} // namespace nk::backend

namespace nk::transport {
nk_capabilities capabilities() noexcept;
void shutdown() noexcept;
} // namespace nk::transport
