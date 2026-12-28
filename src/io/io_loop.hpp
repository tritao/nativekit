#pragma once

#include "nativekit.h"

#include <cstdint>
#include <functional>
#include <memory>

#if !defined(NK_BACKEND_WEB)
#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#endif
#include <uv.h>
#endif

namespace nk::io {

#if !defined(NK_BACKEND_WEB)

class IoLoop {
  public:
    static IoLoop &instance() noexcept;

    /** Ensures the single private libuv I/O thread is running. Thread-safe. */
    nk_result ensure_started() noexcept;

    /** Returns true if called on the I/O loop thread. */
    bool is_io_thread() const noexcept;

    /** Returns the active uv_loop_t*. Must only be called on the I/O loop thread. */
    uv_loop_t *loop() noexcept;

    /** One queued command: a plain function, what it works on, and a word of arguments. */
    using Command = void (*)(const std::shared_ptr<void> &context, std::uint64_t argument) noexcept;

    /** Queues work onto the I/O loop thread, waking it only when nothing was queued yet. The
     * queue's storage is reused: posting a command allocates nothing once the loop is warm. */
    nk_result post(Command command, std::shared_ptr<void> context,
                   std::uint64_t argument = 0) noexcept;

    /** As above for any callable, which is allocated. */
    nk_result post(std::function<void()> task) noexcept;

    /** Announces an event queued with push_event_deferring_wake(). The application thread is woken
     * before the loop next blocks, or at once when a batch of events waits for it. Must only be
     * called on the I/O loop thread. */
    void note_deferred_event() noexcept;

    /** Runs work on the I/O loop thread and waits for completion. */
    nk_result run_sync(std::function<void()> task) noexcept;

    /** Stops the I/O loop thread and closes the uv_loop_t cleanly. */
    void shutdown() noexcept;

  private:
    IoLoop() = default;
    ~IoLoop();

    IoLoop(const IoLoop &) = delete;
    IoLoop &operator=(const IoLoop &) = delete;

    void thread_main() noexcept;
    void drain_queue() noexcept;
    void wake_application() noexcept;
    static void on_wakeup(uv_async_t *handle) noexcept;
    static void on_prepare(uv_prepare_t *handle) noexcept;

    struct Impl;
    Impl *impl_ = nullptr;
};

#endif

/** Stops the private native I/O loop during nk_shutdown(). */
void shutdown() noexcept;

} // namespace nk::io
