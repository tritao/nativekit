#pragma once

#include "core/handle_registry.hpp"
#include "io/io_support.hpp"

#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

namespace nk::io_net {

/** What TCP connections and pipes have in common: tcp.cpp and pipe.cpp are the C functions over it.
 */
enum class StreamKind : std::uint8_t { tcp, pipe };

struct StreamConfig {
    StreamKind kind = StreamKind::tcp;
    bool no_delay = true;
    std::uint32_t keepalive_seconds = 0;
    std::uint64_t read_high_water = k_default_high_water_bytes;
    std::uint64_t write_high_water = k_default_high_water_bytes;
};

struct Socket;
struct ConnectName;

/**
 * One connection. The application's thread and the I/O thread share what `mutex` guards; the rest
 * is the I/O thread's. The libuv handle and its requests live in a Socket, which keeps its stream
 * alive until libuv has let go of them.
 */
struct Stream final : nk::core::Resource {
    explicit Stream(const StreamConfig &stream_config) : config(stream_config) {}

    const StreamConfig config;
    /** Set before the I/O thread can report anything about the stream. */
    nk_handle handle = NK_INVALID_HANDLE;

    std::mutex mutex;
    std::vector<char> received;
    std::size_t received_offset = 0;
    /** The application saw an empty buffer: the next bytes, or the end, are announced. */
    bool announce_data = true;
    /** Reading stopped at the high-water mark. */
    bool read_paused = false;
    bool peer_ended = false;
    bool connected = false;
    bool ended = false;
    nk_result result = NK_OK;
    std::vector<char> outgoing;
    /** `outgoing` and what the I/O thread has taken of it and not sent. */
    std::uint64_t pending_bytes = 0;
    bool flush_posted = false;
    bool announce_drain = false;
    bool shutdown_requested = false;
    nk_io_address local{};
    nk_io_address remote{};

    // The I/O thread's.
    Socket *socket = nullptr;
    ConnectName *resolving = nullptr;
    uv_timer_t *deadline = nullptr;
    bool released = false;
    bool shutdown_done = false;
    std::vector<sockaddr_storage> candidates;
    std::size_t next_candidate = 0;
    int connect_error = 0;
};

struct ListenConfig {
    StreamConfig stream;
    /** TCP. */
    sockaddr_storage address{};
    bool reuse_port = false;
    bool ipv6_only = false;
    /** Pipe. */
    std::string path;
    bool all_users = false;
    int backlog = static_cast<int>(k_default_backlog);
    std::size_t max_pending = k_default_max_pending;
};

struct ListenSocket;

struct Listener final : nk::core::Resource {
    explicit Listener(ListenConfig listen_config) : config(std::move(listen_config)) {}

    const ListenConfig config;
    nk_handle handle = NK_INVALID_HANDLE;
    /** Set before nk_*_listen() returns. */
    nk_io_address local{};

    std::mutex mutex;
    std::deque<std::shared_ptr<Stream>> ready;
    bool announce_accept = true;

    // The I/O thread's.
    ListenSocket *socket = nullptr;
    /** Connections libuv holds until there is room for them in `ready`. */
    unsigned held = 0;
};

nk_result listen(const ListenConfig &config, nk_handle &out_handle) noexcept;
nk_result listener_address(nk_handle handle, StreamKind kind, nk_io_address *out_address) noexcept;
nk_result accept(nk_handle handle, StreamKind kind, nk_handle *out_stream) noexcept;
nk_result close_listener(nk_handle handle, StreamKind kind) noexcept;

nk_result connect_tcp(const StreamConfig &config, const char *host, std::uint16_t port,
                      std::uint32_t timeout_ms, nk_handle &out_handle) noexcept;
nk_result connect_pipe(const StreamConfig &config, const char *path,
                       nk_handle &out_handle) noexcept;
nk_result read(nk_handle handle, StreamKind kind, std::uint8_t *buffer, std::uint64_t size,
               std::uint64_t *out_read) noexcept;
nk_result write(nk_handle handle, StreamKind kind, const void *data, std::uint64_t size) noexcept;
nk_result shutdown_stream(nk_handle handle, StreamKind kind) noexcept;
nk_result stream_info(nk_handle handle, StreamKind kind, nk_io_stream_info *out_info) noexcept;
nk_result set_no_delay(nk_handle handle, bool enabled) noexcept;
nk_result set_keepalive(nk_handle handle, std::uint32_t seconds) noexcept;
nk_result close_stream(nk_handle handle, StreamKind kind) noexcept;

} // namespace nk::io_net
