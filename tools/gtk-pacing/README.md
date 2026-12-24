# GTK frame pacing diagnostics

These tools show where a frame waits between the application's frame callback and the screen when GTK draws on
NativeKit's render thread (ADR 0017). They change nothing unless an environment variable asks for it.

| File | Purpose |
| --- | --- |
| `src/linux/gtk_pacing_trace.*` | The trace, written when `NK_GTK_PACING_TRACE` names a file. |
| `frame_messages.c` | Preload that records the compositor's frame messages in `NK_FRAME_MESSAGES`. |
| `pacing_bench.cpp` | A window whose UI, render-thread and GPU costs are chosen on the command line. |
| `compare.py` | Tabulates `runs.jsonl`, with paired differences from the default. |
| `gpu_clients.py` | Runs a command and reports each process's share of the GPU's render engine and what covered the window. |
| `window_cover.py` | Computes how much of the window other windows cover, for `gpu_clients.py`. |
| `analyze.py` | Joins the traces into GTK frames and application frames and prints JSON. |
| `check_modes.py` | Checks each mode's frame accounting on a virtual display. |
| `run.py` | Runs loads and pacing modes interleaved and appends one JSON line per run. |

```sh
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release -DNK_BUILD_TESTS=ON
cmake --build build --target nativekit_gtk_pacing_bench nativekit_gtk_frame_messages
python3 tools/gtk-pacing/test_analyze.py
python3 tools/gtk-pacing/run.py --build build --output build/pacing
```

To trace an application, start it with `NK_GTK_PACING_TRACE`, `NK_FRAME_MESSAGES` and the preload set, then run
`analyze.py TRACE --messages MESSAGES`.

## Trace

Each line is `time_ns,event,gtk_frame,frame,a,b`. Times are `CLOCK_MONOTONIC`, which GDK's frame timings also use.
`gtk_frame` is the frame-clock counter; `frame` is the NativeKit frame token. Lines are not sorted: GPU times arrive
later than the events around them.

| Event | Meaning (`a`, `b`) |
| --- | --- |
| `before-paint`, `paint-end`, `after-paint` | GTK's frame-clock phases (`a` of the first: GDK's frame time). |
| `render-begin`, `render-end` | The area's render signal (frame was scheduled; the shown image has another size). |
| `callback-begin`, `callback-end` | The application's frame callback (submissions so far; a frame is open). |
| `skip-open` | No callback: the render thread still owns the previous frame. |
| `wait-end` | `wait_and_show_submitted` returned (1: the new image arrived, 0: timeout). |
| `previous-shown` | `overlap` only: the wait for the previous frame ended (whether it arrived). |
| `bind`, `submit` | The render thread started the frame, and fenced and flushed it (image; submission number, image). |
| `finish` | The UI thread closed the frame (1: its image arrived too late for its own GTK frame). |
| `copy` | The UI thread queued the copy of `frame`'s image into the area (image; same size as the area). |
| `gpu-begin`, `gpu-end`, `gpu-copy-end` | When the GPU reached that point (`a`: clock-matching uncertainty, ns). |
| `presented` | GDK's presentation time of a GTK frame, from the compositor (refresh interval; 1 when known). |
| `drawn`, `timings` | Compositor messages, from the preload. `drawn` releases GTK's next frame. |

`gpu-begin` can include time the GPU spent on other programs, because it marks when the GPU reached the frame.

## Definitions

- **Outcome** of a GTK frame: `promoted` (its own new image arrived in time), `timeout`, `skip-rendering` (the previous
  frame had not been submitted), `skip-undrained` (it had, but the UI thread had not closed it), `overlapped`,
  `no-frame` (the application's callback returned without opening one), or `copy-only` (no callback was due).
- **Repeated copy**: a GTK frame that committed the image the previous one had committed.
- **Never shown**: an application frame whose image no GTK frame copied.
- **New-image interval**: between presentation times of the GTK frames that first contained each application frame.
  **Commit interval** counts every GTK frame, so repeats make it look better.
- **Latency**: from the start of the callback to that presentation time. Input waits before the callback are not in it.
- **`boundWithEarliestStart`**: submissions that would still miss the 12 ms wait if the render thread could start when the
  callback does. It is a bound: it moves all of the frame's render work, including the UI's own drawing.
- **Throttled share**: GTK frames acknowledged four to seven refreshes after paint end. Muffin's source has
  such a timer for fully covered windows, but the cause here is not confirmed (see the findings). `compare.py` leaves out runs above 5% and lists them; `--throttled 1` keeps them.
- Medians and p95 are of separate distributions and do not add up.

## Experiments

`NK_GTK_FRAME_PACING` selects one for a process. Unset, the wait stays 12 ms. None is meant for production.

- `wait=MS` changes the limit of the wait.
- `close` closes a finished frame before asking whether one is open, as the other desktop backends do, so an image that
  was already submitted cannot cost the next callback.
- `overlap` overlaps the frames of every surface, as an application does for one with `nk_surface_set_frame_overlap()`:
  it commits the previous frame while the render thread draws the new one. It applies while GTK frames follow
  each other; the first frame after a pause and frames of a new size keep the default wait. A resize drops the frame
  that was being drawn at the old size, since the frame of the new size replaces it in the same GTK frame.

`close` and `overlap` can end a frame inside GTK's render signal, before the application polls its
`NK_EVENT_SURFACE_FRAME_COMPLETE`. A host that waits for that event before drawing again, as Haxeon's `AppLoop` does,
then declines the callback, and the GTK frame shows nothing new (`no-frame`). The bench does not wait for the event.

Results on one Intel X11 host: [findings-2026-12-23.md](findings-2026-12-23.md).

`check_modes.py BENCH` checks what becomes of the frames in each mode. It checks no timing, so it runs under `xvfb-run`.
