#include "nativekit_time.h"

#include "core/boundary.hpp"
#include "core/error.hpp"
#include "core/executor.hpp"
#include "core/frame_backend.hpp"
#include "core/trace.hpp"
#include "core/runtime.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <timeapi.h>
#endif

namespace {
using Clock = std::chrono::steady_clock;
#if defined(NK_BACKEND_WINDOWS)
/* The Windows wait wakes for window messages (MsgWaitForMultipleObjectsEx, QS_ALLINPUT) and for
 * every wake_events() and pushed event (its wake event), so an idle loop with no active gamepads
 * sleeps until its deadline (or a second, to look again) instead of waking 100 times a second.
 * When a gamepad is connected or rumble is active, keep the 10 ms cadence so XInput polling and
 * rumble stop deadlines are not delayed by up to a second. */
constexpr auto idle_pump_interval = std::chrono::milliseconds(1000);
constexpr auto fast_pump_interval = std::chrono::milliseconds(10);
std::chrono::milliseconds current_pump_interval() noexcept {
    return nk::backend::needs_fast_pump() ? fast_pump_interval : idle_pump_interval;
}
#elif defined(NK_HEADLESS)
/* No platform queue to pump: every event and every nk_wake_events() wakes the wait itself. */
std::chrono::milliseconds current_pump_interval() noexcept {
    return std::chrono::milliseconds(1000);
}
#else
std::chrono::milliseconds current_pump_interval() noexcept {
    return std::chrono::milliseconds(10);
}
#endif
/* Below this a wait holds 1 ms timer resolution (see FineTimerScope); a longer one is not short
 * enough for a tick's lateness to matter, and holding it raises every thread's wakeups system-wide.
 */
constexpr auto fine_timer_below = std::chrono::milliseconds(50);

/* At the default timer resolution (15.6 ms) a short timed wait on Windows wakes up to a whole tick
 * late, so an input or frame deadline a few milliseconds away is missed by ~16 ms. Hold 1 ms
 * resolution only while waiting, as HashLink's Sys.sleep does. */
struct FineTimerScope {
#if defined(_WIN32)
    explicit FineTimerScope(bool fine) : fine_(fine) {
        if (fine_)
            timeBeginPeriod(1);
    }
    ~FineTimerScope() {
        if (fine_)
            timeEndPeriod(1);
    }
    bool fine_;
#else
    explicit FineTimerScope(bool) {}
#endif
};

nk_result wait_until(const Clock::time_point *deadline) {
    if (const auto result = nk::core::require_ui_thread(); result != NK_OK)
        return result;
    const auto sequence = nk::core::wake_sequence();
    for (;;) {
        nk::backend::pump_events();
        nk::core::rearm_event_wake();
        /* A task queued after the caller last polled already spent its wake before `sequence` was
         * read. Waiting would strand it until the timeout: a render completion that lands there
         * holds the next frame for a full wait. */
        if (nk::core::events_pending() || nk::core::frame_completions_pending() ||
            nk::core::app_tasks_pending() || nk::core::wake_sequence() != sequence)
            return NK_OK;
        auto duration = current_pump_interval();
        if (deadline) {
            const auto now = Clock::now();
            if (now >= *deadline)
                return NK_OK;
            duration = std::min(
                duration, std::chrono::duration_cast<std::chrono::milliseconds>(*deadline - now));
            if (duration.count() == 0)
                duration = std::chrono::milliseconds(1);
        }
        const FineTimerScope fine_timer(duration < fine_timer_below);
        nk::core::trace_flush();
        bool woken;
        {
            NK_TRACE_ZONE("nk.wait");
#if defined(NK_BACKEND_GTK) || defined(NK_BACKEND_WINDOWS)
            woken = nk::backend::wait_events(sequence, duration);
#else
            woken = nk::core::wait_for_wake(sequence, duration);
#endif
        }
        if (woken)
            return NK_OK;
    }
}
} // namespace

extern "C" {
uint64_t NK_CALL nk_time_now_ns(void) {
    return static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now().time_since_epoch())
            .count());
}

double NK_CALL nk_time_seconds(void) {
    return std::chrono::duration<double>(Clock::now().time_since_epoch()).count();
}

nk_result NK_CALL nk_wait_events(void) {
    return nk::core::result_boundary("unexpected error while waiting for events",
                                     [] { return wait_until(nullptr); });
}

nk_result NK_CALL nk_wait_events_timeout(double timeout_seconds) {
    return nk::core::result_boundary(
        "unexpected error while waiting for events", [&]() -> nk_result {
            nk::core::clear_error();
            if (!std::isfinite(timeout_seconds) || timeout_seconds < 0.0) {
                nk::core::set_error("invalid event wait timeout");
                return NK_ERROR_INVALID_ARGUMENT;
            }
            const auto deadline =
                Clock::now() + std::chrono::duration_cast<Clock::duration>(
                                   std::chrono::duration<double>(timeout_seconds));
            return wait_until(&deadline);
        });
}

void NK_CALL nk_wake_events(void) {
    nk::core::wake_events();
}
}
