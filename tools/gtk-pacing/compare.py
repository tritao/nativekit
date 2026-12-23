#!/usr/bin/env python3
"""Tabulate runs.jsonl from run.py: each mode's median over repeats, its range, and its difference from `default` within
the same repeat (the pairing run.py's interleaving is for)."""

import argparse
import collections
import json
import statistics
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import analyze  # noqa: E402

COLUMNS = {
    "new image ms": lambda r: r["newImagePresentedIntervalMs"]["mean"],
    "latency med": lambda r: r["latencyMs"]["median"],
    "latency p95": lambda r: r["latencyMs"]["p95"],
    "UI blocked": lambda r: r["timeShare"]["uiBlocked"] * 100,
    "timeouts": lambda r: r["outcomes"].get("timeout", 0),
    "skipped": lambda r: r["outcomes"].get("skip-rendering", 0) + r["outcomes"].get("skip-undrained", 0),
    "repeats": lambda r: r["repeatedCopies"],
    "never shown": lambda r: r["neverShown"],
    "wrong size": lambda r: r["staleSizeCopies"],
}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("runs")
    parser.add_argument("--throttled", type=float, default=.05, metavar="SHARE",
                        help="leave out runs in which more GTK frames than this were acknowledged as a covered window's are")
    options = parser.parse_args()
    with open(options.runs) as source:
        rows = [json.loads(line) for line in source]
    kept = []
    for row in rows:
        if "throttledShare" not in row["result"]["compositor"]:
            directory = Path(row["directory"])
            row["result"] = analyze.summarize(analyze.load(directory / "trace.csv", directory / "messages.csv"))
        if (row["result"]["compositor"]["throttledShare"] or 0) <= options.throttled:
            kept.append(row)
    left_out = [f"{row['load']}/{row['mode']}/{row['repeat']}" for row in rows if row not in kept]
    print(f"{len(rows)} runs, {len(left_out)} left out as throttled: {', '.join(left_out) or 'none'}\n")
    rows = kept
    values = collections.defaultdict(dict)
    for row in rows:
        values[row["load"], row["mode"]][row["repeat"]] = {name: get(row["result"]) for name, get in COLUMNS.items()}
    print("| load | mode | runs | " + " | ".join(COLUMNS) + " |")
    print("| --- | --- | ---: |" + " ---: |" * len(COLUMNS))
    for (load, mode), runs in values.items():
        cells = []
        for name in COLUMNS:
            series = [run[name] for run in runs.values()]
            cell = f"{statistics.median(series):.1f} ({min(series):.1f}–{max(series):.1f})"
            base = values.get((load, "default"), {})
            paired = [run[name] - base[repeat][name] for repeat, run in runs.items() if repeat in base]
            if mode != "default" and paired:
                cell += f", {statistics.median(paired):+.1f}"
            cells.append(cell)
        print(f"| {load} | {mode} | {len(runs)} | " + " | ".join(cells) + " |")


if __name__ == "__main__":
    main()
