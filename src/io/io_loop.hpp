#pragma once

#include "nativekit.h"

#include <functional>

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

    /** Queues work onto the I/O loop thread and wakes it via uv_async_send(). */
    nk_result post(std::function<void()> task) noexcept;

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
    static void on_wakeup(uv_async_t *handle) noexcept;

    struct Impl;
    Impl *impl_ = nullptr;
};

#endif

/** Stops the private native I/O loop during nk_shutdown(). */
void shutdown() noexcept;

} // namespace nk::io
