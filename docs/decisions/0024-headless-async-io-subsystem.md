# ADR 0024: Headless async I/O: nativekit_io with TCP, UDP, local pipes and DNS

## Status

Accepted. Follows ADR 0020, whose I/O loop this builds on. (First numbered 0021,
which ADR 0021 "Shader toolchain" has.)

## Context

ADR 0020 gave NativeKit one private libuv loop and an HTTP server on it. Two
things were missing:

- **Sockets for applications.** `nk_transport` carries messages with a thread
  for each connection. Programs that speak their own protocols, such as
  database clients, game servers and local tools, need byte streams,
  datagrams, local pipes and name resolution on the shared loop.
- **NativeKit without a desktop.** On Linux `libnativekit.so` links GTK 3 and
  what GTK needs. A server or a command line tool in a container has none of
  that, and should not start slower or be larger because of it.

## Decision

### Three layers

| Layer | Contents | May depend on |
| --- | --- | --- |
| core | event queue with batched wake-ups (ADR 0002, ADR 0020), handle registry, error state, clock, executors, worker pool, tasks, tracing, file resources | the C++ runtime and the system's threads |
| I/O | the one private `nk_io_loop` (libuv, llhttp), `nk_tcp`, `nk_udp`, `nk_pipe`, `nk_dns`, `nk_http_server` with WebSockets, and the HTTP client | core, the system's sockets, and its HTTP client (WinHTTP, Foundation; libcurl opened at run time) |
| GUI shell | windows, input, dialogs, web views, accessibility and the rest of the platform backends | core, I/O, and the desktop's libraries |

Dependencies point down only. Core and I/O never call the shell directly: what
they ask of a platform is in `nk::backend` and `nk::core` hooks, which
`src/core/headless.cpp` answers for programs without windows.

### Two libraries, of which a process loads one

- `nativekit` (`NativeKit::nativekit`) has all three layers. It keeps every
  symbol and behavior it had, and gains the functions of `nativekit_io.h`. A
  GUI application such as Materia has one event queue and one loop: socket
  events arrive in the `nk_wait_events()` that also delivers its input.
- `nativekit_io` (`NativeKit::nativekit_io`) has core and I/O, under the same
  names and with the same ABI. It links no GTK, GDK, GLib, X11, Wayland, Cocoa
  or WebKit. It is built by default on desktop systems when NativeKit is the
  top-level project (`NK_BUILD_HEADLESS`). `NK_BUILD_CORE=OFF` builds it alone,
  without looking for the desktop's libraries.

They are alternatives built from the same sources, **not** a library and its
base. Loading both gives a process two event queues and two loops that know
nothing of each other. A program chooses when it links or packages.

`nativekit_io` is limited to `nk_*` by a version script on Linux and by hidden
visibility elsewhere. libuv and llhttp stay private in both (ADR 0001). On
Linux it is linked with `-z defs`, so a shared source that starts to need the
shell fails in NativeKit's build and not in a program.

### One model for streams, datagrams and names

- **Nothing blocks.** Functions may be called from any thread and hand work to
  the loop. Binding a listener or a UDP socket waits for the loop, so that a
  bad address or a taken port is the function's result.
- **Data is pulled; events only say that there is some.** `NK_EVENT_IO_ACCEPT`,
  `NK_EVENT_IO_DATA` and `NK_EVENT_IO_WRITE_DRAIN` are readiness. One is sent
  when the application has seen `NK_IO_ERROR_WOULD_BLOCK`, and no other before
  it sees that again, so a fast peer cannot flood the event queue.
- **Both directions are bounded.** At `read_high_water_bytes` the loop stops
  reading the socket and the kernel slows the peer down; reading goes on at
  half of it. At `write_high_water_bytes` a write is refused whole, and
  `NK_EVENT_IO_WRITE_DRAIN` follows at half of it.
- **Writes are tried at once.** The loop hands what was written to
  `uv_try_write`; only what the socket does not take becomes a write request.
- **A handle lives until it is closed**, also after `NK_EVENT_IO_CLOSED`. That
  event, `NK_EVENT_IO_CONNECTED` and `NK_EVENT_DNS_COMPLETE` are terminal in
  the queue's sense: a full queue does not lose them.
- TCP and pipes share one implementation (`io_stream.cpp`). TCP adds
  `TCP_NODELAY` (on by default), keep-alive, a connect timeout that includes
  resolving the name, and `SO_REUSEPORT` for listeners in several processes.
- `nk_dns` is the system's resolver on libuv's thread pool. A resolver call
  cannot be interrupted: canceling completes the request at once and drops the
  answer, and `nk_shutdown()` waits for the call.

### Capability

`NK_CAP_ASYNC_IO` (bit 48) says that `nativekit_io.h` works. It is reported on
every native platform and not on Web, where a page has no sockets and each
function returns `NK_ERROR_UNSUPPORTED`. `nativekit_io` reports it together
with `NK_CAP_HTTP_SERVER`, `NK_CAP_DYNAMIC_LIBRARY`, `NK_CAP_RESOURCE_IO` and
what its HTTP client can do.

### The boundary with Haxeon

- The compiler, its bootstrap and HashLink (`hl`, `libhl-aot.a`) do not depend
  on NativeKit or libuv, and must not.
- Packages do. `packages/net` and `packages/http` need the I/O layer and work
  with either library; `packages/ui` needs `nativekit`. A headless program
  selects `nativekit_io`.

## Migration of existing subsystems

Each step is separate and lands when it is measured to be no worse:

1. `nk_transport` and its listeners move onto the stream engine, which ends
   their thread per connection, and into `nativekit_io`.
2. `nk_pty` reads through the loop instead of polling every 20 ms.
3. `nk_file_watch` keeps its backends (ADR 0020) and reports through the loop.
4. `nk_tls`: TLS over `nk_tcp`. The library that provides it is undecided.

Until then `nativekit_io` lacks `nk_transport`, `nk_pty` and `nk_file_watch`.

## Rejected alternatives

- **`nativekit` linked to `nativekit_io`** as its base, so that each symbol
  exists once. It is the better end state, and nothing in the ABI prevents it.
  But the shell uses internal C++ interfaces of core throughout; they would
  have to be exported between libraries on five platforms, and every existing
  package of `libnativekit` would gain a second file. The cost today is that
  each library contains core and I/O; a build of both compiles most of those
  sources once (`cmake/NativeKitIoObjects.cmake`).
- **Loading GTK at run time.** It hides the dependency from `ldd` but keeps
  the desktop code in every server.
- **A separate project for I/O.** Two event queues are what this avoids.
- **Pushing received bytes in events.** The queue would hold data without a
  bound that belongs to a connection.

## Verification

`tests/unit/io_net_contract.cpp` uses public functions only and runs against
both libraries, as `http_server_contract.cpp` does: echo and backpressure for
TCP and pipes, half-close, refused and timed out connections, `SO_REUSEPORT`,
UDP bounds and addresses, names and their cancellation, and `nk_shutdown()`
with everything open. `tests/headless_link.cmake` fails when a program linked
to `nativekit_io`, or the library, loads a desktop library, or when it exports
a libuv or llhttp symbol.

The contract test is not built on Windows and Android yet. Windows named pipes
have no half-closed state, which `nativekit_io.h` documents.
