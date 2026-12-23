#!/usr/bin/env python3
"""Checks analyze.py on traces whose frames are known."""

import sys
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import analyze  # noqa: E402

MS = 1_000_000


class Trace:
    def __init__(self):
        self.events = []
        self.sequence = 0

    def add(self, at, name, gtk=-1, frame=0, a=0, b=0):
        self.events.append(analyze.Event(int(at * MS), name, gtk, frame, a, b))

    def frame(self, at, gtk, frame, submit, copied, promoted=1, presented=None):
        """A GTK frame at `at` whose callback draws `frame`, submitted `submit` ms later."""
        self.add(at, "before-paint", gtk)
        self.add(at + .1, "render-begin", gtk, 0, 1)
        self.add(at + .2, "callback-begin", gtk)
        self.add(at + 2, "bind", -1, frame)
        self.add(at + 2, "callback-end", gtk, 0, 1)
        self.add(at + submit, "submit", -1, frame)
        self.add(at + submit + .1, "finish", -1, frame)
        done = min(submit, 14) + .2
        self.add(at + done, "wait-end", gtk, 0, promoted)
        self.add(at + done + .1, "copy", -1, copied, 0, 1)
        self.add(at + done + .2, "render-end", gtk)
        self.add(at + done + .3, "paint-end", gtk)
        self.add(at + done + 5, "drawn")
        self.add((presented if presented is not None else at + 30), "presented", gtk, 0, 16_667_000, 1)

    def sorted(self):
        return sorted(self.events, key=lambda event: event.at)


class AnalyzeTests(unittest.TestCase):
    def test_every_frame_shown_in_its_own_gtk_frame(self):
        trace = Trace()
        for index in range(6):
            trace.frame(index * 33.334, index + 1, 100 + index, 6, 100 + index)
        result = analyze.summarize(trace.sorted(), warmup=1, count=4)
        self.assertEqual(result["outcomes"], {"promoted": 4})
        self.assertEqual(result["neverShown"], 0)
        self.assertEqual(result["repeatedCopies"], 0)
        self.assertEqual(result["newImagePresentedRefreshes"], {2: 3})
        self.assertAlmostEqual(result["latencyMs"]["median"], 29.8, places=2)
        self.assertAlmostEqual(result["compositor"]["paintEndToAckMs"]["median"], 4.7, places=2)

    def test_a_timed_out_frame_replaced_by_the_next_is_never_shown(self):
        trace = Trace()
        trace.frame(0, 1, 100, 6, 100)
        trace.frame(33.334, 2, 101, 20, 100, promoted=0)  # Commits image 100 again.
        trace.frame(66.668, 3, 102, 6, 102)
        trace.frame(100.002, 4, 103, 6, 103)
        result = analyze.summarize(trace.sorted(), warmup=0, count=4)
        self.assertEqual(result["outcomes"], {"promoted": 3, "timeout": 1})
        self.assertEqual(result["neverShown"], 1)
        self.assertEqual(result["repeatedCopies"], 1)
        self.assertEqual(result["timeouts"]["neverShown"], 1)
        # The compositor presented four commits, but only three images.
        self.assertEqual(result["commitPresentedRefreshes"], {2: 3})
        self.assertEqual(result["newImagePresentedRefreshes"], {2: 1, 4: 1})

    def test_a_skipped_callback_separates_rendering_from_an_undrained_completion(self):
        for submitted, expected in ((False, "skip-rendering"), (True, "skip-undrained")):
            trace = Trace()
            trace.add(0, "render-begin", 1, 0, 1)
            trace.add(1, "callback-begin", 1)
            trace.add(2, "bind", -1, 100)
            trace.add(3, "render-end", 1)
            if submitted:
                trace.add(4, "submit", -1, 100)
            trace.add(5, "render-begin", 2, 0, 1)
            trace.add(6, "skip-open", 2)
            trace.add(7, "render-end", 2)
            gtk, _ = analyze.build(trace.sorted())
            self.assertEqual(gtk[1]["outcome"], expected)


if __name__ == "__main__":
    unittest.main()
