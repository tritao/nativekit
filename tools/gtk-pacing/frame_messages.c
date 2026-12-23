/*
 * Preload: writes the compositor's frame messages to NK_FRAME_MESSAGES as CSV, in the columns of
 * the NativeKit pacing trace. GDK's own filter consumes _NET_WM_FRAME_DRAWN, so the messages are
 * read where Xlib hands them out. `drawn` is the acknowledgement that lets GTK start its next
 * frame; it is not a presentation time.
 */
#define _GNU_SOURCE
#include <X11/Xlib.h>
#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

static FILE *out;

static long long now_ns(void) {
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return now.tv_sec * 1000000000LL + now.tv_nsec;
}

static long long wide(const long *words) {
    return (long long)(((unsigned long long)(unsigned)words[1] << 32) | (unsigned)words[0]);
}

int XNextEvent(Display *display, XEvent *event) {
    static int (*real)(Display *, XEvent *);
    static Atom drawn, timings;
    if (!real)
        real = (int (*)(Display *, XEvent *))dlsym(RTLD_NEXT, "XNextEvent");
    const int result = real(display, event);
    if (event->type != ClientMessage)
        return result;
    if (!drawn) {
        drawn = XInternAtom(display, "_NET_WM_FRAME_DRAWN", False);
        timings = XInternAtom(display, "_NET_WM_FRAME_TIMINGS", False);
    }
    const Atom kind = event->xclient.message_type;
    if (kind != drawn && kind != timings)
        return result;
    if (!out) {
        const char *path = getenv("NK_FRAME_MESSAGES");
        out = path ? fopen(path, "w") : NULL;
        if (!out)
            return result;
        setvbuf(out, NULL, _IOFBF, 1 << 18);
        fputs("time_ns,event,gtk_frame,frame,a,b\n", out);
    }
    const long *words = event->xclient.data.l;
    if (kind == drawn)
        /* a: when the compositor says it drew the frame, microseconds. */
        fprintf(out, "%lld,drawn,-1,%lld,%lld,0\n", now_ns(), wide(words), wide(words + 2));
    else
        /* a: presentation offset from the drawn time, b: refresh interval, microseconds. */
        fprintf(out, "%lld,timings,-1,%lld,%ld,%ld\n", now_ns(), wide(words), words[2], words[3]);
    return result;
}

__attribute__((destructor)) static void finish(void) {
    if (out)
        fclose(out);
}
