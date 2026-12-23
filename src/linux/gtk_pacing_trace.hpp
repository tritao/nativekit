#pragma once

/*
 * An opt-in record of how GTK frames, render-thread submissions and presentation line up. Setting
 * NK_GTK_PACING_TRACE to a file path writes one CSV line per event; unset, a trace point is one
 * load. Host code sees none of it. tools/gtk-pacing/README.md defines each event and
 * tools/gtk-pacing/analyze.py joins them into frames.
 */

#include <cstdint>

typedef struct _GdkFrameClock GdkFrameClock;

namespace nk::gtk::pacing {

/** Whether this process records a trace; decided once, from the environment. */
#if NK_TRACE_ENABLED
bool active() noexcept;
#else
constexpr bool active() noexcept {
    return false;
}
#endif

/** Monotonic nanoseconds, the clock of GDK's frame timings and of every line. */
int64_t now_ns() noexcept;

/** Writes `event` with the current time. `gtk_frame` is the frame-clock counter, or -1. */
void record(const char *event, int64_t gtk_frame, uint64_t frame, int64_t a = 0,
            int64_t b = 0) noexcept;
/** Writes `event` stamped `at_ns`. */
void record_at(int64_t at_ns, const char *event, int64_t gtk_frame, uint64_t frame, int64_t a = 0,
               int64_t b = 0) noexcept;

/** Records the clock's paint phases, and each frame's presentation once the compositor reports it.
 * Main thread; repeated calls for one clock do nothing. */
void watch_clock(GdkFrameClock *clock) noexcept;

} // namespace nk::gtk::pacing
