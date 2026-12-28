# ADR 0020: Native I/O loop on libuv, and an HTTP server

## Status

Proposed. Accepted if the spike at the end of this record passes.

## Context

Every native I/O resource in NativeKit owns a thread today:

| Subsystem | Today |
| --- | --- |
| TCP, WebSocket and local-socket transports and listeners | one thread per connection and per listener, blocking `poll`/`select` |
| Secure WebSocket client (platform TLS) | one or two threads per connection (WinHTTP, URLSession, a libcurl or Java TLS pump) |
| Linux HTTP client (libcurl) | one detached thread per request, `curl_easy_perform` |
| File watching | one thread per watch |
| PTY | one monitor thread per PTY, polling every 20 ms |

Completions reach the application through the event queue (ADR 0002). That
model is simple and fits desktop applications with a handful of resources.

Beartooth needs an HTTP server: a game server's asset endpoint, an asset
service with streamed uploads and watched channels, and Studio play-test
endpoints. That means hundreds to thousands of keep-alive connections,
Server-Sent Events watchers, request bodies consumed while they arrive, and
ranged file responses. A thread per connection doesn't serve that, and ADR
0011 leaves server sockets out of the HTTP client.

## Decision

### libuv is NativeKit's private I/O loop on native targets

- NativeKit vendors and pins libuv. It never appears in the public ABI
  (ADR 0001); applications keep handles, request IDs and events.
- One I/O thread runs the loop. Other threads hand it work with
  `uv_async_send`. Completions are posted to the event queue exactly as
  worker threads post them today, so applications see no change in model.
- Web keeps its Fetch and WebSocket host bridges. libuv is native only.
- CPU work stays on the core worker pool and native tasks (ADR 0012, ADR
  0019), not on libuv's thread pool.
- One libuv per process. A host that also links another copy, such as
  HashLink's `uv.hdll`, builds it against NativeKit's copy or disables it.

### `nk_http_server` is built on libuv and llhttp

- llhttp (Node's HTTP/1.1 parser, MIT) parses requests. NativeKit enforces
  its own limits in llhttp's callbacks: request line, header bytes, header
  count, body size, idle and header timeouts, connections per server.
- HTTP/1.1 only, with keep-alive and pipelining. No TLS and no HTTP/2: a
  reverse proxy or CDN in front terminates them.
- Requests that need the application are announced with
  `NK_EVENT_HTTP_SERVER_REQUEST`. Request bodies are bounded pull streams,
  like `nk_http_stream` (ADR 0011), so a slow application applies
  backpressure instead of buffering without limit.
- Responses are given whole, streamed with bounded buffers, or as a file.
  File responses, with `Range`, are served entirely on the I/O thread
  (`uv_fs_sendfile`), so file bytes never pass through the application's
  heap or thread.
- Server-Sent Events are a streamed response with keep-alive comments.
- A WebSocket upgrade can be handed to `nk_transport` once transports run on
  the same loop, so one port serves HTTP and WebSocket.
- The capability is advertised as `NK_CAP_HTTP_SERVER` only where the native
  loop exists; Web never advertises it.

### Migration of existing subsystems

Each step is independent and lands only when it is measured to be no worse:

1. `nk_http_server`: new code, nothing migrates.
2. TCP, WebSocket and local-socket transports move onto the loop, ending the
   thread per connection. llhttp parses the WebSocket handshake on both sides.
3. The secure WebSocket client keeps the platform's TLS. On Linux and
   Android, where NativeKit frames over a TLS byte stream, the stream's pump
   can move onto the loop; WinHTTP and URLSession keep their own threads.
4. PTY I/O uses `uv_poll` on the PTY's descriptor, ending the 20 ms poll.
5. The Linux libcurl client may move to the loop through the `multi_socket`
   API. Android, Apple and Windows keep their platform HTTP stacks (ADR 0011).

File watching keeps its own backends: libuv's watcher is not recursive on
Linux. UI events, GPU submission and the core worker pool are unaffected.

## Rejected alternatives

- **An own reactor** over epoll, kqueue and IOCP or WSAPoll. It re-implements
  the hardest parts of libuv (Windows completion ports, timers, wake-ups,
  DNS, ranged `sendfile` on three platforms) and keeps them NativeKit's to
  maintain on every platform.
- **libwebsockets as the HTTP server.** It owns its event loop and
  connection lifecycle behind a large multi-role callback API; bridging that
  into the event queue adds a second runtime model. Its TLS and HTTP/2 are
  the reverse proxy's job here.
- **Exposing libuv handles or loops publicly.** It would break ADR 0001 and
  tie applications to one I/O library.

## Spike

On Linux, Windows and macOS, a prototype `nk_http_server`:

- serves 1,000 keep-alive clients and 1,000 Server-Sent Events watchers from
  one I/O thread;
- consumes uploads as streams and hashes them as they arrive;
- serves `Range` requests for large files with `uv_fs_sendfile`;
- rejects oversized and malformed requests at each limit without affecting
  other connections;
- links into a Haxeon application next to HashLink with a single libuv and no
  duplicate symbols.

Record throughput, latency percentiles, memory per connection and the cost of
the hop between the I/O thread and the event queue. If any criterion fails,
record why and revisit this decision before migrating existing subsystems.

### Phase 1 Spike Results (Linux x86_64)

Vendored `libuv` (`v1.51.0`, MIT) and `llhttp` (`release/v9.5.0`, MIT) as
private hidden-visibility object targets (`nk_libuv`, `nk_llhttp`) behind
`nk_io_loop` and `nk_http_server` (`include/nativekit_http_server.h`,
`NK_CAP_HTTP_SERVER`). Verified with `tests/unit/http_server_contract.cpp`,
`tests/unit/http_server_spike_bench.cpp`, and Haxeon `packages/http` tests on
Linux x86_64 (Release and ASan+UBSan+LSan):

| Metric | Linux x86_64 (Release) | Notes |
| --- | --- | --- |
| I/O thread → `nk_event_queue` hop (10k samples) | p50 `0.86 µs`, p95 `0.96 µs`, p99 `1.24 µs` | `push_event` + `nk_wait_events_timeout` + `nk_poll_event` |
| 1,000 keep-alive clients + 1,000 SSE watchers (1 I/O thread) | `165,061.8 req/s` (50,000 reqs), `1,000/1,000` SSE broadcasts delivered | Forked epoll client driver; single `nk-io-loop` thread |
| Keep-alive latency under 2,000 live connections | p50 `576.5 µs`, p95 `596.5 µs`, p99 `633.0 µs`, p99.9 `671.7 µs` | Sub-millisecond p99.9 with 1,000 concurrent SSE watchers |
| Server-only memory per connection (`active_conns=2000`) | `2.40 KiB / conn` (`41,280 → 46,080 KiB` VmRSS) | Measured in server process while 2,000 sockets stay open |
| 64 MiB streamed upload hashing (`body_buffer_bytes=64 KiB`) | `1,128.8 MiB/s`, peak buffered `64.0 KiB` | Credit-based `uv_read_stop` / `uv_read_start` backpressure |
| 64 MiB file `Range` + full (`uv_fs_sendfile`) | `810.0 MiB/s` (32 MiB `206`), `1,162.6 MiB/s` (64 MiB `200`), RSS delta `0 KiB` | File bytes never enter app heap or app thread |
| Malformed & limit rejections (400 / 408 / 413 / 414 / 431 / `max_connections`) | `8/8` rejected, `0` impact on concurrent live keep-alive client | Enforced in `llhttp` callbacks and per-connection timers |
| ASan + UBSan + LSan (`http_server_contract` + `http_server_spike_bench`) | Pass, `0` memory errors, `0` leaks | Full 2,000-connection spike + 64 MiB upload/sendfile clean |
| Single-`libuv` Haxeon link + HXI audit | `0` `uv_*` in `hl`/`haxeon`/`libhl*.a`; `0` leaked `uv_*`/`llhttp_*` in `libnativekit.so`; `0` external `libuv.so` in `ldd`; static `libnativekit.a` + `libhl-aot.a` links cleanly; 6-target HXI audit PASS | `packages/http` (`2/2`) & `packages/platform` (`6/6`) pass |

Windows and macOS spike runs remain before migrating existing subsystems.

### The hop between the two threads

A request crosses to the application thread and its answer crosses back, so
the hop's cost is the server's. These rules keep it small:

- **One wake for a batch.** The loop queues events without waking the
  application, then wakes it once: when 32 events wait, or before the loop
  blocks. A push skips the wake while an earlier one is unanswered, that is,
  until the application has found its queue empty or is about to block. This
  holds for every producer of events, not only for HTTP. Web keeps a wake for
  each event: its host schedules ticks from them.
- **Commands are plain records**: a function, a reference and a word, in two
  buffers the loop swaps. Only the first command after the loop has caught up
  calls `uv_async_send`.
- **Responses are formatted once**, on the application thread, in a buffer the
  connection reuses. The I/O thread hands it to `uv_try_write`; a write request
  is allocated only for what the socket did not take.
- **Request events are built in place.** The buffer the loop fills is the one
  `nk_poll_event` returns.
- **A connection's timer moves only when it would fire too late.** Requests
  move a deadline; a timer that fires early starts again for the rest.

Handles are 32 bits: 20 of slot, 12 of generation. The registry reuses a freed
slot at once, and a slot whose 4,095 generations are used up only when 65,536
such slots wait. Its table is therefore bounded, insertion takes the same time
after any number of requests, and a stale handle can only match a new one of
the same type after at least 268 million later handles.

### Several cores: a process for each, on one port

A server that sets `NK_HTTP_SERVER_REUSE_PORT` shares its port with every other
server of the same user that sets it. A program runs one process for each core,
and the kernel spreads new connections over them.

- libuv's `UV_TCP_REUSEPORT` does it on Linux, Android, FreeBSD and DragonFly
  BSD. Where libuv refuses the flag because the kernel wouldn't spread
  connections (macOS, Windows), the server binds without it: the first process
  serves alone, and another gets `NK_HTTP_SERVER_ERROR_ADDRESS_IN_USE`.
- It is a flag and not the default, because a shared port loses that error: a
  second copy started by mistake would take part of the connections.
- A connection stays with the process that accepted it. One that arrived but
  was not yet accepted is reset when its process ends.
- `max_connections` and the counters are each process's own.

**Several loops in one process were designed and not built.** The plan was
`io_loops` threads, each with its own `uv_loop_t`, listener and connections,
behind one event queue and one application thread. Haxeon's
`benchmarks/http-server`, with a driver of 12 threads that was never the limit,
shows that this is the wrong end: given four cores instead of one, one process
answered no more requests (the C server 80,000 a second instead of 94,000 on
the same efficiency cores) and used little over one core. Its two threads
hand work to each other and mostly take turns. More loops would feed the same
application thread, which does 35 to 40% of a request's work in a Haxeon server,
so they could not pass about 2.5 to 3 times one core. Four processes gave about
four times. Revisit this for a program that needs many connections in one
address space.

## Consequences

- libuv and llhttp become vendored native dependencies, both MIT.
- The HTTP server is the first libuv user; the other subsystems migrate only
  after the spike, at which point libuv is required on native targets.
- Web behavior and the public event model do not change.
