#!/usr/bin/env python3
"""Report how long each process kept the GPU's render engine busy while a command ran, and what covered its window.

Reads the kernel's per-client DRM counters in /proc/PID/fdinfo, so it needs no privileges but sees only processes this
user may inspect. Prints JSON to --output; the command keeps the terminal.
"""

import argparse
import collections
import json
import os
import re
import subprocess
import sys
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import window_cover  # noqa: E402


def sample():
    clients = {}
    for process in Path("/proc").iterdir():
        if not process.name.isdigit():
            continue
        try:
            for link in (process / "fd").iterdir():
                if not os.readlink(link).startswith("/dev/dri/"):
                    continue
                info = dict(line.split(":", 1) for line in (process / "fdinfo" / link.name).read_text().splitlines()
                            if ":" in line)
                info = {key: value.strip() for key, value in info.items()}
                if "drm-client-id" not in info:
                    continue
                key = (process.name, info["drm-client-id"])
                busy = info.get("drm-engine-render")
                cycles, total = info.get("drm-cycles-rcs"), info.get("drm-total-cycles-rcs")
                clients[key] = {
                    "name": (process / "comm").read_text().strip(),
                    "busyNs": int(re.match(r"\d+", busy)[0]) if busy else None,
                    "cycles": int(cycles) if cycles else None, "total": int(total) if total else None}
        except (OSError, ValueError):
            continue
    return clients


def frequency():
    values = {}
    for path in Path("/sys/class/drm").glob("card*/gt/gt*/rps_act_freq_mhz"):
        values[path.parent.name] = int(path.read_text())
    for path in Path("/sys/class/drm").glob("card*/device/tile*/gt*/freq0/act_freq"):
        values[path.parent.parent.name] = int(path.read_text())
    return values


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--output", required=True)
    parser.add_argument("command", nargs=argparse.REMAINDER)
    options = parser.parse_args()
    before, started, load = sample(), time.monotonic(), os.getloadavg()
    child = subprocess.Popen(options.command)
    latest, frequencies, covers = dict(before), collections.defaultdict(list), []
    samples = 0
    while child.poll() is None:
        time.sleep(0.5)
        samples += 1
        cover = window_cover.covered(child.pid) if samples % 2 == 0 else None
        if cover:
            covers.append({"atNs": time.monotonic_ns(), "covered": cover[0], "active": cover[1]})
        latest.update(sample())  # Keeps the last reading of clients that exit.
        for name, value in frequency().items():
            frequencies[name].append(value)
    elapsed = time.monotonic() - started
    busy = collections.defaultdict(float)
    for key, client in latest.items():
        first = before.get(key, {"busyNs": 0, "cycles": 0, "total": None})
        label = f"{client['name']}:{key[0]}"
        if client["busyNs"] is not None:
            busy[label] += (client["busyNs"] - (first["busyNs"] or 0)) / 1e9 / elapsed
        elif client["cycles"] is not None and first["total"] and client["total"] > first["total"]:
            busy[label] += (client["cycles"] - first["cycles"]) / (client["total"] - first["total"])
    report = {"seconds": round(elapsed, 2), "loadBefore": load, "loadAfter": os.getloadavg(),
              "renderEngineBusyFraction": {name: round(value, 4) for name, value
                                           in sorted(busy.items(), key=lambda item: -item[1]) if value > 0.0005},
              "window": covers,
              "gpuFrequencyMHz": {name: {"min": min(v), "median": sorted(v)[len(v) // 2], "max": max(v)}
                                  for name, v in frequencies.items()}}
    Path(options.output).write_text(json.dumps(report, indent=1) + "\n")
    sys.exit(child.returncode)


if __name__ == "__main__":
    main()
