#include "io/io_stream.hpp"

#include "core/runtime.hpp"

#include <algorithm>
#include <cstring>
#include <functional>
#include <string>
#include <utility>

namespace nk::io_net {

struct Socket {
    union {
        uv_handle_t handle;
        uv_stream_t stream;
        uv_tcp_t tcp;
        uv_pipe_t pipe;
    };
    std::shared_ptr<Stream> owner;
    uv_connect_t connect{};
    uv_shutdown_t shutdown{};
    uv_write_t write{};
    /** What libuv is sending, and how much of it was sent at once. */
    std::vector<char> sending;
    std::size_t sent = 0;
    bool write_active = false;
    bool shutdown_started = false;
    bool reading = false;

    Socket() : tcp{} {}
};

struct ListenSocket {
    union {
        uv_handle_t handle;
        uv_stream_t stream;
        uv_tcp_t tcp;
        uv_pipe_t pipe;
    };
    std::shared_ptr<Listener> owner;

    ListenSocket() : tcp{} {}
};

struct ConnectName {
    uv_getaddrinfo_t request{};
    std::shared_ptr<Stream> owner;
};

namespace {

using nk::core::ResourceType;

ResourceType stream_type(StreamKind kind) noexcept {
    return kind == StreamKind::tcp ? ResourceType::tcp : ResourceType::pipe;
}

ResourceType listener_type(StreamKind kind) noexcept {
    return kind == StreamKind::tcp ? ResourceType::tcp_listener : ResourceType::pipe_listener;
}

std::shared_ptr<Stream> find_stream(nk_handle handle, StreamKind kind) noexcept {
    return std::static_pointer_cast<Stream>(nk::core::handles().get(handle, stream_type(kind)));
}

std::shared_ptr<Listener> find_listener(nk_handle handle, StreamKind kind) noexcept {
    return std::static_pointer_cast<Listener>(nk::core::handles().get(handle, listener_type(kind)));
}

nk_result invalid_stream() noexcept {
    return fail(NK_ERROR_INVALID_HANDLE, "not a live connection");
}

nk_result invalid_listener() noexcept {
    return fail(NK_ERROR_INVALID_HANDLE, "not a live listener");
}

int init_socket(Socket &socket, StreamKind kind) noexcept {
    uv_loop_t *loop = nk::io::IoLoop::instance().loop();
    return kind == StreamKind::tcp ? uv_tcp_init(loop, &socket.tcp)
                                   : uv_pipe_init(loop, &socket.pipe, 0);
}

/** A socket for `stream`, or null with the error in `error`. */
Socket *open_socket(const std::shared_ptr<Stream> &stream, int &error) {
    auto *socket = new Socket();
    error = init_socket(*socket, stream->config.kind);
    if (error != 0) {
        delete socket;
        return nullptr;
    }
    socket->handle.data = socket;
    socket->owner = stream;
    stream->socket = socket;
    return socket;
}

void close_socket(Stream &stream) noexcept {
    Socket *socket = std::exchange(stream.socket, nullptr);
    if (!socket)
        return;
    uv_close(&socket->handle,
             [](uv_handle_t *handle) { delete static_cast<Socket *>(handle->data); });
}

void stop_deadline(Stream &stream) noexcept {
    if (uv_timer_t *timer = std::exchange(stream.deadline, nullptr)) {
        uv_close(reinterpret_cast<uv_handle_t *>(timer),
                 [](uv_handle_t *handle) { delete reinterpret_cast<uv_timer_t *>(handle); });
    }
}

void stop_resolving(Stream &stream) noexcept {
    /* Fails for a name that a thread is resolving now: its callback finds the stream over. */
    if (ConnectName *name = std::exchange(stream.resolving, nullptr))
        (void)uv_cancel(reinterpret_cast<uv_req_t *>(&name->request));
}

/** Lets go of everything the stream has in the loop. */
void release_io(Stream &stream) noexcept {
    stop_deadline(stream);
    stop_resolving(stream);
    close_socket(stream);
}

/** Ends the stream and announces it, once. */
void end_stream(Stream &stream, nk_result result) noexcept {
    {
        std::lock_guard lock(stream.mutex);
        if (stream.ended || stream.released)
            return;
        stream.ended = true;
        stream.result = result;
        stream.announce_drain = false;
        stream.pending_bytes = 0;
        std::vector<char>().swap(stream.outgoing);
    }
    release_io(stream);
    post_event(NK_EVENT_IO_CLOSED, stream.handle, result);
}

void end_when_done(Stream &stream) noexcept {
    bool done = false;
    {
        std::lock_guard lock(stream.mutex);
        done = stream.peer_ended && stream.shutdown_done;
    }
    if (done)
        end_stream(stream, NK_OK);
}

// ---------------------------------------------------------------------------
// Reading
// ---------------------------------------------------------------------------

void stop_reading(Socket &socket) noexcept {
    if (std::exchange(socket.reading, false))
        uv_read_stop(&socket.stream);
}

void on_read(uv_stream_t *handle, ssize_t count, const uv_buf_t *buffer) noexcept {
    auto *socket = static_cast<Socket *>(handle->data);
    Stream &stream = *socket->owner;
    if (stream.socket != socket || count == 0) {
        release_read_buffer(buffer);
        return;
    }
    if (count < 0) {
        release_read_buffer(buffer);
        stop_reading(*socket);
        if (count != UV_EOF) {
            end_stream(stream, result_of(static_cast<int>(count)));
            return;
        }
        bool announce = false;
        {
            std::lock_guard lock(stream.mutex);
            stream.peer_ended = true;
            announce = std::exchange(stream.announce_data, false);
        }
        if (announce)
            post_event(NK_EVENT_IO_DATA, stream.handle);
        end_when_done(stream);
        return;
    }
    bool announce = false;
    bool pause = false;
    {
        std::lock_guard lock(stream.mutex);
        auto &received = stream.received;
        if (stream.received_offset > received.size() / 2) {
            received.erase(received.begin(),
                           received.begin() + static_cast<std::ptrdiff_t>(stream.received_offset));
            stream.received_offset = 0;
        }
        received.insert(received.end(), buffer->base, buffer->base + count);
        pause = received.size() - stream.received_offset >= stream.config.read_high_water;
        stream.read_paused = pause;
        announce = std::exchange(stream.announce_data, false);
    }
    release_read_buffer(buffer);
    if (pause)
        stop_reading(*socket);
    if (announce)
        post_event(NK_EVENT_IO_DATA, stream.handle);
}

void start_reading(Stream &stream) noexcept {
    Socket *socket = stream.socket;
    if (!socket || socket->reading)
        return;
    {
        std::lock_guard lock(stream.mutex);
        if (stream.peer_ended)
            return;
    }
    const int error = uv_read_start(&socket->stream, allocate_read_buffer, on_read);
    if (error == 0)
        socket->reading = true;
    else
        end_stream(stream, result_of(error));
}

// ---------------------------------------------------------------------------
// Writing
// ---------------------------------------------------------------------------

void flush(Stream &stream) noexcept;

void release_pending(Stream &stream, std::size_t bytes) noexcept {
    bool announce = false;
    {
        std::lock_guard lock(stream.mutex);
        stream.pending_bytes -= std::min<std::uint64_t>(bytes, stream.pending_bytes);
        if (stream.announce_drain && stream.pending_bytes <= stream.config.write_high_water / 2) {
            stream.announce_drain = false;
            announce = true;
        }
    }
    if (announce)
        post_event(NK_EVENT_IO_WRITE_DRAIN, stream.handle);
}

void finish_sending(Socket &socket) noexcept {
    socket.sent = 0;
    if (socket.sending.capacity() > k_retained_buffer_bytes)
        std::vector<char>().swap(socket.sending);
    else
        socket.sending.clear();
}

void on_written(uv_write_t *request, int status) noexcept {
    auto *socket = static_cast<Socket *>(request->data);
    Stream &stream = *socket->owner;
    socket->write_active = false;
    if (stream.socket != socket)
        return;
    if (status < 0) {
        end_stream(stream, result_of(status));
        return;
    }
    const std::size_t rest = socket->sending.size() - socket->sent;
    finish_sending(*socket);
    release_pending(stream, rest);
    flush(stream);
}

void on_shutdown(uv_shutdown_t *request, int status) noexcept {
    auto *socket = static_cast<Socket *>(request->data);
    Stream &stream = *socket->owner;
    if (stream.socket != socket)
        return;
    /* A peer that is gone already ended both sides. */
    if (status < 0 && status != UV_ENOTCONN) {
        end_stream(stream, result_of(status));
        return;
    }
    {
        std::lock_guard lock(stream.mutex);
        stream.shutdown_done = true;
    }
    end_when_done(stream);
}

/** Sends what was written, as much as the socket takes at once and the rest through the loop. */
void flush(Stream &stream) noexcept {
    for (;;) {
        Socket *socket = stream.socket;
        if (!socket || socket->write_active || socket->shutdown_started)
            return;
        bool end_side = false;
        {
            std::lock_guard lock(stream.mutex);
            if (!stream.connected)
                return;
            stream.flush_posted = false;
            socket->sending.swap(stream.outgoing);
            end_side = socket->sending.empty() && stream.shutdown_requested;
        }
        if (end_side) {
            socket->shutdown_started = true;
            socket->shutdown.data = socket;
            const int error = uv_shutdown(&socket->shutdown, &socket->stream, on_shutdown);
            if (error != 0)
                end_stream(stream, result_of(error));
            return;
        }
        if (socket->sending.empty())
            return;
        auto buffer =
            uv_buf_init(socket->sending.data(), static_cast<unsigned int>(socket->sending.size()));
        const int written = uv_try_write(&socket->stream, &buffer, 1);
        if (written < 0 && written != UV_EAGAIN) {
            end_stream(stream, result_of(written));
            return;
        }
        socket->sent = written < 0 ? 0 : static_cast<std::size_t>(written);
        if (socket->sent == socket->sending.size()) {
            const std::size_t all = socket->sent;
            finish_sending(*socket);
            release_pending(stream, all);
            continue;
        }
        buffer = uv_buf_init(socket->sending.data() + socket->sent,
                             static_cast<unsigned int>(socket->sending.size() - socket->sent));
        socket->write.data = socket;
        const int error = uv_write(&socket->write, &socket->stream, &buffer, 1, on_written);
        if (error != 0) {
            end_stream(stream, result_of(error));
            return;
        }
        socket->write_active = true;
        release_pending(stream, socket->sent);
        return;
    }
}

// ---------------------------------------------------------------------------
// Connecting
// ---------------------------------------------------------------------------

void apply_tcp_options(Stream &stream) noexcept {
    if (stream.config.kind != StreamKind::tcp)
        return;
    /* A connection works without them, so a refusal is not its end. */
    (void)uv_tcp_nodelay(&stream.socket->tcp, stream.config.no_delay ? 1 : 0);
    if (stream.config.keepalive_seconds != 0)
        (void)uv_tcp_keepalive(&stream.socket->tcp, 1, stream.config.keepalive_seconds);
}

/** Records that the stream's socket is connected. */
void set_connected(Stream &stream) noexcept {
    apply_tcp_options(stream);
    nk_io_address local = address_of(nullptr);
    nk_io_address remote = local;
    if (stream.config.kind == StreamKind::tcp) {
        sockaddr_storage address{};
        int length = sizeof(address);
        if (uv_tcp_getsockname(&stream.socket->tcp, reinterpret_cast<sockaddr *>(&address),
                               &length) == 0)
            local = address_of(reinterpret_cast<const sockaddr *>(&address));
        length = sizeof(address);
        if (uv_tcp_getpeername(&stream.socket->tcp, reinterpret_cast<sockaddr *>(&address),
                               &length) == 0)
            remote = address_of(reinterpret_cast<const sockaddr *>(&address));
    }
    std::lock_guard lock(stream.mutex);
    stream.connected = true;
    stream.local = local;
    stream.remote = remote;
}

void try_next_candidate(const std::shared_ptr<Stream> &stream) noexcept;

void on_connected(uv_connect_t *request, int status) noexcept {
    auto *socket = static_cast<Socket *>(request->data);
    const std::shared_ptr<Stream> stream = socket->owner;
    if (stream->socket != socket)
        return;
    if (status < 0) {
        stream->connect_error = status;
        close_socket(*stream);
        try_next_candidate(stream);
        return;
    }
    stop_deadline(*stream);
    std::vector<sockaddr_storage>().swap(stream->candidates);
    set_connected(*stream);
    post_event(NK_EVENT_IO_CONNECTED, stream->handle);
    start_reading(*stream);
    flush(*stream);
}

void try_next_candidate(const std::shared_ptr<Stream> &stream) noexcept {
    while (stream->next_candidate < stream->candidates.size()) {
        const sockaddr_storage &address = stream->candidates[stream->next_candidate++];
        int error = 0;
        Socket *socket = open_socket(stream, error);
        if (socket) {
            socket->connect.data = socket;
            error = uv_tcp_connect(&socket->connect, &socket->tcp,
                                   reinterpret_cast<const sockaddr *>(&address), on_connected);
            if (error == 0)
                return;
            close_socket(*stream);
        }
        stream->connect_error = error;
    }
    end_stream(*stream, result_of(stream->connect_error));
}

void on_name_resolved(uv_getaddrinfo_t *request, int status, addrinfo *addresses) noexcept {
    const std::unique_ptr<ConnectName> name(static_cast<ConnectName *>(request->data));
    const std::shared_ptr<Stream> stream = name->owner;
    if (stream->resolving == name.get()) {
        stream->resolving = nullptr;
        for (const addrinfo *item = addresses; item; item = item->ai_next) {
            if (item->ai_addrlen > sizeof(sockaddr_storage))
                continue;
            sockaddr_storage address{};
            std::memcpy(&address, item->ai_addr, item->ai_addrlen);
            stream->candidates.push_back(address);
        }
        stream->connect_error = status != 0 ? status : UV_EAI_NODATA;
        try_next_candidate(stream);
    }
    uv_freeaddrinfo(addresses);
}

void start_deadline(Stream &stream, std::uint32_t timeout_ms) noexcept {
    auto *timer = new uv_timer_t{};
    if (uv_timer_init(nk::io::IoLoop::instance().loop(), timer) != 0) {
        delete timer;
        return;
    }
    timer->data = &stream;
    stream.deadline = timer;
    /* The timer closes with the stream's I/O, which ends before the stream does. */
    uv_timer_start(
        timer,
        [](uv_timer_t *fired) {
            end_stream(*static_cast<Stream *>(fired->data), NK_IO_ERROR_TIMEOUT);
        },
        timeout_ms, 0);
}

/** Gives a new stream its handle and posts its first command. */
template <typename Start>
nk_result begin_stream(const std::shared_ptr<Stream> &stream, nk_handle &out_handle,
                       Start &&start) noexcept {
    const auto type = stream_type(stream->config.kind);
    const nk_handle handle = nk::core::handles().insert(type, stream);
    if (handle == NK_INVALID_HANDLE)
        return fail(NK_ERROR_OUT_OF_MEMORY, "no handle is free");
    stream->handle = handle;
    const nk_result posted =
        nk::io::IoLoop::instance().post(std::function<void()>(std::forward<Start>(start)));
    if (posted != NK_OK) {
        nk::core::handles().erase(handle, type);
        return fail(posted, "the I/O loop is stopping");
    }
    out_handle = handle;
    return NK_OK;
}

// ---------------------------------------------------------------------------
// Listening
// ---------------------------------------------------------------------------

/** Moves connections from libuv to `ready`, as many as there is room for. */
void take_connections(Listener &listener) noexcept {
    bool announce = false;
    while (listener.socket && listener.held > 0) {
        {
            std::lock_guard lock(listener.mutex);
            if (listener.ready.size() >= listener.config.max_pending)
                break;
        }
        auto stream = std::make_shared<Stream>(listener.config.stream);
        int error = 0;
        Socket *socket = open_socket(stream, error);
        if (!socket)
            break;
        --listener.held;
        if (uv_accept(&listener.socket->stream, &socket->stream) != 0) {
            /* The peer left while it waited. */
            close_socket(*stream);
            continue;
        }
        set_connected(*stream);
        std::lock_guard lock(listener.mutex);
        listener.ready.push_back(std::move(stream));
        announce = std::exchange(listener.announce_accept, false) || announce;
    }
    if (announce)
        post_event(NK_EVENT_IO_ACCEPT, listener.handle);
}

void on_connection(uv_stream_t *handle, int status) noexcept {
    auto *socket = static_cast<ListenSocket *>(handle->data);
    Listener &listener = *socket->owner;
    if (listener.socket != socket || status < 0)
        return;
    ++listener.held;
    take_connections(listener);
}

void close_listen_socket(Listener &listener) noexcept {
    ListenSocket *socket = std::exchange(listener.socket, nullptr);
    if (!socket)
        return;
    uv_close(&socket->handle,
             [](uv_handle_t *handle) { delete static_cast<ListenSocket *>(handle->data); });
}

int bind_tcp(ListenSocket &socket, const ListenConfig &config) noexcept {
    const auto *address = reinterpret_cast<const sockaddr *>(&config.address);
    unsigned flags = 0;
    if (config.ipv6_only && config.address.ss_family == AF_INET6)
        flags |= UV_TCP_IPV6ONLY;
    int error = uv_tcp_bind(&socket.tcp, address,
                            config.reuse_port ? flags | unsigned{UV_TCP_REUSEPORT} : flags);
    /* The kernel doesn't spread connections here: the port is this listener's alone. */
    if (config.reuse_port && error == UV_ENOTSUP)
        error = uv_tcp_bind(&socket.tcp, address, flags);
    return error;
}

int bind_pipe(ListenSocket &socket, const ListenConfig &config) noexcept {
    const int error =
        uv_pipe_bind2(&socket.pipe, config.path.data(), config.path.size(), UV_PIPE_NO_TRUNCATE);
    if (error != 0 || !config.all_users)
        return error;
    return uv_pipe_chmod(&socket.pipe, UV_READABLE | UV_WRITABLE);
}

int start_listening(const std::shared_ptr<Listener> &listener) noexcept {
    const ListenConfig &config = listener->config;
    const bool tcp = config.stream.kind == StreamKind::tcp;
    uv_loop_t *loop = nk::io::IoLoop::instance().loop();
    auto *socket = new ListenSocket();
    int error = tcp ? uv_tcp_init(loop, &socket->tcp) : uv_pipe_init(loop, &socket->pipe, 0);
    if (error != 0) {
        delete socket;
        return error;
    }
    socket->handle.data = socket;
    socket->owner = listener;
    listener->socket = socket;
    error = tcp ? bind_tcp(*socket, config) : bind_pipe(*socket, config);
    if (error == 0)
        error = uv_listen(&socket->stream, config.backlog, on_connection);
    if (error != 0) {
        close_listen_socket(*listener);
        return error;
    }
    if (tcp) {
        sockaddr_storage address{};
        int length = sizeof(address);
        if (uv_tcp_getsockname(&socket->tcp, reinterpret_cast<sockaddr *>(&address), &length) == 0)
            listener->local = address_of(reinterpret_cast<const sockaddr *>(&address));
    }
    return 0;
}

/** Posts a plain command for a stream or a listener, which allocates nothing. */
template <typename Target, void (*Run)(Target &) noexcept>
nk_result post_to(const std::shared_ptr<Target> &target) noexcept {
    return nk::io::IoLoop::instance().post(
        [](const std::shared_ptr<void> &context, std::uint64_t) noexcept {
            Run(*static_cast<Target *>(context.get()));
        },
        target);
}

/** The application gave up the stream. */
void abandon_stream(Stream &stream) noexcept {
    {
        std::lock_guard lock(stream.mutex);
        stream.released = true;
    }
    release_io(stream);
}

/** Runs `change` on the TCP socket of a connection that is made, on the I/O thread. */
template <typename Change> nk_result change_socket(nk_handle handle, Change &&change) noexcept {
    const auto stream = find_stream(handle, StreamKind::tcp);
    if (!stream)
        return invalid_stream();
    int error = 0;
    bool open = false;
    const nk_result ran = nk::io::IoLoop::instance().run_sync([&] {
        bool connected = false;
        {
            std::lock_guard lock(stream->mutex);
            connected = stream->connected;
        }
        open = connected && stream->socket;
        if (open)
            error = change(stream->socket->tcp);
    });
    if (ran != NK_OK)
        return fail(ran, "the I/O loop is stopping");
    if (!open)
        return fail(NK_IO_ERROR_CLOSED, "the connection is not open");
    return error == 0 ? static_cast<nk_result>(NK_OK) : fail_uv(error);
}

} // namespace

nk_result listen(const ListenConfig &config, nk_handle &out_handle) noexcept {
    if (const nk_result ready = require_loop(); ready != NK_OK)
        return ready;
    auto listener = std::make_shared<Listener>(config);
    const auto type = listener_type(config.stream.kind);
    const nk_handle handle = nk::core::handles().insert(type, listener);
    if (handle == NK_INVALID_HANDLE)
        return fail(NK_ERROR_OUT_OF_MEMORY, "no handle is free");
    listener->handle = handle;
    int error = 0;
    const nk_result ran =
        nk::io::IoLoop::instance().run_sync([&] { error = start_listening(listener); });
    if (ran == NK_OK && error == 0) {
        out_handle = handle;
        return NK_OK;
    }
    nk::core::handles().erase(handle, type);
    return ran != NK_OK ? fail(ran, "the I/O loop is stopping") : fail_uv(error);
}

nk_result listener_address(nk_handle handle, StreamKind kind, nk_io_address *out_address) noexcept {
    if (!valid_struct(out_address))
        return fail(NK_ERROR_INVALID_ARGUMENT, "nk_io_address is missing or too small");
    const auto listener = find_listener(handle, kind);
    if (!listener)
        return invalid_listener();
    *out_address = listener->local;
    return NK_OK;
}

nk_result accept(nk_handle handle, StreamKind kind, nk_handle *out_stream) noexcept {
    if (!out_stream)
        return fail(NK_ERROR_INVALID_ARGUMENT, "the output connection is null");
    *out_stream = NK_INVALID_HANDLE;
    const auto listener = find_listener(handle, kind);
    if (!listener)
        return invalid_listener();
    std::shared_ptr<Stream> stream;
    bool was_full = false;
    {
        std::lock_guard lock(listener->mutex);
        if (!listener->ready.empty()) {
            was_full = listener->ready.size() >= listener->config.max_pending;
            stream = std::move(listener->ready.front());
            listener->ready.pop_front();
        }
        listener->announce_accept = listener->ready.empty();
    }
    if (!stream)
        return fail(NK_IO_ERROR_WOULD_BLOCK, "no connection waits");
    if (was_full)
        (void)post_to<Listener, take_connections>(listener);
    const nk_result begun = begin_stream(stream, *out_stream, [stream] { start_reading(*stream); });
    if (begun != NK_OK)
        (void)post_to<Stream, abandon_stream>(stream);
    return begun;
}

nk_result close_listener(nk_handle handle, StreamKind kind) noexcept {
    const auto listener = find_listener(handle, kind);
    if (!listener || !nk::core::handles().erase(handle, listener_type(kind)))
        return invalid_listener();
    /* Waits, so that the address is free when this returns. */
    (void)nk::io::IoLoop::instance().run_sync([&listener] {
        close_listen_socket(*listener);
        std::deque<std::shared_ptr<Stream>> untaken;
        {
            std::lock_guard lock(listener->mutex);
            untaken.swap(listener->ready);
        }
        for (const auto &stream : untaken)
            abandon_stream(*stream);
    });
    return NK_OK;
}

nk_result connect_tcp(const StreamConfig &config, const char *host, std::uint16_t port,
                      std::uint32_t timeout_ms, nk_handle &out_handle) noexcept {
    if (const nk_result ready = require_loop(); ready != NK_OK)
        return ready;
    auto stream = std::make_shared<Stream>(config);
    sockaddr_storage literal{};
    if (parse_literal(host, port, literal))
        stream->candidates.push_back(literal);
    return begin_stream(
        stream, out_handle, [stream, name = std::string(host), port, timeout_ms]() noexcept {
            if (timeout_ms != 0)
                start_deadline(*stream, timeout_ms);
            if (!stream->candidates.empty()) {
                try_next_candidate(stream);
                return;
            }
            auto *request = new ConnectName();
            request->owner = stream;
            request->request.data = request;
            addrinfo hints{};
            hints.ai_family = AF_UNSPEC;
            hints.ai_socktype = SOCK_STREAM;
            const std::string service = std::to_string(port);
            stream->resolving = request;
            const int error =
                uv_getaddrinfo(nk::io::IoLoop::instance().loop(), &request->request,
                               on_name_resolved, name.c_str(), service.c_str(), &hints);
            if (error != 0) {
                stream->resolving = nullptr;
                delete request;
                end_stream(*stream, error == UV_EINVAL ? NK_IO_ERROR_DNS : result_of(error));
            }
        });
}

nk_result connect_pipe(const StreamConfig &config, const char *path,
                       nk_handle &out_handle) noexcept {
    if (const nk_result ready = require_loop(); ready != NK_OK)
        return ready;
    auto stream = std::make_shared<Stream>(config);
    return begin_stream(stream, out_handle, [stream, name = std::string(path)]() noexcept {
        int error = 0;
        Socket *socket = open_socket(stream, error);
        if (socket) {
            socket->connect.data = socket;
            error = uv_pipe_connect2(&socket->connect, &socket->pipe, name.data(), name.size(),
                                     UV_PIPE_NO_TRUNCATE, on_connected);
        }
        if (error != 0)
            end_stream(*stream, result_of(error));
    });
}

nk_result read(nk_handle handle, StreamKind kind, std::uint8_t *buffer, std::uint64_t size,
               std::uint64_t *out_read) noexcept {
    if (!out_read || (!buffer && size != 0))
        return fail(NK_ERROR_INVALID_ARGUMENT, "the read has no buffer or no count");
    *out_read = 0;
    const auto stream = find_stream(handle, kind);
    if (!stream)
        return invalid_stream();
    bool resume = false;
    {
        std::lock_guard lock(stream->mutex);
        auto &received = stream->received;
        const std::size_t buffered = received.size() - stream->received_offset;
        if (buffered == 0) {
            if (stream->peer_ended)
                return NK_OK;
            if (stream->ended)
                return fail(stream->result != NK_OK ? stream->result
                                                    : static_cast<nk_result>(NK_IO_ERROR_CLOSED),
                            "the connection has ended");
            stream->announce_data = true;
            return fail(NK_IO_ERROR_WOULD_BLOCK, "nothing is buffered");
        }
        const auto count = static_cast<std::size_t>(std::min<std::uint64_t>(size, buffered));
        if (count != 0)
            std::memcpy(buffer, received.data() + stream->received_offset, count);
        stream->received_offset += count;
        if (count == buffered) {
            stream->received_offset = 0;
            if (received.capacity() > k_retained_buffer_bytes)
                std::vector<char>().swap(received);
            else
                received.clear();
        }
        if (stream->read_paused && buffered - count <= stream->config.read_high_water / 2) {
            stream->read_paused = false;
            resume = true;
        }
        *out_read = count;
    }
    if (resume)
        (void)post_to<Stream, start_reading>(stream);
    return NK_OK;
}

nk_result write(nk_handle handle, StreamKind kind, const void *data, std::uint64_t size) noexcept {
    if (!data && size != 0)
        return fail(NK_ERROR_INVALID_ARGUMENT, "the write has no data");
    if (size > k_max_transfer_bytes)
        return fail(NK_ERROR_PAYLOAD_TOO_LARGE, "a write takes at most 1 GiB");
    const auto stream = find_stream(handle, kind);
    if (!stream)
        return invalid_stream();
    bool post = false;
    {
        std::lock_guard lock(stream->mutex);
        if (stream->ended || stream->shutdown_requested)
            return fail(NK_IO_ERROR_CLOSED, "the connection takes no more writes");
        if (size == 0)
            return NK_OK;
        if (stream->pending_bytes >= stream->config.write_high_water) {
            stream->announce_drain = true;
            return fail(NK_IO_ERROR_WOULD_BLOCK, "too much waits to be sent");
        }
        const auto *bytes = static_cast<const char *>(data);
        stream->outgoing.insert(stream->outgoing.end(), bytes, bytes + size);
        stream->pending_bytes += size;
        post = !std::exchange(stream->flush_posted, true);
    }
    return post ? post_to<Stream, flush>(stream) : static_cast<nk_result>(NK_OK);
}

nk_result shutdown_stream(nk_handle handle, StreamKind kind) noexcept {
    const auto stream = find_stream(handle, kind);
    if (!stream)
        return invalid_stream();
    {
        std::lock_guard lock(stream->mutex);
        if (stream->ended || std::exchange(stream->shutdown_requested, true))
            return NK_OK;
    }
    return post_to<Stream, flush>(stream);
}

nk_result stream_info(nk_handle handle, StreamKind kind, nk_io_stream_info *out_info) noexcept {
    if (!valid_struct(out_info))
        return fail(NK_ERROR_INVALID_ARGUMENT, "nk_io_stream_info is missing or too small");
    const auto stream = find_stream(handle, kind);
    if (!stream)
        return invalid_stream();
    nk_io_stream_info info{};
    info.struct_size = sizeof(info);
    std::lock_guard lock(stream->mutex);
    if (stream->connected)
        info.flags |= NK_IO_STREAM_CONNECTED;
    if (stream->peer_ended)
        info.flags |= NK_IO_STREAM_END;
    if (stream->shutdown_requested)
        info.flags |= NK_IO_STREAM_SHUTDOWN;
    if (stream->ended)
        info.flags |= NK_IO_STREAM_CLOSED;
    info.buffered_bytes = stream->received.size() - stream->received_offset;
    info.pending_bytes = stream->pending_bytes;
    info.result = stream->result;
    info.local = stream->local;
    info.remote = stream->remote;
    info.local.struct_size = info.remote.struct_size = sizeof(nk_io_address);
    *out_info = info;
    return NK_OK;
}

nk_result set_no_delay(nk_handle handle, bool enabled) noexcept {
    return change_socket(
        handle, [enabled](uv_tcp_t &tcp) { return uv_tcp_nodelay(&tcp, enabled ? 1 : 0); });
}

nk_result set_keepalive(nk_handle handle, std::uint32_t seconds) noexcept {
    return change_socket(handle, [seconds](uv_tcp_t &tcp) {
        return uv_tcp_keepalive(&tcp, seconds != 0 ? 1 : 0, seconds);
    });
}

nk_result close_stream(nk_handle handle, StreamKind kind) noexcept {
    const auto stream = find_stream(handle, kind);
    if (!stream || !nk::core::handles().erase(handle, stream_type(kind)))
        return invalid_stream();
    (void)post_to<Stream, abandon_stream>(stream);
    return NK_OK;
}

void shutdown_streams() noexcept {
    for (const auto kind : {StreamKind::tcp, StreamKind::pipe}) {
        for (const nk_handle handle : nk::core::handles().handles_of_type(listener_type(kind)))
            (void)close_listener(handle, kind);
        for (const nk_handle handle : nk::core::handles().handles_of_type(stream_type(kind)))
            (void)close_stream(handle, kind);
    }
}

} // namespace nk::io_net
