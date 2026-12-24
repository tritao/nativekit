#!/usr/bin/env python3
"""Run the pacing bench in each mode on the current display and check what became of its frames.

This checks scheduling, not speed, so a virtual X server is enough. The render thread needs longer than the default wait.
"""

import argparse
import os
import subprocess
import tempfile
from pathlib import Path

import analyze

FRAMES, WARMUP = 40, 5


def run(bench, mode, *arguments):
    with tempfile.TemporaryDirectory() as directory:
        trace = Path(directory) / "trace.csv"
        environment = dict(os.environ, NK_GTK_PACING_TRACE=str(trace), NK_GTK_FRAME_PACING=mode)
        subprocess.run([bench, "--width", "320", "--height", "240", "--frames", str(FRAMES), "--warmup", str(WARMUP),
                        "--ui-ms", "1", *arguments], env=environment, check=True, timeout=60)
        events = analyze.load(trace)
        return analyze.summarize(events, WARMUP, FRAMES)


def expect(condition, message, result):
    if not condition:
        raise SystemExit(f"{message}\n{result}")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("bench")
    bench = parser.parse_args().bench
    slow = ("--render-ms", "20")
    result = run(bench, "", *slow)
    expect(result["outcomes"].get("timeout", 0) > FRAMES // 2, "the default wait of 12 ms should time out", result)
    expect(set(result["outcomes"]) <= {"timeout", "skip-rendering", "skip-undrained", "copy-only", "promoted"},
           "the default must not overlap frames", result)
    result = run(bench, "wait=200", *slow)
    # Without a compositor GTK can start its next frame before the UI thread has closed the one just shown.
    unclosed = result["outcomes"].pop("skip-undrained", 0)
    expect(result["outcomes"] == {"promoted": FRAMES} and not result["neverShown"]
           and result["repeatedCopies"] == unclosed,
           "a wait longer than the render thread needs should show every frame at once", result)
    result = run(bench, "close", *slow)
    expect(result["outcomes"].get("timeout", 0) > FRAMES // 2, "closing finished frames keeps the 12 ms wait", result)
    # A resize replaces the frame still being drawn at the old size, so it may drop that one.
    for resizes, arguments in ((0, ("--render-ms", "8")), (0, ("--render-ms", "8", "--on-demand", "1")),
                               (FRAMES // 7 + 1, ("--render-ms", "8", "--resize-every", "7"))):
        result = run(bench, "overlap", *arguments)
        expect(result["outcomes"].get("overlapped", 0) > FRAMES // 2, "frames should overlap", result)
        expect(result["neverShown"] <= resizes, "overlapping must not drop a rendered frame", result)
    # The application turns overlapping on and off for ten frames at a time.
    result = run(bench, "", "--render-ms", "8", "--on-demand", "1", "--overlap-every", "10")
    expect(FRAMES // 4 <= result["outcomes"].get("overlapped", 0) <= FRAMES // 2,
           "only the frames the application asked for should overlap", result)
    # Each time it turns off, the next frame is shown at once and replaces the one still on its way. A frame that missed
    # the default wait can be replaced too.
    replaced = FRAMES // 20 + result["outcomes"].get("timeout", 0)
    expect(result["neverShown"] <= replaced, "switching must drop no other rendered frame", result)
    print("ok")


if __name__ == "__main__":
    main()
