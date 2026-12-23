#include "linux/gtk_pacing_trace.hpp"

#include <gtk/gtk.h>

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <mutex>

namespace nk::gtk::pacing {

int64_t now_ns() noexcept {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

#if NK_TRACE_ENABLED
namespace {

std::FILE *open_file() noexcept {
    const char *path = std::getenv("NK_GTK_PACING_TRACE");
    if (!path || !*path)
        return nullptr;
    std::FILE *file = std::fopen(path, "w");
    if (!file) {
        std::perror("NK_GTK_PACING_TRACE");
        return nullptr;
    }
    /* Large enough that a measured window rarely writes to the file system. */
    std::setvbuf(file, nullptr, _IOFBF, 1 << 20);
    std::fprintf(file, "time_ns,event,gtk_frame,frame,a,b\n");
    std::atexit([] { std::fflush(nullptr); });
    return file;
}

std::FILE *file() noexcept {
    static std::FILE *const opened = open_file();
    return opened;
}

std::mutex file_mutex;

void on_phase(GdkFrameClock *clock, gpointer name) {
    record(static_cast<const char *>(name), gdk_frame_clock_get_frame_counter(clock), 0);
}

/* GDK completes a frame's timings when the compositor's message arrives, some frames later. */
void on_before_paint(GdkFrameClock *clock, gpointer) {
    const int64_t current = gdk_frame_clock_get_frame_counter(clock);
    record("before-paint", current, 0, gdk_frame_clock_get_frame_time(clock) * 1000);
    static GQuark reported_quark = g_quark_from_static_string("nk-pacing-reported");
    auto *reported = static_cast<int64_t *>(g_object_get_qdata(G_OBJECT(clock), reported_quark));
    if (!reported) {
        reported = g_new(int64_t, 1);
        *reported = current - 1;
        g_object_set_qdata_full(G_OBJECT(clock), reported_quark, reported, g_free);
    }
    if (*reported + 1 < gdk_frame_clock_get_history_start(clock))
        *reported = gdk_frame_clock_get_history_start(clock) - 1;
    while (*reported + 1 < current) {
        GdkFrameTimings *timings = gdk_frame_clock_get_timings(clock, *reported + 1);
        /* A frame that drew nothing never completes; do not let it hold back later frames. */
        if (timings && !gdk_frame_timings_get_complete(timings) && *reported + 8 > current)
            break;
        ++*reported;
        if (timings && gdk_frame_timings_get_complete(timings))
            record_at(gdk_frame_timings_get_presentation_time(timings) * 1000, "presented",
                      *reported, 0, gdk_frame_timings_get_refresh_interval(timings) * 1000,
                      gdk_frame_timings_get_presentation_time(timings) != 0);
    }
}

} // namespace

bool active() noexcept {
    return file() != nullptr;
}

void record_at(int64_t at_ns, const char *event, int64_t gtk_frame, uint64_t frame, int64_t a,
               int64_t b) noexcept {
    if (!active())
        return;
    const std::lock_guard<std::mutex> lock(file_mutex);
    std::fprintf(file(), "%lld,%s,%lld,%llu,%lld,%lld\n", static_cast<long long>(at_ns), event,
                 static_cast<long long>(gtk_frame), static_cast<unsigned long long>(frame),
                 static_cast<long long>(a), static_cast<long long>(b));
}

void watch_clock(GdkFrameClock *clock) noexcept {
    static GQuark watched = g_quark_from_static_string("nk-pacing-watched");
    if (!active() || !clock || g_object_get_qdata(G_OBJECT(clock), watched))
        return;
    g_object_set_qdata(G_OBJECT(clock), watched, clock);
    g_signal_connect(clock, "before-paint", G_CALLBACK(on_before_paint), nullptr);
    g_signal_connect_after(clock, "paint", G_CALLBACK(on_phase),
                           const_cast<char *>("paint-end"));
    g_signal_connect_after(clock, "after-paint", G_CALLBACK(on_phase),
                           const_cast<char *>("after-paint"));
}
#else
void record_at(int64_t, const char *, int64_t, uint64_t, int64_t, int64_t) noexcept {}
void watch_clock(GdkFrameClock *) noexcept {}
#endif

void record(const char *event, int64_t gtk_frame, uint64_t frame, int64_t a, int64_t b) noexcept {
    if (active())
        record_at(now_ns(), event, gtk_frame, frame, a, b);
}

} // namespace nk::gtk::pacing
