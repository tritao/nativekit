#include "io/io_loop.hpp"

#include "core/error.hpp"
#include "core/runtime.hpp"
#include "core/thread_name.hpp"

#include <atomic>
#include <condition_variable>
#include <mutex>
#include <thread>
#include <utility>
#include <vector>

#if !defined(_WIN32)
#include <csignal>
#endif

namespace nk::io {

namespace {

#if !defined(_WIN32)
void ignore_sigpipe_once() noexcept {
    static std::once_flag flag;
    std::call_once(flag, [] {
        struct sigaction current {};
        if (sigaction(SIGPIPE, nullptr, &current) == 0 && current.sa_handler == SIG_DFL) {
            struct sigaction ignore {};
            ignore.sa_handler = SIG_IGN;
            sigemptyset(&ignore.sa_mask);
            sigaction(SIGPIPE, &ignore, nullptr);
        }
    });
}
#endif

/* Events queued before the application is woken while the loop still has work: enough that a wake
 * serves several requests, few enough that a second core starts on them at once. */
constexpr unsigned k_event_wake_batch = 32;
/* Batches of commands run before the loop looks at its sockets again. */
constexpr int k_max_drain_rounds = 8;

struct QueuedCommand {
    IoLoop::Command run;
    std::shared_ptr<void> context;
    std::uint64_t argument;
};

} // namespace

struct IoLoop::Impl {
    std::mutex lifecycle_mutex;
    std::mutex start_mutex;
    std::condition_variable start_cv;
    bool start_done = false;
    int start_err = 0;

    std::mutex queue_mutex;
    std::vector<QueuedCommand> queue;
    /* A wake is on its way or the loop is draining: either way it will look at the queue again. */
    bool wake_requested = false;
    bool stopping = false;
    bool running = false;

    std::atomic<bool> has_io_thread{false};
    std::thread::id io_thread_id{};
    std::thread thread;

    uv_loop_t loop{};
    uv_async_t wakeup{};
    uv_prepare_t before_poll{};
    bool wakeup_closing = false;

    // Only touched on the I/O thread.
    std::vector<QueuedCommand> batch;
    unsigned deferred_events = 0;
};

IoLoop &IoLoop::instance() noexcept {
    static IoLoop loop;
    return loop;
}

IoLoop::~IoLoop() {
    shutdown();
    delete impl_;
    impl_ = nullptr;
}

nk_result IoLoop::ensure_started() noexcept {
    if (!impl_)
        impl_ = new Impl();
    std::lock_guard lifecycle(impl_->lifecycle_mutex);
    if (impl_->running)
        return NK_OK;

#if !defined(_WIN32)
    ignore_sigpipe_once();
#endif

    {
        std::lock_guard lock(impl_->start_mutex);
        impl_->start_done = false;
        impl_->start_err = 0;
    }
    {
        std::lock_guard lock(impl_->queue_mutex);
        impl_->stopping = false;
        impl_->wake_requested = false;
        impl_->queue.clear();
    }
    impl_->wakeup_closing = false;

    impl_->thread = std::thread([this] { thread_main(); });

    {
        std::unique_lock lock(impl_->start_mutex);
        impl_->start_cv.wait(lock, [this] { return impl_->start_done; });
    }

    if (impl_->start_err != 0) {
        if (impl_->thread.joinable())
            impl_->thread.join();
        nk::core::set_error("failed to initialize native libuv I/O loop");
        return NK_ERROR_UNKNOWN;
    }

    impl_->running = true;
    return NK_OK;
}

bool IoLoop::is_io_thread() const noexcept {
    if (!impl_ || !impl_->has_io_thread.load(std::memory_order_acquire))
        return false;
    return std::this_thread::get_id() == impl_->io_thread_id;
}

uv_loop_t *IoLoop::loop() noexcept {
    return impl_ ? &impl_->loop : nullptr;
}

nk_result IoLoop::post(Command command, std::shared_ptr<void> context,
                       std::uint64_t argument) noexcept {
    if (!command)
        return NK_ERROR_INVALID_ARGUMENT;
    if (!impl_)
        return NK_ERROR_NOT_INITIALIZED;
    bool wake = false;
    {
        std::lock_guard lock(impl_->queue_mutex);
        if (!impl_->running || impl_->stopping)
            return NK_ERROR_INVALID_REQUEST;
        impl_->queue.push_back(QueuedCommand{command, std::move(context), argument});
        wake = !impl_->wake_requested;
        impl_->wake_requested = true;
    }
    if (wake)
        uv_async_send(&impl_->wakeup);
    return NK_OK;
}

nk_result IoLoop::post(std::function<void()> task) noexcept {
    if (!task)
        return NK_ERROR_INVALID_ARGUMENT;
    return post(
        [](const std::shared_ptr<void> &context, std::uint64_t) noexcept {
            (*static_cast<std::function<void()> *>(context.get()))();
        },
        std::make_shared<std::function<void()>>(std::move(task)));
}

nk_result IoLoop::run_sync(std::function<void()> task) noexcept {
    if (!task)
        return NK_ERROR_INVALID_ARGUMENT;
    if (is_io_thread()) {
        task();
        return NK_OK;
    }
    std::mutex done_mutex;
    std::condition_variable done_cv;
    bool done = false;

    const auto status = post([&] {
        task();
        // Notified under the lock: both are the waiter's, which returns as soon as it sees `done`.
        std::lock_guard lock(done_mutex);
        done = true;
        done_cv.notify_one();
    });
    if (status != NK_OK)
        return status;

    std::unique_lock lock(done_mutex);
    done_cv.wait(lock, [&done] { return done; });
    return NK_OK;
}

void IoLoop::shutdown() noexcept {
    if (!impl_)
        return;
    std::lock_guard lifecycle(impl_->lifecycle_mutex);
    if (!impl_->running)
        return;

    {
        std::lock_guard lock(impl_->queue_mutex);
        impl_->stopping = true;
    }
    uv_async_send(&impl_->wakeup);

    if (impl_->thread.joinable())
        impl_->thread.join();

    impl_->running = false;
    impl_->has_io_thread.store(false, std::memory_order_release);
}

void IoLoop::on_wakeup(uv_async_t *handle) noexcept {
    auto *self = static_cast<IoLoop *>(handle->data);
    if (self)
        self->drain_queue();
}

void IoLoop::on_prepare(uv_prepare_t *handle) noexcept {
    static_cast<IoLoop *>(handle->data)->wake_application();
}

void IoLoop::note_deferred_event() noexcept {
    if (++impl_->deferred_events >= k_event_wake_batch)
        wake_application();
}

void IoLoop::wake_application() noexcept {
    if (impl_->deferred_events == 0)
        return;
    impl_->deferred_events = 0;
    nk::core::wake_for_events();
}

void IoLoop::drain_queue() noexcept {
    auto &batch = impl_->batch;
    for (int round = 0;; ++round) {
        bool should_stop = false;
        {
            std::lock_guard lock(impl_->queue_mutex);
            batch.swap(impl_->queue);
            should_stop = impl_->stopping;
            if (batch.empty())
                impl_->wake_requested = false;
        }
        if (batch.empty()) {
            if (should_stop && !impl_->wakeup_closing) {
                impl_->wakeup_closing = true;
                uv_close(reinterpret_cast<uv_handle_t *>(&impl_->wakeup), nullptr);
            }
            return;
        }
        for (auto &command : batch) {
            command.run(command.context, command.argument);
            command.context.reset();
        }
        batch.clear();
        if (round + 1 == k_max_drain_rounds) {
            /* A producer that keeps up with the loop must not hold back its sockets and timers. */
            uv_async_send(&impl_->wakeup);
            return;
        }
    }
}

void IoLoop::thread_main() noexcept {
    nk::core::name_current_thread("nk-io-loop");
    impl_->io_thread_id = std::this_thread::get_id();
    impl_->has_io_thread.store(true, std::memory_order_release);

    int err = uv_loop_init(&impl_->loop);
    if (err == 0) {
        impl_->wakeup.data = this;
        err = uv_async_init(&impl_->loop, &impl_->wakeup, on_wakeup);
        if (err == 0) {
            // Prepare callbacks run last before the loop blocks. This one doesn't keep it alive.
            uv_prepare_init(&impl_->loop, &impl_->before_poll);
            impl_->before_poll.data = this;
            uv_prepare_start(&impl_->before_poll, on_prepare);
            uv_unref(reinterpret_cast<uv_handle_t *>(&impl_->before_poll));
        } else {
            uv_loop_close(&impl_->loop);
        }
    }

    {
        std::lock_guard lock(impl_->start_mutex);
        impl_->start_err = err;
        impl_->start_done = true;
    }
    impl_->start_cv.notify_all();

    if (err != 0) {
        impl_->has_io_thread.store(false, std::memory_order_release);
        return;
    }

    uv_run(&impl_->loop, UV_RUN_DEFAULT);

    // Ensure any remaining handles are closed before uv_loop_close.
    uv_walk(
        &impl_->loop,
        [](uv_handle_t *handle, void *) {
            if (!uv_is_closing(handle))
                uv_close(handle, nullptr);
        },
        nullptr);
    uv_run(&impl_->loop, UV_RUN_DEFAULT);
    uv_loop_close(&impl_->loop);
    wake_application();
    impl_->has_io_thread.store(false, std::memory_order_release);
}

void shutdown() noexcept {
    IoLoop::instance().shutdown();
}

} // namespace nk::io
