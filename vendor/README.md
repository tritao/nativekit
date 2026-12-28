# NativeKit third-party sources

NativeKit uses Git submodules for source dependencies that must build across its
desktop and mobile toolchains. Initialize them after cloning with:

```sh
git submodule update --init
```

Each submodule revision is pinned by its gitlink in the NativeKit tree; this
document deliberately does not duplicate those hashes. NativeKit's direct
dependencies do not require recursive fetching. Haxeon and UIKit are sibling
Materia projects rather than NativeKit vendor dependencies.

| Path | Purpose |
|---|---|
| `sokol` | Shared graphics implementation source |
| `SDL_GameControllerDB` | Generated controller mapping database source |
| `dlmalloc` | WebAssembly host allocator implementation |
| `libuv` | Private native I/O event loop (ADR 0020 and `0021-headless-async-io-subsystem.md`, MIT) |
| `llhttp` | Private HTTP/1.1 parser for `nk_http_server` (ADR 0020, MIT) |

Module-specific third-party submodules live under their owning module's `vendor/` directory:

- `modules/audio/vendor/`: `miniaudio`, `daisysp`, `signalsmith-basics`, `signalsmith-dsp`, `tinysoundfont`
- `modules/canvas/vendor/`: `budouxc`, `harfbuzz`, `libunibreak`, `nanovg`, `sheenbidi`, `skribidi`

`webview2` is not a submodule: it carries the WebView2 SDK header and loader
DLLs from Microsoft's NuGet package, unmodified, with their license and notice
(see its README).

Each submodule retains its upstream license. Build glue in the parent project
must keep third-party targets private and must not expose their types through a
NativeKit ABI.
