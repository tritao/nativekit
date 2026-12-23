#!/usr/bin/env python3
"""Run the pacing bench over loads and pacing modes, interleaved, and write one JSON line per run.

Modes alternate within a repeat and reverse in the next one (ABC, CBA, ...), so a slow change in other programs' load
reaches every mode. Compare modes within a load only: other programs share the GPU.
"""

import argparse
import json
import os
import subprocess
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
import analyze  # noqa: E402

LOADS = {
    # name: UI callback ms, render-thread ms, fragment loops
    "light": ["--ui-ms", "2", "--render-ms", "2"],
    "editor": ["--ui-ms", "6", "--render-ms", "7", "--gpu-loops", "600"],
    "over-wait": ["--ui-ms", "6", "--render-ms", "15", "--gpu-loops", "600"],
    "spikes": ["--ui-ms", "6", "--render-ms", "7", "--gpu-loops", "600", "--spike-ms", "10", "--spike-every", "5"],
    "resize": ["--ui-ms", "6", "--render-ms", "7", "--gpu-loops", "600", "--resize-every", "5"],
}


def run(build, output, load, mode, repeat, frames, warmup):
    directory = output / f"{load}-{mode.replace('=', '')}-{repeat}"
    directory.mkdir(parents=True, exist_ok=True)
    environment = dict(os.environ, NK_GTK_PACING_TRACE=str(directory / "trace.csv"),
                       NK_FRAME_MESSAGES=str(directory / "messages.csv"))
    environment.pop("NK_GTK_FRAME_PACING", None)
    if mode != "default":
        environment["NK_GTK_FRAME_PACING"] = mode
    command = [sys.executable, str(HERE / "gpu_clients.py"), "--output", str(directory / "gpu.json"),
               "env", f"LD_PRELOAD={build / 'tests/libnativekit_gtk_frame_messages.so'}",
               str(build / "tests/nativekit_gtk_pacing_bench"), "--frames", str(frames), "--warmup", str(warmup),
               *LOADS[load]]
    with open(directory / "out", "w") as log:
        status = subprocess.run(command, env=environment, stdout=log, stderr=subprocess.STDOUT, timeout=90).returncode
    if status:
        raise SystemExit(f"{directory}: bench exited {status}; see its out file")
    reported = [json.loads(line) for line in (directory / "out").read_text().splitlines() if line.startswith("{")]
    events = analyze.load(directory / "trace.csv", directory / "messages.csv")
    return {"load": load, "mode": mode, "repeat": repeat, "directory": str(directory), "bench": reported,
            "gpuClients": json.loads((directory / "gpu.json").read_text()),
            "result": analyze.summarize(events, warmup, frames)}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--build", type=Path, required=True)
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--loads", default="light,editor,over-wait,spikes")
    parser.add_argument("--modes", default="default,close,wait=40,overlap")
    parser.add_argument("--repeats", type=int, default=3)
    parser.add_argument("--first-repeat", type=int, default=0, help="number of the first repeat, to add to a series")
    parser.add_argument("--frames", type=int, default=120)
    parser.add_argument("--warmup", type=int, default=22)
    options = parser.parse_args()
    options.output.mkdir(parents=True, exist_ok=True)
    modes = options.modes.split(",")
    with open(options.output / "runs.jsonl", "a") as results:
        for repeat in range(options.first_repeat, options.first_repeat + options.repeats):
            for load in options.loads.split(","):
                for mode in modes if repeat % 2 == 0 else modes[::-1]:
                    row = run(options.build.resolve(), options.output.resolve(), load, mode, repeat, options.frames,
                              options.warmup)
                    results.write(json.dumps(row) + "\n")
                    results.flush()
                    result = row["result"]
                    interval, latency = result["newImagePresentedIntervalMs"], result["latencyMs"]
                    print(f"{load:10} {mode:9} {repeat} new image {interval['mean']:6.1f}/{interval['median']:5.1f}/"
                          f"{interval['p95']:6.1f} latency {latency['median']:6.1f}/{latency['p95']:6.1f} "
                          f"never shown {result['neverShown']:3} repeats {result['repeatedCopies']:3} "
                          f"load {row['gpuClients']['loadBefore'][0]:.0f} others' GPU "
                          f"{sum(v for k, v in row['gpuClients']['renderEngineBusyFraction'].items() if not k.startswith('nativekit')):.2f}",
                          flush=True)


if __name__ == "__main__":
    main()
