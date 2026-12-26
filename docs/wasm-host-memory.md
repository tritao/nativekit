# WebAssembly host memory

NativeKit supports two Emscripten host memory models depending on how the guest
Wasm runtime manages its own objects:

## Host-managed memory (`wasm-gc`, recommended)

When the guest uses WebAssembly GC (`wasm-gc`), guest objects live in the
browser engine's GC heap rather than in linear memory. Do **not** link
`NativeKit::wasm_host_allocator`: let Emscripten use its own native allocator
with dynamic memory growth (`-sALLOW_MEMORY_GROWTH=1`) and a modest initial heap
(for example `-sINITIAL_MEMORY=16777216`).

Only explicit byte regions cross linear memory between the `wasm-gc` guest and
the Emscripten host:

- **FFI scratch buffers:** temporary C-ABI marshalling buffers (strings, byte
  slices, fixed aggregates, `@out`/`@inout` slots) allocated explicitly from the
  host allocator (`malloc`/`free`).
- **Explicit native arenas and buffers:** `NativeArena` blocks (`malloc`/`free`)
  and host-owned shared regions such as the UI layout scene store
  (`nkui_layout_session_scene`), read/written directly through `env.memory`.
- **AudioWorklet shared memory:** when `NK_AUDIO_WEB_WORKLETS=ON`, Emscripten
  uses `-pthread` with a `SharedArrayBuffer`-backed `WebAssembly.Memory` and a
  declared `-sMAXIMUM_MEMORY`. Emscripten's native allocator is thread-safe
  under `-pthread`.

Because linear memory can grow dynamically, JavaScript host adapters must read
`memory.buffer` freshly on each access rather than caching `Uint8Array` views
across calls that may allocate.

## Partitioned linear memory (`wasm32` / `NativeKit::wasm_host_allocator`)

`NativeKit::wasm_host_allocator` is the process-wide allocator adapter for an
Emscripten host module that shares a fixed linear memory with a linear-memory
guest runtime such as `wasm32`. It belongs to the platform layer, so modules
such as NativeKit core, UI, and Sokol all use the same host allocator rather
than supplying their own.

Link it once from the final executable that owns the partitioned shared memory:

```cmake
target_link_libraries(my_wasm_host PRIVATE NativeKit::wasm_host_allocator)
```

The target provides `malloc`, `free`, `calloc`, `realloc`, aligned allocation,
and C++ `new`/`delete`, and propagates Emscripten's `-sMALLOC=none` setting. Its
arena starts after any main-thread TLS reservation at `__heap_base` and ends at `NK_WASM_HOST_HEAP_LIMIT`, an exclusive
byte offset configurable at CMake time (128 MiB by default). The host module's
initial linear memory must extend at least to that limit. The adapter checks
this before using the arena and never grows it.

Inside the arena it runs dlmalloc 2.8.6 (`vendor/dlmalloc`) as a single mspace
created over the arena (`create_mspace_with_base`), with no `sbrk` or `mmap`, so
it cannot grow past the limit. Its size-binned free lists keep large blocks
available under allocate-and-free churn, where the earlier single first-fit list
splintered the free space until large allocations failed with most of the arena
free. The adapter also provides `mallinfo` and
`nk_wasm_host_allocator_statistic(index)` for diagnostics: 0 arena, 1 bytes in
use, 2 peak bytes in use, 3 largest free block, 4 free blocks. Index 3 and 4
walk the whole heap, so read them occasionally, not per frame.

The allocator does not define the guest partition or guest runtime policy.
Those remain the responsibility of the application-level memory contract. For
example, a `wasm32` Haxeon Showcase places its managed guest heap at the host
limit and uses a separate Haxeon allocator there. Host and guest objects must be
released by the allocator that created them; the shared `WebAssembly.Memory`
does not make their allocation domains interchangeable.

With shared memory, the adapter guards initialization, mspace operations and
accounting as one transaction. It reserves Emscripten's main-thread TLS before
the first allocation, including allocations that precede the Wasm-worker
startup constructor. The realtime audio path must still avoid allocation;
allocator synchronization does not make allocation suitable for callbacks.

## AudioWorklets and callbacks

For miniaudio AudioWorklets, configure `NK_BUILD_AUDIO=ON` and
`NK_AUDIO_WEB_WORKLETS=ON`. NativeKit propagates pthread compilation and
AudioWorklet/Wasm-worker/Asyncify linking settings. Set `add_compile_options(-pthread)`
before adding any other dependencies: Emscripten requires every linked object
to support shared memory, including third-party font/render libraries. The application supplies a
prestarted pthread pool, the memory contract (with a bounded maximum for shared
memory), activation UI, and COOP/COEP headers. The worker allocator regression
for `NativeKit::wasm_host_allocator` can be run with
`tools/test-wasm-host-allocator-workers.sh`.

Browser hosts that register guest callbacks must export Emscripten's
`addFunction` and `removeFunction` runtime methods. Configure the export list
on the final executable; NativeKit declares its own JavaScript dependencies.
