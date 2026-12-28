#include "io/io_loop.hpp"

#include "core/error.hpp"
#include "core/thread_name.hpp"

#include <atomic>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <thread>
#include <utility>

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

} // namespace

struct IoLoop::Impl {
    std::mutex lifecycle_mutex;
    std::mutex start_mutex;
    std::condition_variable start_cv;
    bool start_done = false;
    int start_err = 0;

    std::mutex queue_mutex;
    std::deque<std::function<void()>> queue;
    bool stopping = false;
    bool running = false;

    std::atomic<bool> has_io_thread{false};
    std::thread::id io_thread_id{};
    std::thread thread;

    uv_loop_t loop{};
    uv_async_t wakeup{};
    bool wakeup_closing = false;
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

nk_result IoLoop::post(std::function<void()> task) noexcept {
    if (!task)
        return NK_ERROR_INVALID_ARGUMENT;
    if (!impl_)
        return NK_ERROR_NOT_INITIALIZED;
    {
        std::lock_guard lock(impl_->queue_mutex);
        if (!impl_->running || impl_->stopping)
            return NK_ERROR_INVALID_REQUEST;
        impl_->queue.push_back(std::move(task));
    }
    uv_async_send(&impl_->wakeup);
    return NK_OK;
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
        {
            std::lock_guard lock(done_mutex);
            done = true;
        }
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

void IoLoop::drain_queue() noexcept {
    for (;;) {
        std::deque<std::function<void()>> batch;
        bool should_stop = false;
        {
            std::lock_guard lock(impl_->queue_mutex);
            batch.swap(impl_->queue);
            should_stop = impl_->stopping;
        }
        for (auto &fn : batch) {
            if (fn)
                fn();
        }
        if (batch.empty()) {
            if (should_stop && !impl_->wakeup_closing) {
                impl_->wakeup_closing = true;
                uv_close(reinterpret_cast<uv_handle_t *>(&impl_->wakeup), nullptr);
            }
            break;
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
        if (err != 0)
            uv_loop_close(&impl_->loop);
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
    impl_->has_io_thread.store(false, std::memory_order_release);
}

void shutdown() noexcept {
    IoLoop::instance().shutdown();
}

} // namespace nk::io
