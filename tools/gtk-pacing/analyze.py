#!/usr/bin/env python3
"""Join a NativeKit GTK pacing trace into GTK frames and application frames (README.md defines the terms)."""

import argparse
import collections
import csv
import json
import statistics
from bisect import bisect_right
from pathlib import Path

Event = collections.namedtuple("Event", "at name gtk frame a b")


def load(*paths):
    events = []
    for path in paths:
        if path and Path(path).exists():
            with open(path) as source:
                for row in csv.reader(source):
                    if len(row) == 6 and row[0] != "time_ns":
                        events.append(Event(int(row[0]), row[1], *map(int, row[2:])))
    events.sort(key=lambda event: event.at)
    return events


def distribution(values):
    values = sorted(values)
    if not values:
        return None
    return {"count": len(values), "mean": round(statistics.mean(values), 3),
            "median": round(statistics.median(values), 3),
            "p95": round(values[int((len(values) - 1) * .95)], 3), "max": round(values[-1], 3)}


def build(events):
    """Returns the GTK frames that ran a surface render signal, and the application frames, both in order."""
    gtk, app = {}, {}
    order, presented, drawn = [], {}, []
    current = None  # The GTK frame whose render signal is open.
    waiting_bind = None  # The GTK frame whose callback has not reached the render thread yet.
    unfinished = None
    for event in events:
        if event.name == "before-paint":
            gtk.setdefault(event.gtk, {"gtk": event.gtk})["beforePaint"] = event.at
        elif event.name == "render-begin":
            current = gtk.setdefault(event.gtk, {"gtk": event.gtk})
            current.update(renderBegin=event.at, scheduled=bool(event.a), sizeMismatch=bool(event.b), outcome="copy-only")
            order.append(current)
        elif event.name == "skip-open":
            submitted = unfinished is not None and ("submit" in app[unfinished] or "firstCopy" in app[unfinished])
            current["outcome"] = "skip-undrained" if submitted else "skip-rendering"
        elif event.name == "callback-begin":
            current.update(outcome="no-frame", callbackBegin=event.at)
            waiting_bind = current
        elif event.name == "callback-end":
            current["callbackEnd"] = event.at
            if event.a:
                current["outcome"] = "overlapped"  # Unless a wait follows.
        elif event.name == "previous-shown":
            current["previousShown"] = event.at
        elif event.name == "wait-end":
            current.update(waitEnd=event.at, outcome="promoted" if event.a else "timeout")
        elif event.name == "copy" and current is not None:
            current.update(copied=event.frame, exactSize=bool(event.b))
            if event.frame in app:
                app[event.frame].setdefault("firstCopy", current["gtk"])
        elif event.name == "render-end":
            current["renderEnd"] = event.at
            current = None
        elif event.name == "paint-end" and event.gtk in gtk:
            gtk[event.gtk]["paintEnd"] = event.at
        elif event.name == "presented" and event.b:
            presented[event.gtk] = event.at
        elif event.name == "drawn":
            drawn.append(event.at)
        elif event.name == "bind" and event.frame in app:
            pass  # A frame's later steps bind its target again.
        elif event.name == "bind":
            app[event.frame] = {"frame": event.frame, "bind": event.at}
            unfinished = event.frame
            if waiting_bind is not None:
                app[event.frame].update(callbackGtk=waiting_bind["gtk"], callbackBegin=waiting_bind["callbackBegin"])
                waiting_bind["frame"] = event.frame
                waiting_bind = None
        elif event.name in ("submit", "finish") and event.frame in app:
            app[event.frame][event.name] = event.at
            if event.name == "finish" and unfinished == event.frame:
                unfinished = None
    # GPU timestamps carry the GPU's time, so they can sort before the event that queued them.
    for event in events:
        if event.name in ("gpu-begin", "gpu-end") and event.frame in app:
            app[event.frame].setdefault({"gpu-begin": "gpuBegin", "gpu-end": "gpuEnd"}[event.name], event.at)
    copy_ends = collections.defaultdict(list)
    for event in events:
        if event.name == "gpu-copy-end":
            copy_ends[event.frame].append(event.at)
    previous = None
    for frame in order:
        if frame["gtk"] in presented:
            frame["presented"] = presented[frame["gtk"]]
        if "paintEnd" in frame:
            index = bisect_right(drawn, frame["paintEnd"])
            if index < len(drawn):
                frame["ack"] = drawn[index]
        # The n-th copy of an image ends with its n-th copy timestamp.
        if frame.get("copied") and copy_ends[frame["copied"]]:
            frame["gpuCopyEnd"] = copy_ends[frame["copied"]].pop(0)
        frame["repeats"] = "copied" in frame and frame["copied"] == previous
        previous = frame.get("copied", previous)
    return order, list(app.values())


def summarize(events, warmup=22, count=120):
    gtk, app = build(events)
    app = [frame for frame in app if "callbackBegin" in frame]
    window = app[warmup:warmup + count]
    if len(window) < count:
        raise SystemExit(f"trace has {len(app)} application frames; {warmup} + {count} needed")
    # The GTK frames from the first measured callback up to the callback after the last one.
    first = window[0]["callbackGtk"]
    last = app[warmup + count]["callbackGtk"] - 1 if len(app) > warmup + count else window[-1]["callbackGtk"]
    frames = [frame for frame in gtk if first <= frame["gtk"] <= last]
    by_gtk = {frame["gtk"]: frame for frame in gtk}
    ms = lambda a, b: (b - a) / 1e6

    def each(rows, first, second):
        return distribution([ms(row[first], row[second]) for row in rows if first in row and second in row])

    for frame in window:
        shown = by_gtk.get(frame.get("firstCopy"), {})
        if "presented" in shown:
            frame["shown"] = shown["presented"]
        if frame.get("firstCopy") is not None:
            frame["gtkDelay"] = frame["firstCopy"] - frame["callbackGtk"]
    shown = [frame["shown"] for frame in window if "shown" in frame]
    commits = [frame["presented"] for frame in frames if "presented" in frame]
    refresh = next((event.a / 1e6 for event in events if event.name == "presented" and event.a), None)
    waits = [frame for frame in frames if "waitEnd" in frame]
    timeouts = [frame for frame in waits if frame["outcome"] == "timeout"]
    late = [row for row in window if by_gtk.get(row["callbackGtk"], {}).get("outcome") == "timeout"]
    steps = lambda times: dict(sorted(collections.Counter(
        round(ms(a, b) / refresh) for a, b in zip(times, times[1:])).items())) if refresh else None
    # What an earlier start could change at most: render-thread work moved from its start to the callback's start.
    starts = [(by_gtk[row["callbackGtk"]], row) for row in window
              if "submit" in row and "callbackEnd" in by_gtk.get(row["callbackGtk"], {})]
    missed = lambda shift: sum(ms(gtk_frame["callbackEnd"], row["submit"]) - (ms(row["callbackBegin"], row["bind"])
                               if shift else 0) > 12 for gtk_frame, row in starts)
    span = ms(window[0]["callbackBegin"], window[-1]["callbackBegin"])
    share = lambda rows, first, second: round(sum(ms(row[first], row[second]) for row in rows
                                                  if first in row and second in row) / span, 3)
    return {
        "submittedOver12MsAfterCallback": {"measured": missed(False), "boundWithEarliestStart": missed(True)},
        "timeShare": {"uiCallback": share(frames, "callbackBegin", "callbackEnd"),
                      "uiBlocked": round(share(frames, "callbackEnd", "waitEnd")
                                         + share(frames, "renderBegin", "previousShown"), 3),
                      "renderThread": share(window, "bind", "submit")},
        "applicationFrames": len(window),
        "gtkFrames": len(frames),
        "outcomes": dict(collections.Counter(frame["outcome"] for frame in frames)),
        "repeatedCopies": sum(frame["repeats"] for frame in frames),
        "neverShown": sum("firstCopy" not in frame for frame in window),
        "staleSizeCopies": sum("copied" in frame and not frame["exactSize"] for frame in frames),
        "timeouts": {
            "count": len(timeouts), "shownInLaterGtkFrame": sum("firstCopy" in row for row in late),
            "neverShown": sum("firstCopy" not in row for row in late),
            "submitAfterTimeoutMs": distribution([ms(by_gtk[row["callbackGtk"]]["waitEnd"], row["submit"])
                                                  for row in late if "submit" in row])},
        "refreshMs": refresh,
        "callbackIntervalMs": distribution([ms(a["callbackBegin"], b["callbackBegin"]) for a, b in zip(window, window[1:])]),
        "newImagePresentedIntervalMs": distribution([ms(a, b) for a, b in zip(shown, shown[1:])]),
        "newImagePresentedRefreshes": steps(shown),
        "commitPresentedIntervalMs": distribution([ms(a, b) for a, b in zip(commits, commits[1:])]),
        "commitPresentedRefreshes": steps(commits),
        "presentedFraction": round(len(shown) / len(window), 3),
        "latencyMs": distribution([ms(row["callbackBegin"], row["shown"]) for row in window if "shown" in row]),
        "gtkFramesUntilShown": dict(sorted(collections.Counter(
            row["gtkDelay"] for row in window if "gtkDelay" in row).items())),
        "cpu": {
            "beforePaintToCallbackMs": each(frames, "beforePaint", "callbackBegin"),
            "callbackMs": each(frames, "callbackBegin", "callbackEnd"),
            "waitMs": each(frames, "callbackEnd", "waitEnd"),
            "previousFrameWaitMs": each(frames, "renderBegin", "previousShown"),
            "renderSignalEndToPaintEndMs": each(frames, "renderEnd", "paintEnd"),
            "callbackBeginToRenderStartMs": each(window, "callbackBegin", "bind"),
            "renderStartToSubmitMs": each(window, "bind", "submit"),
            "submitToFinishMs": each(window, "submit", "finish")},
        "gpu": {
            "imageMs": each(window, "gpuBegin", "gpuEnd"),
            "submitToImageDoneMs": each(window, "submit", "gpuEnd"),
            "paintEndToCopyDoneMs": each(frames, "paintEnd", "gpuCopyEnd")},
        "compositor": {
            "paintEndToAckMs": each(frames, "paintEnd", "ack"),
            # Muffin acknowledges a fully covered window from a timer of six refreshes: 80 to 100 ms after paint end.
            "throttledShare": round(sum(4 * refresh < ms(frame["paintEnd"], frame["ack"]) < 7 * refresh for frame in frames
                                        if "ack" in frame and "paintEnd" in frame) / len(frames), 3) if refresh else None,
            "copyDoneToAckMs": each(frames, "gpuCopyEnd", "ack"),
            "ackToPresentedMs": each(frames, "ack", "presented"),
            "paintEndToPresentedMs": each(frames, "paintEnd", "presented")},
    }


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("trace")
    parser.add_argument("--messages", help="CSV written by the frame_messages preload")
    parser.add_argument("--warmup", type=int, default=22)
    parser.add_argument("--frames", type=int, default=120)
    options = parser.parse_args()
    print(json.dumps(summarize(load(options.trace, options.messages), options.warmup, options.frames), indent=1))


if __name__ == "__main__":
    main()
