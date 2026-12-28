#include "nativekit_http_server.h"

#include "core/boundary.hpp"
#include "core/error.hpp"
#include "core/handle_registry.hpp"
#include "core/runtime.hpp"
#include "io/io_loop.hpp"
#include "net/http_server.hpp"

#include <llhttp.h>
#include <uv.h>

#include <algorithm>
#include <atomic>
#include <charconv>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <limits>
#include <list>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <sys/stat.h>
#include <unordered_set>
#include <utility>
#include <vector>

namespace {

constexpr uint32_t k_wire_magic = 0x4e4b4853u; // "NKHS"
constexpr uint32_t k_wire_version = 1u;

constexpr uint32_t k_default_backlog = 512u;
constexpr uint32_t k_default_max_connections = 4096u;
constexpr uint32_t k_default_max_request_line_bytes = 8192u;
constexpr uint32_t k_default_max_header_bytes = 32768u;
constexpr uint32_t k_default_max_header_count = 100u;
constexpr uint64_t k_default_max_body_bytes = 16u * 1024u * 1024u;
constexpr uint64_t k_default_body_buffer_bytes = 64u * 1024u;
constexpr uint64_t k_default_response_high_water_bytes = 256u * 1024u;
constexpr uint32_t k_default_header_timeout_ms = 10000u;
constexpr uint32_t k_default_idle_timeout_ms = 60000u;
constexpr uint32_t k_default_body_timeout_ms = 30000u;
constexpr size_t k_read_alloc_cap = 32u * 1024u;
/* The largest request and response buffers a keep-alive connection holds on to between requests. */
constexpr size_t k_retained_buffer_bytes = 4096u;
constexpr size_t k_sendfile_chunk_bytes = 256u * 1024u;
#if defined(_WIN32)
constexpr size_t k_win_file_slab_bytes = 64u * 1024u;
constexpr uint64_t k_stat_ifmt = _S_IFMT;
constexpr uint64_t k_stat_ifreg = _S_IFREG;
#else
constexpr uint64_t k_stat_ifmt = S_IFMT;
constexpr uint64_t k_stat_ifreg = S_IFREG;
#endif

struct WireRequest {
    uint32_t magic;
    uint32_t version;
    nk_http_server_request request;
    nk_http_method method;
    nk_http_server_request_flags flags;
    uint16_t http_major;
    uint16_t http_minor;
    uint32_t header_count;
    uint64_t content_length;
    uint64_t target_offset;
    uint32_t target_size;
    uint32_t path_size;
    uint64_t query_offset;
    uint32_t query_size;
    uint32_t remote_address_size;
    uint64_t remote_address_offset;
    uint16_t remote_port;
    uint16_t reserved0;
    uint32_t reserved1;
    uint64_t headers_offset;
    uint64_t headers_size;
};

struct WireHeader {
    uint64_t name_offset;
    uint64_t name_size;
    uint64_t value_offset;
    uint64_t value_size;
};

struct OwnedHeader {
    std::string name;
    std::string value;
};

/* A request header in its connection's header_text. */
struct HeaderSpan {
    uint32_t name_offset = 0;
    uint32_t name_size = 0;
    uint32_t value_offset = 0;
    uint32_t value_size = 0;
};

struct BodyChunk {
    std::vector<uint8_t> data;
    size_t read_offset = 0;
};

struct ServerConfig {
    std::string bind_host = "127.0.0.1";
    uint16_t port = 0;
    uint32_t flags = 0;
    uint32_t backlog = k_default_backlog;
    uint32_t max_connections = k_default_max_connections;
    uint32_t max_request_line_bytes = k_default_max_request_line_bytes;
    uint32_t max_header_bytes = k_default_max_header_bytes;
    uint32_t max_header_count = k_default_max_header_count;
    uint64_t max_body_bytes = k_default_max_body_bytes;
    uint64_t body_buffer_bytes = k_default_body_buffer_bytes;
    uint64_t response_high_water_bytes = k_default_response_high_water_bytes;
    uint32_t header_timeout_ms = k_default_header_timeout_ms;
    uint32_t idle_timeout_ms = k_default_idle_timeout_ms;
    uint32_t body_timeout_ms = k_default_body_timeout_ms;
    uint32_t sse_keepalive_ms = 0;
};

struct Connection;
struct ServerState;

/* A request as both threads see it. Its handle's registry entry is the bridge itself. */
struct RequestBridge final : nk::core::Resource {
    nk_http_server_request request_handle = NK_INVALID_HANDLE;
    nk_request_id request_id = NK_INVALID_REQUEST_ID;
    uint64_t runtime_generation = 0;
    nk_http_method method = NK_HTTP_METHOD_GET;
    bool has_body = false;
    bool is_head = false;
    bool keep_alive = true;
    std::string range_header;

    // The formatted response. The application thread's once it set response_started, the I/O
    // thread's after it posted the response.
    std::vector<char> wire;

    // Only touched on the I/O thread.
    Connection *io_conn = nullptr;

    // Cross-thread state guarded by mutex.
    std::mutex mutex;
    std::list<BodyChunk> body_chunks;
    uint64_t buffered_bytes = 0;
    uint64_t received_bytes = 0;
    uint64_t content_length = NK_HTTP_CONTENT_LENGTH_UNKNOWN;
    uint64_t body_buffer_limit = k_default_body_buffer_bytes;
    bool body_complete = false;
    bool body_closed = false;
    bool body_failed = false;
    bool body_data_event_pending = false;
    bool read_paused = false;
    nk_result body_result = NK_OK;

    uint64_t pending_write_bytes = 0;
    uint64_t high_water_bytes = k_default_response_high_water_bytes;
    bool write_drain_needed = false;
    bool response_started = false;
    bool response_streaming = false;
    bool response_chunked = false;
    bool response_sse = false;
    bool response_ended = false;
    bool connection_closed = false;
    bool closed_event_sent = false;
};

struct ServerState {
    ServerConfig config;
    nk_http_server handle = NK_INVALID_HANDLE;
    uint64_t runtime_generation = 0;
    uint16_t bound_port = 0;

    uv_tcp_t listener{};
    bool listener_initialized = false;
    std::atomic<bool> listener_closed{false};
    bool closing = false;

    std::atomic<uint32_t> active_connections{0};
    std::atomic<uint64_t> total_requests{0};
    std::atomic<uint64_t> rejected_requests{0};
    std::atomic<uint32_t> live_connection_objects{0};

    // Mutated only on the I/O thread.
    std::unordered_set<Connection *> connections;

    // Synchronizes destroy completion.
    std::mutex close_mutex;
    std::condition_variable close_cv;
};

struct HttpServerResource final : nk::core::Resource {
    std::shared_ptr<ServerState> state;
};

struct WriteOp {
    uv_write_t req{};
    Connection *conn = nullptr;
    std::shared_ptr<RequestBridge> bridge;
    std::vector<char> data;
    uint64_t accounted_bytes = 0;
    bool finish_after_write = false;
    bool close_after_write = false;
    bool start_file_after_write = false;
};

struct FileSendPlan {
    std::string path;
    std::string content_type;
    std::vector<OwnedHeader> headers;
    uint32_t status_code = 0;
    uint32_t flags = 0;
    uint64_t offset = 0;
    uint64_t length = NK_HTTP_CONTENT_LENGTH_UNKNOWN;
};

struct Connection {
    std::shared_ptr<ServerState> server;
    uv_tcp_t tcp{};
    uv_timer_t timer{};
    uv_timer_t sse_timer{};
    int open_handles = 0;
    bool tcp_closing = false;
    uint64_t deadline_ms = 0;  // When the current phase times out on uv_now()'s clock, or 0.
    uint64_t timer_due_ms = 0; // When the running timer fires, or 0.
    bool timer_closing = false;
    bool sse_timer_closing = false;
    bool closing = false;
    bool read_active = false;
    bool read_paused = false;

    std::string remote_address;
    uint16_t remote_port = 0;

    llhttp_t parser{};
    llhttp_settings_t settings{};
    bool in_header_name = false;
    std::string url;
    std::string header_text;
    std::vector<HeaderSpan> headers;
    uint64_t total_header_bytes = 0;
    uint64_t body_received = 0;
    uint32_t reject_status = 0;
    bool keep_alive = true;
    bool force_close = false;
    bool request_complete = false;
    bool awaiting_response_end = false;
    bool sse_active = false;
    bool sse_chunked = false;
    uint32_t sse_interval_ms = 0;

    std::vector<char> leftover_input;
    std::vector<char> spare_wire; // A finished response's buffer, for the next one.
    std::shared_ptr<RequestBridge> current_bridge;

    // File-response state (I/O thread only).
    bool file_op_pending = false;
    uv_file file_fd = -1;
    uv_fs_t file_req{};
    FileSendPlan file_plan;
    uint64_t file_offset = 0;
    uint64_t file_remaining = 0;
    bool file_is_head = false;
#if defined(_WIN32)
    std::vector<char> win_file_slab;
#endif
};

std::mutex g_servers_mutex;
std::unordered_set<nk_http_server> g_active_servers;

nk_result fail(nk_result code, const char *message) noexcept {
    nk::core::set_error(message);
    return code;
}

bool iequals_ascii(std::string_view a, std::string_view b) noexcept {
    if (a.size() != b.size())
        return false;
    const auto lower = [](char c) {
        return c >= 'A' && c <= 'Z' ? static_cast<char>(c | 0x20) : c;
    };
    for (size_t i = 0; i < a.size(); ++i) {
        if (lower(a[i]) != lower(b[i]))
            return false;
    }
    return true;
}

bool has_ctl_or_crlf(std::string_view s) noexcept {
    for (unsigned char c : s) {
        if (c == '\r' || c == '\n' || c == '\0')
            return true;
    }
    return false;
}

const char *status_reason(uint32_t status) noexcept {
    switch (status) {
    case 100:
        return "Continue";
    case 101:
        return "Switching Protocols";
    case 200:
        return "OK";
    case 201:
        return "Created";
    case 202:
        return "Accepted";
    case 204:
        return "No Content";
    case 206:
        return "Partial Content";
    case 301:
        return "Moved Permanently";
    case 302:
        return "Found";
    case 304:
        return "Not Modified";
    case 307:
        return "Temporary Redirect";
    case 308:
        return "Permanent Redirect";
    case 400:
        return "Bad Request";
    case 401:
        return "Unauthorized";
    case 403:
        return "Forbidden";
    case 404:
        return "Not Found";
    case 405:
        return "Method Not Allowed";
    case 408:
        return "Request Timeout";
    case 409:
        return "Conflict";
    case 411:
        return "Length Required";
    case 413:
        return "Content Too Large";
    case 414:
        return "URI Too Long";
    case 416:
        return "Range Not Satisfiable";
    case 429:
        return "Too Many Requests";
    case 431:
        return "Request Header Fields Too Large";
    case 500:
        return "Internal Server Error";
    case 501:
        return "Not Implemented";
    case 502:
        return "Bad Gateway";
    case 503:
        return "Service Unavailable";
    default:
        return "OK";
    }
}

bool map_llhttp_method(uint8_t method, nk_http_method &out) noexcept {
    switch (method) {
    case HTTP_GET:
        out = NK_HTTP_METHOD_GET;
        return true;
    case HTTP_POST:
        out = NK_HTTP_METHOD_POST;
        return true;
    case HTTP_PUT:
        out = NK_HTTP_METHOD_PUT;
        return true;
    case HTTP_PATCH:
        out = NK_HTTP_METHOD_PATCH;
        return true;
    case HTTP_DELETE:
        out = NK_HTTP_METHOD_DELETE;
        return true;
    case HTTP_HEAD:
        out = NK_HTTP_METHOD_HEAD;
        return true;
    case HTTP_OPTIONS:
        out = NK_HTTP_METHOD_OPTIONS;
        return true;
    case HTTP_TRACE:
        out = NK_HTTP_METHOD_TRACE;
        return true;
    case HTTP_CONNECT:
        out = NK_HTTP_METHOD_CONNECT;
        return true;
    default:
        return false;
    }
}

bool has_header(const std::vector<OwnedHeader> &headers, std::string_view name) noexcept {
    for (const auto &h : headers) {
        if (iequals_ascii(h.name, name))
            return true;
    }
    return false;
}

void append_str(std::vector<char> &out, std::string_view sv) {
    out.insert(out.end(), sv.begin(), sv.end());
}

void append_u64(std::vector<char> &out, uint64_t value) {
    char buf[20];
    const auto end = std::to_chars(buf, buf + sizeof(buf), value).ptr;
    out.insert(out.end(), buf, end);
}

void append_hex_chunk_header(std::vector<char> &out, uint64_t size) {
    char buf[16];
    const auto end = std::to_chars(buf, buf + sizeof(buf), size, 16).ptr;
    out.insert(out.end(), buf, end);
    append_str(out, "\r\n");
}

void append_status_line(std::vector<char> &out, uint32_t status) {
    append_str(out, "HTTP/1.1 ");
    append_u64(out, status);
    append_str(out, " ");
    append_str(out, status_reason(status));
    append_str(out, "\r\n");
}

void append_header_line(std::vector<char> &out, std::string_view name, std::string_view value) {
    append_str(out, name);
    append_str(out, ": ");
    append_str(out, value);
    append_str(out, "\r\n");
}

bool valid_user_headers(const nk_http_header *headers, uint32_t count) noexcept {
    if (count > 0 && !headers)
        return false;
    for (uint32_t i = 0; i < count; ++i) {
        const auto &h = headers[i];
        if (!h.name || h.name_size == 0 || (!h.value && h.value_size != 0))
            return false;
        if (has_ctl_or_crlf({h.name, h.name_size}) ||
            has_ctl_or_crlf({h.value ? h.value : "", h.value_size}))
            return false;
    }
    return true;
}

bool copy_user_headers(const nk_http_header *headers, uint32_t count,
                       std::vector<OwnedHeader> &out) {
    if (!valid_user_headers(headers, count))
        return false;
    out.reserve(count);
    for (uint32_t i = 0; i < count; ++i) {
        const auto &h = headers[i];
        out.push_back(OwnedHeader{std::string(h.name, h.name_size),
                                  std::string(h.value ? h.value : "", h.value_size)});
    }
    return true;
}

// The headers a response's framing decides; the application's own are left out.
bool is_framing_header(std::string_view name) noexcept {
    return iequals_ascii(name, "Content-Length") || iequals_ascii(name, "Transfer-Encoding") ||
           iequals_ascii(name, "Connection");
}

// Only called on the I/O thread. The loop wakes the application once for a batch of events.
void push_server_event(nk_event_kind kind, nk_handle source, nk_request_id request_id,
                       nk_result result, uint64_t generation, nk::core::EventBuffer payload = {},
                       uint32_t data_count = 0) noexcept {
    if (generation != 0 && !nk::core::is_runtime_generation(generation))
        return;
    nk::core::QueuedEvent ev{};
    ev.kind = kind;
    ev.source = source;
    ev.request_id = request_id;
    ev.result = result;
    ev.data_count = data_count;
    ev.buffer = std::move(payload);
    if (nk::core::push_event_deferring_wake(std::move(ev)) == NK_OK)
        nk::io::IoLoop::instance().note_deferred_event();
}

nk::core::EventBuffer pack_request_event(const RequestBridge &bridge,
                                         nk_http_server_request_flags flags, uint16_t http_major,
                                         uint16_t http_minor, const Connection &conn) {
    const std::string_view target = conn.url;
    const std::string_view remote_addr = conn.remote_address;
    const auto &headers = conn.headers;
    const size_t qpos = target.find('?');
    const size_t path_size = (qpos == std::string_view::npos) ? target.size() : qpos;
    const size_t query_offset_in_target =
        (qpos == std::string_view::npos) ? target.size() : qpos + 1;

    const size_t header_table_bytes = headers.size() * sizeof(WireHeader);
    const size_t target_offset = sizeof(WireRequest);
    const size_t remote_offset = target_offset + target.size();
    // Align headers table to 8 bytes.
    const size_t headers_offset = (remote_offset + remote_addr.size() + 7u) & ~size_t(7u);
    const size_t headers_total_size = header_table_bytes + conn.header_text.size();

    nk::core::EventBuffer payload(headers_offset + headers_total_size);
    std::byte *buf = payload.bytes.get();
    WireRequest wire{};
    wire.magic = k_wire_magic;
    wire.version = k_wire_version;
    wire.request = bridge.request_handle;
    wire.method = bridge.method;
    wire.flags = flags;
    wire.http_major = http_major;
    wire.http_minor = http_minor;
    wire.header_count = static_cast<uint32_t>(headers.size());
    wire.content_length = bridge.content_length;
    wire.target_offset = target_offset;
    wire.target_size = static_cast<uint32_t>(target.size());
    wire.path_size = static_cast<uint32_t>(path_size);
    wire.query_offset = target_offset + query_offset_in_target;
    wire.query_size = static_cast<uint32_t>(target.size() - query_offset_in_target);
    wire.remote_address_offset = remote_offset;
    wire.remote_address_size = static_cast<uint32_t>(remote_addr.size());
    wire.remote_port = conn.remote_port;
    wire.headers_offset = headers_offset;
    wire.headers_size = headers_total_size;
    std::memcpy(buf, &wire, sizeof(wire));

    std::memcpy(buf + target_offset, target.data(), target.size());
    std::memcpy(buf + remote_offset, remote_addr.data(), remote_addr.size());
    // The gap before the table is the only part nothing else writes.
    std::memset(buf + remote_offset + remote_addr.size(), 0,
                headers_offset - remote_offset - remote_addr.size());

    for (size_t i = 0; i < headers.size(); ++i) {
        WireHeader wh{};
        wh.name_offset = header_table_bytes + headers[i].name_offset;
        wh.name_size = headers[i].name_size;
        wh.value_offset = header_table_bytes + headers[i].value_offset;
        wh.value_size = headers[i].value_size;
        std::memcpy(buf + headers_offset + i * sizeof(WireHeader), &wh, sizeof(wh));
    }
    std::memcpy(buf + headers_offset + header_table_bytes, conn.header_text.data(),
                conn.header_text.size());
    return payload;
}

// ---------------------------------------------------------------------------
// Connection lifecycle & I/O-thread machinery
// ---------------------------------------------------------------------------

void begin_close(Connection *conn, nk_result close_result) noexcept;
void send_error_and_close(Connection *conn, uint32_t status, nk_result close_result) noexcept;
void finish_response(Connection *conn) noexcept;
void start_reading(Connection *conn) noexcept;
void stop_reading(Connection *conn) noexcept;
void feed_input(Connection *conn, const char *data, size_t len) noexcept;
void start_file_transfer(Connection *conn) noexcept;
void arm_timer(Connection *conn, uint32_t timeout_ms) noexcept;
void stop_timer(Connection *conn) noexcept;
void stop_sse_timer(Connection *conn) noexcept;

void notify_server_close_if_done(const std::shared_ptr<ServerState> &server) noexcept {
    if (!server)
        return;
    if (server->closing && server->listener_closed &&
        server->live_connection_objects.load(std::memory_order_acquire) == 0) {
        std::lock_guard lock(server->close_mutex);
        server->close_cv.notify_all();
    }
}

void maybe_delete_connection(Connection *conn) noexcept {
    if (!conn || !conn->closing || conn->open_handles != 0 || conn->file_op_pending)
        return;
    auto server = std::move(conn->server);
    delete conn;
    if (server) {
        server->live_connection_objects.fetch_sub(1, std::memory_order_acq_rel);
        notify_server_close_if_done(server);
    }
}

void on_handle_closed(uv_handle_t *handle) noexcept {
    auto *conn = static_cast<Connection *>(handle->data);
    if (!conn)
        return;
    --conn->open_handles;
    maybe_delete_connection(conn);
}

void close_file_fd_sync(Connection *conn) noexcept {
    if (conn->file_fd >= 0) {
        uv_fs_t close_req{};
        uv_fs_close(nk::io::IoLoop::instance().loop(), &close_req, conn->file_fd, nullptr);
        uv_fs_req_cleanup(&close_req);
        conn->file_fd = -1;
    }
}

void close_tcp_handle(Connection *conn) noexcept {
    if (!conn->tcp_closing) {
        conn->tcp_closing = true;
        uv_close(reinterpret_cast<uv_handle_t *>(&conn->tcp), on_handle_closed);
    }
}

void begin_close(Connection *conn, nk_result close_result) noexcept {
    if (!conn || conn->closing)
        return;
    conn->closing = true;

    stop_reading(conn);
    stop_timer(conn);
    stop_sse_timer(conn);

    if (conn->server) {
        if (conn->server->connections.erase(conn) > 0)
            conn->server->active_connections.fetch_sub(1, std::memory_order_relaxed);
    }

    if (conn->current_bridge) {
        auto bridge = std::move(conn->current_bridge);
        bool send_closed = false;
        nk_http_server_request req_handle = NK_INVALID_HANDLE;
        nk_request_id req_id = NK_INVALID_REQUEST_ID;
        uint64_t gen = 0;
        {
            std::lock_guard lock(bridge->mutex);
            bridge->io_conn = nullptr;
            bridge->connection_closed = true;
            if (!bridge->body_complete) {
                bridge->body_closed = true;
                if (close_result != NK_OK && bridge->body_result == NK_OK) {
                    bridge->body_failed = true;
                    bridge->body_result = close_result;
                }
            }
            if (!bridge->closed_event_sent) {
                bridge->closed_event_sent = true;
                send_closed = true;
                req_handle = bridge->request_handle;
                req_id = bridge->request_id;
                gen = bridge->runtime_generation;
            }
        }
        if (bridge->request_handle != NK_INVALID_HANDLE)
            nk::core::handles().erase(bridge->request_handle,
                                      nk::core::ResourceType::http_server_request);
        if (send_closed) {
            push_server_event(NK_EVENT_HTTP_SERVER_REQUEST_CLOSED, req_handle, req_id, close_result,
                              gen);
        }
    }

    if (!conn->timer_closing) {
        conn->timer_closing = true;
        uv_close(reinterpret_cast<uv_handle_t *>(&conn->timer), on_handle_closed);
    }
    if (!conn->sse_timer_closing) {
        conn->sse_timer_closing = true;
        uv_close(reinterpret_cast<uv_handle_t *>(&conn->sse_timer), on_handle_closed);
    }
    if (!conn->file_op_pending) {
        close_file_fd_sync(conn);
        close_tcp_handle(conn);
    }
    maybe_delete_connection(conn);
}

void on_deadline(Connection *conn) noexcept {
    if (conn->current_bridge) {
        bool resp_started = false;
        {
            std::lock_guard lock(conn->current_bridge->mutex);
            resp_started = conn->current_bridge->response_started;
        }
        if (resp_started) {
            begin_close(conn, NK_HTTP_ERROR_TIMEOUT);
            return;
        }
    } else if (conn->url.empty() && conn->headers.empty() && conn->total_header_bytes == 0) {
        // An idle keep-alive connection.
        begin_close(conn, NK_HTTP_ERROR_TIMEOUT);
        return;
    }
    // The headers or the body stopped arriving.
    conn->server->rejected_requests.fetch_add(1, std::memory_order_relaxed);
    send_error_and_close(conn, 408, NK_HTTP_ERROR_TIMEOUT);
}

void on_timer(uv_timer_t *timer) noexcept {
    auto *conn = static_cast<Connection *>(timer->data);
    conn->timer_due_ms = 0;
    if (conn->closing || conn->deadline_ms == 0)
        return;
    const uint64_t now = uv_now(timer->loop);
    if (now < conn->deadline_ms) {
        conn->timer_due_ms = conn->deadline_ms;
        uv_timer_start(timer, on_timer, conn->deadline_ms - now, 0);
        return;
    }
    conn->deadline_ms = 0;
    on_deadline(conn);
}

/* Each request moves the deadline several times, nearly always later. The timer itself is moved
 * only when it would fire too late; one that fires early starts again for what is left. */
void arm_timer(Connection *conn, uint32_t timeout_ms) noexcept {
    if (!conn || conn->closing || conn->timer_closing)
        return;
    if (timeout_ms == 0) {
        conn->deadline_ms = 0;
        return;
    }
    conn->deadline_ms = uv_now(conn->timer.loop) + timeout_ms;
    if (conn->timer_due_ms != 0 && conn->timer_due_ms <= conn->deadline_ms)
        return;
    conn->timer_due_ms = conn->deadline_ms;
    uv_timer_start(&conn->timer, on_timer, timeout_ms, 0);
}

void stop_timer(Connection *conn) noexcept {
    if (conn)
        conn->deadline_ms = 0;
}

void stop_sse_timer(Connection *conn) noexcept {
    if (conn && !conn->sse_timer_closing)
        uv_timer_stop(&conn->sse_timer);
    if (conn)
        conn->sse_active = false;
}

void release_pending_write(RequestBridge &bridge, uint64_t bytes) noexcept {
    std::lock_guard lock(bridge.mutex);
    bridge.pending_write_bytes -= std::min(bridge.pending_write_bytes, bytes);
}

void recycle_wire(Connection *conn, std::vector<char> &wire) noexcept {
    if (wire.capacity() > k_retained_buffer_bytes || wire.capacity() <= conn->spare_wire.capacity())
        return;
    conn->spare_wire = std::move(wire);
    conn->spare_wire.clear();
}

void complete_write(Connection *conn, RequestBridge *bridge, uint64_t accounted, bool finish,
                    bool close_after, bool start_file, int status) noexcept {
    if (bridge && accounted > 0) {
        bool emit_drain = false;
        nk_http_server_request req_handle = NK_INVALID_HANDLE;
        nk_request_id req_id = NK_INVALID_REQUEST_ID;
        uint64_t gen = 0;
        {
            std::lock_guard lock(bridge->mutex);
            bridge->pending_write_bytes -= std::min(bridge->pending_write_bytes, accounted);
            if (bridge->write_drain_needed &&
                bridge->pending_write_bytes <= bridge->high_water_bytes / 2 &&
                !bridge->connection_closed && !bridge->response_ended) {
                bridge->write_drain_needed = false;
                emit_drain = true;
                req_handle = bridge->request_handle;
                req_id = bridge->request_id;
                gen = bridge->runtime_generation;
            }
        }
        if (emit_drain)
            push_server_event(NK_EVENT_HTTP_SERVER_WRITE_DRAIN, req_handle, req_id, NK_OK, gen);
    }

    if (!conn || conn->closing)
        return;
    if (status != 0)
        begin_close(conn, NK_HTTP_ERROR_CONNECTION);
    else if (close_after)
        begin_close(conn, NK_OK);
    else if (start_file)
        start_file_transfer(conn);
    else if (finish)
        finish_response(conn);
}

void on_write_complete(uv_write_t *req, int status) noexcept {
    const std::unique_ptr<WriteOp> op(static_cast<WriteOp *>(req->data));
    complete_write(op->conn, op->bridge.get(), op->accounted_bytes, op->finish_after_write,
                   op->close_after_write, op->start_file_after_write, status);
}

/* Writes at once what the socket takes, which for most responses is all of it: then nothing is
 * allocated and the response is finished on return. libuv queues the rest. `bridge` is only needed
 * with accounted_bytes. */
void queue_raw_write(Connection *conn, std::vector<char> data,
                     std::shared_ptr<RequestBridge> bridge, uint64_t accounted_bytes,
                     bool finish_after_write, bool close_after_write,
                     bool start_file_after_write = false) noexcept {
    if (!conn || conn->closing) {
        if (bridge && accounted_bytes > 0)
            release_pending_write(*bridge, accounted_bytes);
        return;
    }
    auto *stream = reinterpret_cast<uv_stream_t *>(&conn->tcp);
    uv_buf_t buf = uv_buf_init(data.data(), static_cast<unsigned int>(data.size()));
    // It writes nothing and answers UV_EAGAIN while earlier data is still queued.
    const int written = uv_try_write(stream, &buf, 1);
    if (written >= 0 && static_cast<size_t>(written) == data.size()) {
        recycle_wire(conn, data);
        complete_write(conn, bridge.get(), accounted_bytes, finish_after_write, close_after_write,
                       start_file_after_write, 0);
        return;
    }
    if (written < 0 && written != UV_EAGAIN) {
        if (bridge && accounted_bytes > 0)
            release_pending_write(*bridge, accounted_bytes);
        begin_close(conn, NK_HTTP_ERROR_CONNECTION);
        return;
    }
    const size_t offset = written > 0 ? static_cast<size_t>(written) : 0;
    auto *op = new WriteOp();
    op->conn = conn;
    op->bridge = std::move(bridge);
    op->data = std::move(data);
    op->accounted_bytes = accounted_bytes;
    op->finish_after_write = finish_after_write;
    op->close_after_write = close_after_write;
    op->start_file_after_write = start_file_after_write;
    op->req.data = op;

    buf =
        uv_buf_init(op->data.data() + offset, static_cast<unsigned int>(op->data.size() - offset));
    if (uv_write(&op->req, stream, &buf, 1, on_write_complete) != 0) {
        if (op->bridge && op->accounted_bytes > 0)
            release_pending_write(*op->bridge, op->accounted_bytes);
        delete op;
        begin_close(conn, NK_HTTP_ERROR_CONNECTION);
    }
}

void arm_sse_keepalive(Connection *conn) noexcept {
    if (!conn || conn->closing || conn->sse_timer_closing || !conn->sse_active ||
        conn->sse_interval_ms == 0)
        return;
    uv_timer_start(
        &conn->sse_timer,
        [](uv_timer_t *t) {
            auto *c = static_cast<Connection *>(t->data);
            if (!c || c->closing || !c->sse_active || !c->current_bridge)
                return;
            // Skip keep-alive comment if backpressured.
            {
                std::lock_guard lock(c->current_bridge->mutex);
                if (c->current_bridge->pending_write_bytes >= c->current_bridge->high_water_bytes)
                    return;
            }
            constexpr std::string_view k_comment = ": keep-alive\n\n";
            std::vector<char> wire;
            if (c->sse_chunked) {
                append_hex_chunk_header(wire, k_comment.size());
                append_str(wire, k_comment);
                append_str(wire, "\r\n");
            } else {
                append_str(wire, k_comment);
            }
            queue_raw_write(c, std::move(wire), c->current_bridge, 0, false, false);
        },
        conn->sse_interval_ms, conn->sse_interval_ms);
}

void send_error_and_close(Connection *conn, uint32_t status, nk_result close_result) noexcept {
    if (!conn || conn->closing)
        return;
    stop_reading(conn);
    stop_timer(conn);
    stop_sse_timer(conn);

    if (conn->current_bridge) {
        auto bridge = std::move(conn->current_bridge);
        bool send_closed = false;
        nk_http_server_request req_handle = NK_INVALID_HANDLE;
        nk_request_id req_id = NK_INVALID_REQUEST_ID;
        uint64_t gen = 0;
        {
            std::lock_guard lock(bridge->mutex);
            bridge->io_conn = nullptr;
            bridge->connection_closed = true;
            bridge->body_closed = true;
            bridge->body_failed = true;
            bridge->body_result = close_result;
            if (!bridge->closed_event_sent) {
                bridge->closed_event_sent = true;
                send_closed = true;
                req_handle = bridge->request_handle;
                req_id = bridge->request_id;
                gen = bridge->runtime_generation;
            }
        }
        if (bridge->request_handle != NK_INVALID_HANDLE)
            nk::core::handles().erase(bridge->request_handle,
                                      nk::core::ResourceType::http_server_request);
        if (send_closed) {
            push_server_event(NK_EVENT_HTTP_SERVER_REQUEST_CLOSED, req_handle, req_id, close_result,
                              gen);
        }
    }

    std::vector<char> wire;
    append_status_line(wire, status);
    append_header_line(wire, "Content-Length", "0");
    append_header_line(wire, "Connection", "close");
    append_str(wire, "\r\n");
    queue_raw_write(conn, std::move(wire), nullptr, 0, false, true);
}

void reset_request_state(Connection *conn) noexcept {
    conn->in_header_name = false;
    conn->url.clear();
    conn->header_text.clear();
    if (conn->url.capacity() > k_retained_buffer_bytes)
        conn->url.shrink_to_fit();
    if (conn->header_text.capacity() > k_retained_buffer_bytes)
        conn->header_text.shrink_to_fit();
    conn->headers.clear();
    conn->total_header_bytes = 0;
    conn->body_received = 0;
    conn->reject_status = 0;
    conn->request_complete = false;
}

void finish_response(Connection *conn) noexcept {
    if (!conn || conn->closing)
        return;

    stop_sse_timer(conn);
    close_file_fd_sync(conn);

    bool body_was_complete = true;
    if (conn->current_bridge) {
        auto bridge = std::move(conn->current_bridge);
        bool send_closed = false;
        nk_http_server_request req_handle = NK_INVALID_HANDLE;
        nk_request_id req_id = NK_INVALID_REQUEST_ID;
        uint64_t gen = 0;
        {
            std::lock_guard lock(bridge->mutex);
            body_was_complete = !bridge->has_body || bridge->body_complete;
            bridge->io_conn = nullptr;
            bridge->response_ended = true;
            if (!bridge->closed_event_sent) {
                bridge->closed_event_sent = true;
                send_closed = true;
                req_handle = bridge->request_handle;
                req_id = bridge->request_id;
                gen = bridge->runtime_generation;
            }
        }
        if (bridge->request_handle != NK_INVALID_HANDLE)
            nk::core::handles().erase(bridge->request_handle,
                                      nk::core::ResourceType::http_server_request);
        if (send_closed) {
            push_server_event(NK_EVENT_HTTP_SERVER_REQUEST_CLOSED, req_handle, req_id, NK_OK, gen);
        }
    }

    const bool can_keep_alive =
        conn->keep_alive && !conn->force_close && conn->request_complete && body_was_complete;

    if (!can_keep_alive) {
        begin_close(conn, NK_OK);
        return;
    }

    // Resume parser state for next HTTP/1.1 keep-alive / pipelined request.
    llhttp_resume(&conn->parser);
    reset_request_state(conn);
    conn->force_close = false;
    conn->awaiting_response_end = false;
    conn->read_paused = false;

    arm_timer(conn, conn->server->config.idle_timeout_ms);

    if (!conn->leftover_input.empty()) {
        std::vector<char> pending;
        pending.swap(conn->leftover_input);
        feed_input(conn, pending.data(), pending.size());
    }
    if (!conn->closing && conn->leftover_input.empty() && !conn->read_paused)
        start_reading(conn);
}

// ---------------------------------------------------------------------------
// File response transfer (uv_fs_sendfile on Unix, bounded I/O slab on Windows)
// ---------------------------------------------------------------------------

bool parse_single_byte_range(std::string_view header, uint64_t file_size, uint64_t &out_start,
                             uint64_t &out_end) noexcept {
    // Expect "bytes=<start>-<end>" | "bytes=<start>-" | "bytes=-<suffix>"
    while (!header.empty() && (header.front() == ' ' || header.front() == '\t'))
        header.remove_prefix(1);
    if (header.size() < 6 || !iequals_ascii(header.substr(0, 6), "bytes="))
        return false;
    header.remove_prefix(6);
    if (header.find(',') != std::string_view::npos)
        return false; // Single-range support in Phase 1.
    const size_t dash = header.find('-');
    if (dash == std::string_view::npos || file_size == 0)
        return false;

    std::string_view lhs = header.substr(0, dash);
    std::string_view rhs = header.substr(dash + 1);
    while (!lhs.empty() && lhs.front() == ' ')
        lhs.remove_prefix(1);
    while (!lhs.empty() && lhs.back() == ' ')
        lhs.remove_suffix(1);
    while (!rhs.empty() && rhs.front() == ' ')
        rhs.remove_prefix(1);
    while (!rhs.empty() && rhs.back() == ' ')
        rhs.remove_suffix(1);

    auto parse_u64 = [](std::string_view sv, uint64_t &v) -> bool {
        if (sv.empty())
            return false;
        const auto res = std::from_chars(sv.data(), sv.data() + sv.size(), v);
        return res.ec == std::errc() && res.ptr == sv.data() + sv.size();
    };

    if (lhs.empty()) {
        // Suffix range: bytes=-N
        uint64_t suffix = 0;
        if (!parse_u64(rhs, suffix) || suffix == 0)
            return false;
        if (suffix >= file_size) {
            out_start = 0;
            out_end = file_size - 1;
        } else {
            out_start = file_size - suffix;
            out_end = file_size - 1;
        }
        return true;
    }

    uint64_t start = 0;
    if (!parse_u64(lhs, start) || start >= file_size)
        return false;

    if (rhs.empty()) {
        out_start = start;
        out_end = file_size - 1;
        return true;
    }

    uint64_t end = 0;
    if (!parse_u64(rhs, end) || end < start)
        return false;
    if (end >= file_size)
        end = file_size - 1;
    out_start = start;
    out_end = end;
    return true;
}

void on_file_send_step(uv_fs_t *req) noexcept;

void pump_next_file_chunk(Connection *conn) noexcept {
    if (!conn || conn->closing) {
        if (conn) {
            close_file_fd_sync(conn);
            close_tcp_handle(conn);
            maybe_delete_connection(conn);
        }
        return;
    }
    if (conn->file_remaining == 0 || conn->file_is_head) {
        finish_response(conn);
        return;
    }

#if !defined(_WIN32)
    uv_os_fd_t sock_fd = -1;
    if (uv_fileno(reinterpret_cast<const uv_handle_t *>(&conn->tcp), &sock_fd) != 0 ||
        sock_fd < 0) {
        begin_close(conn, NK_HTTP_ERROR_CONNECTION);
        return;
    }
    const size_t chunk =
        static_cast<size_t>(std::min<uint64_t>(conn->file_remaining, k_sendfile_chunk_bytes));
    conn->file_op_pending = true;
    conn->file_req.data = conn;
    const int err = uv_fs_sendfile(
        nk::io::IoLoop::instance().loop(), &conn->file_req, static_cast<uv_file>(sock_fd),
        conn->file_fd, static_cast<int64_t>(conn->file_offset), chunk, on_file_send_step);
    if (err != 0) {
        conn->file_op_pending = false;
        begin_close(conn, NK_HTTP_ERROR_CONNECTION);
    }
#else
    if (conn->win_file_slab.size() != k_win_file_slab_bytes)
        conn->win_file_slab.resize(k_win_file_slab_bytes);
    const size_t chunk =
        static_cast<size_t>(std::min<uint64_t>(conn->file_remaining, k_win_file_slab_bytes));
    uv_buf_t buf = uv_buf_init(conn->win_file_slab.data(), static_cast<unsigned int>(chunk));
    conn->file_op_pending = true;
    conn->file_req.data = conn;
    const int err = uv_fs_read(
        nk::io::IoLoop::instance().loop(), &conn->file_req, conn->file_fd, &buf, 1,
        static_cast<int64_t>(conn->file_offset), [](uv_fs_t *r) {
            auto *c = static_cast<Connection *>(r->data);
            const ssize_t nread = r->result;
            uv_fs_req_cleanup(r);
            c->file_op_pending = false;
            if (c->closing) {
                close_file_fd_sync(c);
                close_tcp_handle(c);
                maybe_delete_connection(c);
                return;
            }
            if (nread <= 0) {
                begin_close(c, NK_HTTP_ERROR_CONNECTION);
                return;
            }
            c->file_offset += static_cast<uint64_t>(nread);
            c->file_remaining -= static_cast<uint64_t>(nread);
            std::vector<char> slice(c->win_file_slab.begin(), c->win_file_slab.begin() + nread);
            const bool done = (c->file_remaining == 0);
            queue_raw_write(c, std::move(slice), c->current_bridge, 0, done, false, !done);
        });
    if (err != 0) {
        conn->file_op_pending = false;
        begin_close(conn, NK_HTTP_ERROR_CONNECTION);
    }
#endif
}

#if !defined(_WIN32)
void on_file_send_step(uv_fs_t *req) noexcept {
    auto *conn = static_cast<Connection *>(req->data);
    const ssize_t sent = req->result;
    uv_fs_req_cleanup(req);
    conn->file_op_pending = false;

    if (conn->closing) {
        close_file_fd_sync(conn);
        close_tcp_handle(conn);
        maybe_delete_connection(conn);
        return;
    }

    if (sent == UV_EAGAIN || sent == UV_EINTR) {
        // Yield to loop and retry on next tick.
        pump_next_file_chunk(conn);
        return;
    }
    if (sent <= 0) {
        begin_close(conn, NK_HTTP_ERROR_CONNECTION);
        return;
    }

    conn->file_offset += static_cast<uint64_t>(sent);
    if (static_cast<uint64_t>(sent) >= conn->file_remaining)
        conn->file_remaining = 0;
    else
        conn->file_remaining -= static_cast<uint64_t>(sent);

    pump_next_file_chunk(conn);
}
#endif

void start_file_transfer(Connection *conn) noexcept {
    pump_next_file_chunk(conn);
}

void on_file_stat(uv_fs_t *req) noexcept {
    auto *conn = static_cast<Connection *>(req->data);
    const ssize_t res = req->result;
    const uv_stat_t st = req->statbuf;
    uv_fs_req_cleanup(req);
    conn->file_op_pending = false;

    if (conn->closing) {
        close_file_fd_sync(conn);
        close_tcp_handle(conn);
        maybe_delete_connection(conn);
        return;
    }

    if (res != 0 || ((st.st_mode & k_stat_ifmt) != k_stat_ifreg)) {
        close_file_fd_sync(conn);
        send_error_and_close(conn, 404, NK_ERROR_NOT_FOUND);
        return;
    }

    const uint64_t file_size = static_cast<uint64_t>(st.st_size);
    const auto &plan = conn->file_plan;
    const bool close_conn = (plan.flags & NK_HTTP_SERVER_FILE_CLOSE) != 0;
    if (close_conn)
        conn->force_close = true;

    const bool honor_range = (plan.flags & NK_HTTP_SERVER_FILE_HONOR_RANGE) != 0;
    const std::string range_hdr = conn->current_bridge ? conn->current_bridge->range_header : "";
    conn->file_is_head = conn->current_bridge && conn->current_bridge->is_head;

    uint32_t status = plan.status_code != 0 ? plan.status_code : 200u;
    uint64_t send_start = 0;
    uint64_t send_len = file_size;
    bool is_partial = false;

    if (honor_range && !range_hdr.empty()) {
        uint64_t r_start = 0;
        uint64_t r_end = 0;
        if (!parse_single_byte_range(range_hdr, file_size, r_start, r_end)) {
            close_file_fd_sync(conn);
            std::vector<char> wire;
            append_status_line(wire, 416);
            std::string cr = "bytes */" + std::to_string(file_size);
            append_header_line(wire, "Content-Range", cr);
            append_header_line(wire, "Content-Length", "0");
            append_header_line(wire, "Connection",
                               (conn->keep_alive && !conn->force_close) ? "keep-alive" : "close");
            append_str(wire, "\r\n");
            queue_raw_write(conn, std::move(wire), conn->current_bridge, 0, true, false);
            return;
        }
        status = 206u;
        send_start = r_start;
        send_len = (r_end - r_start) + 1u;
        is_partial = true;
    } else {
        if (plan.offset >= file_size) {
            send_start = file_size;
            send_len = 0;
        } else {
            send_start = plan.offset;
            const uint64_t avail = file_size - send_start;
            send_len = (plan.length == NK_HTTP_CONTENT_LENGTH_UNKNOWN)
                           ? avail
                           : std::min<uint64_t>(plan.length, avail);
        }
    }

    conn->file_offset = send_start;
    conn->file_remaining = send_len;

    std::vector<char> wire;
    wire.reserve(512);
    append_status_line(wire, status);
    for (const auto &h : plan.headers) {
        if (is_framing_header(h.name) || iequals_ascii(h.name, "Content-Range") ||
            iequals_ascii(h.name, "Accept-Ranges"))
            continue;
        append_header_line(wire, h.name, h.value);
    }
    if (!has_header(plan.headers, "Content-Type")) {
        append_header_line(wire, "Content-Type",
                           plan.content_type.empty() ? "application/octet-stream"
                                                     : plan.content_type);
    }
    append_header_line(wire, "Accept-Ranges", "bytes");
    if (is_partial) {
        std::string cr = "bytes " + std::to_string(send_start) + "-" +
                         std::to_string(send_start + send_len - 1u) + "/" +
                         std::to_string(file_size);
        append_header_line(wire, "Content-Range", cr);
    }
    append_str(wire, "Content-Length: ");
    append_u64(wire, send_len);
    append_str(wire, "\r\n");
    const bool keep = conn->keep_alive && !conn->force_close;
    append_header_line(wire, "Connection", keep ? "keep-alive" : "close");
    append_str(wire, "\r\n");

    const bool has_file_body = !conn->file_is_head && send_len > 0;
    queue_raw_write(conn, std::move(wire), conn->current_bridge, 0, !has_file_body, false,
                    has_file_body);
}

void on_file_open(uv_fs_t *req) noexcept {
    auto *conn = static_cast<Connection *>(req->data);
    const ssize_t fd = req->result;
    uv_fs_req_cleanup(req);
    conn->file_op_pending = false;

    if (conn->closing) {
        if (fd >= 0) {
            conn->file_fd = static_cast<uv_file>(fd);
            close_file_fd_sync(conn);
        }
        close_tcp_handle(conn);
        maybe_delete_connection(conn);
        return;
    }

    if (fd < 0) {
        const uint32_t http_status = (fd == UV_EACCES || fd == UV_EPERM) ? 403u : 404u;
        const nk_result nk_err =
            (fd == UV_EACCES || fd == UV_EPERM) ? NK_ERROR_PERMISSION_DENIED : NK_ERROR_NOT_FOUND;
        send_error_and_close(conn, http_status, nk_err);
        return;
    }

    conn->file_fd = static_cast<uv_file>(fd);
    conn->file_op_pending = true;
    conn->file_req.data = conn;
    const int err = uv_fs_fstat(nk::io::IoLoop::instance().loop(), &conn->file_req, conn->file_fd,
                                on_file_stat);
    if (err != 0) {
        conn->file_op_pending = false;
        close_file_fd_sync(conn);
        send_error_and_close(conn, 500, NK_ERROR_UNKNOWN);
    }
}

// ---------------------------------------------------------------------------
// llhttp callbacks
// ---------------------------------------------------------------------------

int cb_on_message_begin(llhttp_t *parser) noexcept {
    auto *conn = static_cast<Connection *>(parser->data);
    reset_request_state(conn);
    arm_timer(conn, conn->server->config.header_timeout_ms);
    return 0;
}

int cb_on_url(llhttp_t *parser, const char *at, size_t length) noexcept {
    auto *conn = static_cast<Connection *>(parser->data);
    if (conn->url.size() + length > conn->server->config.max_request_line_bytes) {
        conn->reject_status = 414;
        return HPE_USER;
    }
    conn->url.append(at, length);
    return 0;
}

int append_header_text(Connection *conn, const char *at, size_t length) noexcept {
    if (conn->total_header_bytes + length > conn->server->config.max_header_bytes) {
        conn->reject_status = 431;
        return HPE_USER;
    }
    conn->total_header_bytes += length;
    conn->header_text.append(at, length);
    return 0;
}

int cb_on_header_field(llhttp_t *parser, const char *at, size_t length) noexcept {
    auto *conn = static_cast<Connection *>(parser->data);
    if (!conn->in_header_name) {
        if (conn->headers.size() + 1u > conn->server->config.max_header_count) {
            conn->reject_status = 431;
            return HPE_USER;
        }
        conn->in_header_name = true;
        conn->total_header_bytes += 4u; // ": " + "\r\n"
        HeaderSpan span{};
        span.name_offset = static_cast<uint32_t>(conn->header_text.size());
        conn->headers.push_back(span);
    }
    if (const int err = append_header_text(conn, at, length); err != 0)
        return err;
    conn->headers.back().name_size += static_cast<uint32_t>(length);
    return 0;
}

int cb_on_header_field_complete(llhttp_t *parser) noexcept {
    auto *conn = static_cast<Connection *>(parser->data);
    conn->in_header_name = false;
    if (!conn->headers.empty())
        conn->headers.back().value_offset = static_cast<uint32_t>(conn->header_text.size());
    return 0;
}

int cb_on_header_value(llhttp_t *parser, const char *at, size_t length) noexcept {
    auto *conn = static_cast<Connection *>(parser->data);
    if (conn->headers.empty())
        return 0;
    if (const int err = append_header_text(conn, at, length); err != 0)
        return err;
    conn->headers.back().value_size += static_cast<uint32_t>(length);
    return 0;
}

int cb_on_headers_complete(llhttp_t *parser) noexcept {
    auto *conn = static_cast<Connection *>(parser->data);
    nk_http_method method = NK_HTTP_METHOD_GET;
    if (!map_llhttp_method(llhttp_get_method(parser), method)) {
        conn->reject_status = 501;
        return HPE_USER;
    }

    const bool is_chunked = (parser->flags & F_CHUNKED) != 0;
    const bool has_cl = (parser->flags & F_CONTENT_LENGTH) != 0;
    const uint64_t content_length =
        has_cl ? parser->content_length : (is_chunked ? NK_HTTP_CONTENT_LENGTH_UNKNOWN : 0u);

    if (has_cl && conn->server->config.max_body_bytes != UINT64_MAX &&
        parser->content_length > conn->server->config.max_body_bytes) {
        conn->reject_status = 413;
        return HPE_USER;
    }

    const bool has_body = is_chunked || (has_cl && parser->content_length > 0);
    conn->keep_alive = llhttp_should_keep_alive(parser) != 0;

    auto bridge = std::make_shared<RequestBridge>();
    bridge->request_id = nk::core::next_request_id();
    bridge->runtime_generation = conn->server->runtime_generation;
    bridge->method = method;
    bridge->is_head = (method == NK_HTTP_METHOD_HEAD);
    bridge->has_body = has_body;
    bridge->content_length = content_length;
    bridge->body_buffer_limit = conn->server->config.body_buffer_bytes;
    bridge->high_water_bytes = conn->server->config.response_high_water_bytes;
    bridge->body_complete = !has_body;
    bridge->keep_alive = conn->keep_alive;
    bridge->wire = std::move(conn->spare_wire);
    bridge->io_conn = conn;

    for (const auto &h : conn->headers) {
        const std::string_view text = conn->header_text;
        if (iequals_ascii(text.substr(h.name_offset, h.name_size), "Range")) {
            bridge->range_header = text.substr(h.value_offset, h.value_size);
            break;
        }
    }

    const nk_handle handle =
        nk::core::handles().insert(nk::core::ResourceType::http_server_request, bridge);
    if (handle == NK_INVALID_HANDLE) {
        conn->reject_status = 503;
        return HPE_USER;
    }
    bridge->request_handle = handle;
    conn->current_bridge = bridge;
    conn->server->total_requests.fetch_add(1, std::memory_order_relaxed);

    nk_http_server_request_flags req_flags = 0;
    if (conn->keep_alive)
        req_flags |= NK_HTTP_SERVER_REQ_KEEP_ALIVE;
    if (has_body)
        req_flags |= NK_HTTP_SERVER_REQ_HAS_BODY;
    else
        req_flags |= NK_HTTP_SERVER_REQ_BODY_COMPLETE;
    if (is_chunked)
        req_flags |= NK_HTTP_SERVER_REQ_CHUNKED;

    if (has_body)
        arm_timer(conn, conn->server->config.body_timeout_ms);
    else
        stop_timer(conn);

    auto payload = pack_request_event(*bridge, req_flags, llhttp_get_http_major(parser),
                                      llhttp_get_http_minor(parser), *conn);
    push_server_event(NK_EVENT_HTTP_SERVER_REQUEST, conn->server->handle, bridge->request_id, NK_OK,
                      bridge->runtime_generation, std::move(payload),
                      static_cast<uint32_t>(conn->headers.size()));
    return 0;
}

int cb_on_body(llhttp_t *parser, const char *at, size_t length) noexcept {
    auto *conn = static_cast<Connection *>(parser->data);
    if (length == 0)
        return 0;
    if (conn->server->config.max_body_bytes != UINT64_MAX &&
        conn->body_received + length > conn->server->config.max_body_bytes) {
        conn->reject_status = 413;
        return HPE_USER;
    }
    conn->body_received += length;

    auto &bridge = conn->current_bridge;
    if (!bridge)
        return 0;

    bool emit_data = false;
    bool should_pause = false;
    nk_http_server_request req_handle = NK_INVALID_HANDLE;
    nk_request_id req_id = NK_INVALID_REQUEST_ID;
    uint64_t gen = 0;
    {
        std::lock_guard lock(bridge->mutex);
        const auto *bytes = reinterpret_cast<const uint8_t *>(at);
        bridge->body_chunks.push_back(BodyChunk{{bytes, bytes + length}, 0});
        bridge->buffered_bytes += length;
        bridge->received_bytes += length;
        if (!bridge->body_data_event_pending) {
            bridge->body_data_event_pending = true;
            emit_data = true;
            req_handle = bridge->request_handle;
            req_id = bridge->request_id;
            gen = bridge->runtime_generation;
        }
        if (bridge->buffered_bytes >= bridge->body_buffer_limit && !conn->read_paused) {
            should_pause = true;
            bridge->read_paused = true;
        }
    }

    if (should_pause) {
        conn->read_paused = true;
        stop_reading(conn);
        // Pause body timeout while app backpressure is holding reads.
        stop_timer(conn);
    } else {
        arm_timer(conn, conn->server->config.body_timeout_ms);
    }

    if (emit_data) {
        push_server_event(NK_EVENT_HTTP_SERVER_BODY_DATA, req_handle, req_id, NK_OK, gen);
    }
    return 0;
}

int cb_on_message_complete(llhttp_t *parser) noexcept {
    auto *conn = static_cast<Connection *>(parser->data);
    conn->request_complete = true;
    conn->awaiting_response_end = true;
    stop_timer(conn);

    if (conn->current_bridge) {
        bool emit_eof = false;
        nk_http_server_request req_handle = NK_INVALID_HANDLE;
        nk_request_id req_id = NK_INVALID_REQUEST_ID;
        uint64_t gen = 0;
        {
            std::lock_guard lock(conn->current_bridge->mutex);
            conn->current_bridge->body_complete = true;
            if (conn->current_bridge->has_body && !conn->current_bridge->body_data_event_pending) {
                conn->current_bridge->body_data_event_pending = true;
                emit_eof = true;
                req_handle = conn->current_bridge->request_handle;
                req_id = conn->current_bridge->request_id;
                gen = conn->current_bridge->runtime_generation;
            }
        }
        if (emit_eof) {
            push_server_event(NK_EVENT_HTTP_SERVER_BODY_DATA, req_handle, req_id, NK_OK, gen);
        }
    }

    // Pause parser so pipelined requests wait for this response to finish.
    return HPE_PAUSED;
}

void feed_input(Connection *conn, const char *data, size_t len) noexcept {
    if (!conn || conn->closing || len == 0)
        return;

    if (conn->awaiting_response_end) {
        // Pipelined bytes received while response is still in flight.
        conn->leftover_input.insert(conn->leftover_input.end(), data, data + len);
        stop_reading(conn);
        return;
    }

    const llhttp_errno_t err = llhttp_execute(&conn->parser, data, len);
    if (err == HPE_OK)
        return;

    if (err == HPE_PAUSED) {
        const char *pos = llhttp_get_error_pos(&conn->parser);
        const size_t consumed =
            (pos && pos >= data && pos <= data + len) ? static_cast<size_t>(pos - data) : len;
        if (consumed < len) {
            conn->leftover_input.insert(conn->leftover_input.end(), data + consumed, data + len);
            stop_reading(conn);
        }
        return;
    }

    // Malformed HTTP or configured limit exceeded.
    if (conn->server)
        conn->server->rejected_requests.fetch_add(1, std::memory_order_relaxed);
    const uint32_t status = conn->reject_status != 0 ? conn->reject_status : 400u;
    const nk_result reason = (status == 413u || status == 414u || status == 431u)
                                 ? static_cast<nk_result>(NK_ERROR_PAYLOAD_TOO_LARGE)
                                 : static_cast<nk_result>(NK_HTTP_ERROR_PROTOCOL);
    send_error_and_close(conn, status, reason);
}

void on_alloc(uv_handle_t *, size_t suggested_size, uv_buf_t *buf) noexcept {
    const size_t size = std::min<size_t>(suggested_size, k_read_alloc_cap);
#if defined(_WIN32)
    // The buffer belongs to an overlapped read that stays pending.
    buf->base = new char[size];
#else
    // libuv calls on_read right after the read, on the loop's one thread: no two reads overlap.
    static char slab[k_read_alloc_cap];
    buf->base = slab;
#endif
    buf->len = static_cast<unsigned int>(size);
}

void on_read(uv_stream_t *stream, ssize_t nread, const uv_buf_t *buf) noexcept {
    auto *conn = static_cast<Connection *>(stream->data);
#if defined(_WIN32)
    const std::unique_ptr<char[]> guard(buf ? buf->base : nullptr);
#endif

    if (!conn || conn->closing)
        return;

    if (nread > 0) {
        feed_input(conn, buf->base, static_cast<size_t>(nread));
    } else if (nread < 0) {
        // UV_EOF or socket reset.
        const nk_result r = (nread == UV_EOF && !conn->current_bridge)
                                ? static_cast<nk_result>(NK_OK)
                                : static_cast<nk_result>(NK_HTTP_ERROR_CONNECTION);
        begin_close(conn, r);
    }
}

void start_reading(Connection *conn) noexcept {
    if (!conn || conn->closing || conn->read_active)
        return;
    if (uv_read_start(reinterpret_cast<uv_stream_t *>(&conn->tcp), on_alloc, on_read) == 0)
        conn->read_active = true;
}

void stop_reading(Connection *conn) noexcept {
    if (!conn || !conn->read_active)
        return;
    uv_read_stop(reinterpret_cast<uv_stream_t *>(&conn->tcp));
    conn->read_active = false;
}

// Store a heap-allocated shared_ptr<ServerState> in listener.data so callbacks always hold strong
// ref.
struct ListenerBox {
    std::shared_ptr<ServerState> server;
};

void on_listener_closed(uv_handle_t *handle) noexcept {
    auto *box = static_cast<ListenerBox *>(handle->data);
    if (!box)
        return;
    auto server = std::move(box->server);
    delete box;
    handle->data = nullptr;
    if (server) {
        server->listener_closed = true;
        notify_server_close_if_done(server);
    }
}

void on_rejected_tcp_closed(uv_handle_t *handle) noexcept {
    delete reinterpret_cast<uv_tcp_t *>(handle);
}

void on_accept_connection(uv_stream_t *listener, int status) noexcept {
    auto *box = static_cast<ListenerBox *>(listener->data);
    if (!box || !box->server || box->server->closing || status < 0)
        return;
    auto server = box->server;
    auto *loop = nk::io::IoLoop::instance().loop();

    if (server->active_connections.load(std::memory_order_relaxed) >=
        server->config.max_connections) {
        server->rejected_requests.fetch_add(1, std::memory_order_relaxed);
        auto *drop = new uv_tcp_t();
        if (uv_tcp_init(loop, drop) == 0) {
            (void)uv_accept(listener, reinterpret_cast<uv_stream_t *>(drop));
            uv_close(reinterpret_cast<uv_handle_t *>(drop), on_rejected_tcp_closed);
        } else {
            delete drop;
        }
        return;
    }

    auto *conn = new Connection();
    conn->server = server;
    server->live_connection_objects.fetch_add(1, std::memory_order_relaxed);

    if (uv_tcp_init(loop, &conn->tcp) != 0) {
        delete conn;
        server->live_connection_objects.fetch_sub(1, std::memory_order_acq_rel);
        notify_server_close_if_done(server);
        return;
    }
    conn->tcp.data = conn;
    ++conn->open_handles;

    if (uv_accept(listener, reinterpret_cast<uv_stream_t *>(&conn->tcp)) != 0) {
        conn->closing = true;
        conn->timer_closing = true;
        conn->sse_timer_closing = true;
        close_tcp_handle(conn);
        return;
    }

    uv_tcp_nodelay(&conn->tcp, 1);

    if (uv_timer_init(loop, &conn->timer) != 0) {
        conn->closing = true;
        conn->timer_closing = true;
        conn->sse_timer_closing = true;
        close_tcp_handle(conn);
        return;
    }
    conn->timer.data = conn;
    ++conn->open_handles;

    if (uv_timer_init(loop, &conn->sse_timer) != 0) {
        conn->closing = true;
        conn->sse_timer_closing = true;
        conn->timer_closing = true;
        uv_close(reinterpret_cast<uv_handle_t *>(&conn->timer), on_handle_closed);
        close_tcp_handle(conn);
        return;
    }
    conn->sse_timer.data = conn;
    ++conn->open_handles;

    // Extract remote address & port.
    sockaddr_storage peer{};
    int peer_len = sizeof(peer);
    if (uv_tcp_getpeername(&conn->tcp, reinterpret_cast<sockaddr *>(&peer), &peer_len) == 0) {
        char ip[64] = {};
        if (peer.ss_family == AF_INET) {
            const auto *sin = reinterpret_cast<const sockaddr_in *>(&peer);
            if (uv_ip4_name(sin, ip, sizeof(ip)) == 0)
                conn->remote_address = ip;
            conn->remote_port = ntohs(sin->sin_port);
        } else if (peer.ss_family == AF_INET6) {
            const auto *sin6 = reinterpret_cast<const sockaddr_in6 *>(&peer);
            if (uv_ip6_name(sin6, ip, sizeof(ip)) == 0)
                conn->remote_address = ip;
            conn->remote_port = ntohs(sin6->sin6_port);
        }
    }

    llhttp_settings_init(&conn->settings);
    conn->settings.on_message_begin = cb_on_message_begin;
    conn->settings.on_url = cb_on_url;
    conn->settings.on_header_field = cb_on_header_field;
    conn->settings.on_header_field_complete = cb_on_header_field_complete;
    conn->settings.on_header_value = cb_on_header_value;
    conn->settings.on_headers_complete = cb_on_headers_complete;
    conn->settings.on_body = cb_on_body;
    conn->settings.on_message_complete = cb_on_message_complete;
    llhttp_init(&conn->parser, HTTP_REQUEST, &conn->settings);
    conn->parser.data = conn;

    server->connections.insert(conn);
    server->active_connections.fetch_add(1, std::memory_order_relaxed);
    arm_timer(conn, server->config.header_timeout_ms);
    start_reading(conn);
}

std::shared_ptr<ServerState> lookup_server(nk_http_server handle) noexcept {
    auto res = nk::core::handles().get(handle, nk::core::ResourceType::http_server);
    if (!res)
        return nullptr;
    return static_cast<HttpServerResource *>(res.get())->state;
}

std::shared_ptr<RequestBridge> lookup_request(nk_http_server_request handle) noexcept {
    return std::static_pointer_cast<RequestBridge>(
        nk::core::handles().get(handle, nk::core::ResourceType::http_server_request));
}

/* The connection of a posted command's request, or null when it closed or moved on since. I/O
 * thread only. */
Connection *live_connection(const RequestBridge &bridge) noexcept {
    Connection *conn = bridge.io_conn;
    return conn && !conn->closing && conn->current_bridge.get() == &bridge ? conn : nullptr;
}

void resume_body_reads(const std::shared_ptr<void> &context, uint64_t) noexcept {
    Connection *conn = live_connection(*static_cast<RequestBridge *>(context.get()));
    if (!conn)
        return;
    conn->read_paused = false;
    arm_timer(conn, conn->server->config.body_timeout_ms);
    start_reading(conn);
}

/* Sends bridge->wire. The argument is the offset of its Connection header's value, shifted left by
 * one, and in the lowest bit whether that value is "keep-alive". */
void send_response(const std::shared_ptr<void> &context, uint64_t argument) noexcept {
    auto *bridge = static_cast<RequestBridge *>(context.get());
    Connection *conn = live_connection(*bridge);
    if (!conn)
        return;
    bool keep = (argument & 1u) != 0;
    if (keep && bridge->has_body) {
        bool body_complete = false;
        {
            std::lock_guard lock(bridge->mutex);
            body_complete = bridge->body_complete;
        }
        if (!body_complete) {
            // The rest of the body is still on its way: the connection can't be used again.
            keep = false;
            constexpr std::string_view k_keep = "keep-alive";
            constexpr std::string_view k_close = "close";
            const auto value = bridge->wire.begin() + static_cast<std::ptrdiff_t>(argument >> 1u);
            bridge->wire.erase(std::copy(k_close.begin(), k_close.end(), value),
                               value + static_cast<std::ptrdiff_t>(k_keep.size()));
        }
    }
    if (!keep)
        conn->force_close = true;
    queue_raw_write(conn, std::move(bridge->wire), nullptr, 0, true, false);
}

void end_stream(const std::shared_ptr<void> &context, uint64_t chunked) noexcept {
    Connection *conn = live_connection(*static_cast<RequestBridge *>(context.get()));
    if (!conn)
        return;
    stop_sse_timer(conn);
    if (chunked != 0)
        queue_raw_write(conn, {'0', '\r', '\n', '\r', '\n'}, nullptr, 0, true, false);
    else
        finish_response(conn);
}

void abort_request(const std::shared_ptr<void> &context, uint64_t) noexcept {
    if (Connection *conn = live_connection(*static_cast<RequestBridge *>(context.get())))
        begin_close(conn, NK_HTTP_ERROR_CANCELED);
}

void destroy_server_state(const std::shared_ptr<ServerState> &server) noexcept {
    if (!server)
        return;

    nk::io::IoLoop::instance().run_sync([server] {
        if (server->closing)
            return;
        server->closing = true;

        std::vector<Connection *> live(server->connections.begin(), server->connections.end());
        for (Connection *conn : live)
            begin_close(conn, NK_HTTP_ERROR_CANCELED);

        if (server->listener_initialized && !server->listener_closed &&
            !uv_is_closing(reinterpret_cast<uv_handle_t *>(&server->listener))) {
            uv_close(reinterpret_cast<uv_handle_t *>(&server->listener), on_listener_closed);
        } else {
            server->listener_closed = true;
            notify_server_close_if_done(server);
        }
    });

    std::unique_lock lock(server->close_mutex);
    server->close_cv.wait(lock, [&server] {
        return server->listener_closed &&
               server->live_connection_objects.load(std::memory_order_acquire) == 0;
    });
}

} // namespace

namespace nk::http_server {

nk_capabilities capabilities() noexcept {
    return NK_CAP_HTTP_SERVER;
}

void shutdown() noexcept {
    std::vector<nk_http_server> handles;
    {
        std::lock_guard lock(g_servers_mutex);
        handles.assign(g_active_servers.begin(), g_active_servers.end());
        g_active_servers.clear();
    }
    for (nk_http_server h : handles) {
        auto server = lookup_server(h);
        nk::core::handles().erase(h, nk::core::ResourceType::http_server);
        destroy_server_state(server);
    }
}

} // namespace nk::http_server

// ---------------------------------------------------------------------------
// Public C ABI
// ---------------------------------------------------------------------------

extern "C" {

nk_result NK_CALL nk_http_server_create(const nk_http_server_options *options,
                                        nk_http_server *out_server) {
    return nk::core::result_boundary("nk_http_server", [&]() -> nk_result {
        nk::core::clear_error();
        if (!out_server)
            return fail(NK_ERROR_INVALID_ARGUMENT, "out_server is null");
        *out_server = NK_INVALID_HANDLE;
        if (!options || options->struct_size < sizeof(nk_http_server_options))
            return fail(NK_ERROR_INVALID_ARGUMENT,
                        "nk_http_server_options is missing or too small");
        const uint64_t generation = nk::core::runtime_generation();
        if (generation == 0)
            return fail(NK_ERROR_NOT_INITIALIZED, "NativeKit is not initialized");

        ServerConfig cfg;
        cfg.flags = options->flags;
        if (options->bind_host && options->bind_host[0] != '\0')
            cfg.bind_host = options->bind_host;
        cfg.port = options->port;
        if (options->backlog != 0)
            cfg.backlog = options->backlog;
        if (options->max_connections != 0)
            cfg.max_connections = options->max_connections;
        if (options->max_request_line_bytes != 0)
            cfg.max_request_line_bytes = options->max_request_line_bytes;
        if (options->max_header_bytes != 0)
            cfg.max_header_bytes = options->max_header_bytes;
        if (options->max_header_count != 0)
            cfg.max_header_count = options->max_header_count;
        if (options->max_body_bytes != 0)
            cfg.max_body_bytes = options->max_body_bytes;
        if (options->body_buffer_bytes != 0)
            cfg.body_buffer_bytes = options->body_buffer_bytes;
        if (options->response_high_water_bytes != 0)
            cfg.response_high_water_bytes = options->response_high_water_bytes;
        if (options->header_timeout_ms != 0)
            cfg.header_timeout_ms = options->header_timeout_ms;
        if (options->idle_timeout_ms != 0)
            cfg.idle_timeout_ms = options->idle_timeout_ms;
        if (options->body_timeout_ms != 0)
            cfg.body_timeout_ms = options->body_timeout_ms;
        cfg.sse_keepalive_ms = options->sse_keepalive_ms;

        // Parse bind address up front to fail fast on invalid host literals.
        sockaddr_storage addr{};
        bool is_ipv6 = false;
        if (uv_ip4_addr(cfg.bind_host.c_str(), cfg.port, reinterpret_cast<sockaddr_in *>(&addr)) ==
            0) {
            is_ipv6 = false;
        } else if (uv_ip6_addr(cfg.bind_host.c_str(), cfg.port,
                               reinterpret_cast<sockaddr_in6 *>(&addr)) == 0) {
            is_ipv6 = true;
        } else {
            return fail(NK_ERROR_INVALID_ARGUMENT, "bind_host must be an IPv4 or IPv6 literal");
        }
        (void)is_ipv6;

        const nk_result loop_status = nk::io::IoLoop::instance().ensure_started();
        if (loop_status != NK_OK)
            return loop_status;

        auto server = std::make_shared<ServerState>();
        server->config = std::move(cfg);
        server->runtime_generation = generation;

        auto resource = std::make_shared<HttpServerResource>();
        resource->state = server;
        const nk_http_server handle =
            nk::core::handles().insert(nk::core::ResourceType::http_server, resource);
        if (handle == NK_INVALID_HANDLE)
            return fail(NK_ERROR_OUT_OF_MEMORY, "failed to allocate HTTP server handle");
        server->handle = handle;

        int uv_err = 0;
        const nk_result sync_status = nk::io::IoLoop::instance().run_sync([&] {
            auto *loop = nk::io::IoLoop::instance().loop();
            uv_err = uv_tcp_init(loop, &server->listener);
            if (uv_err != 0)
                return;
            server->listener_initialized = true;
            auto *box = new ListenerBox{server};
            server->listener.data = box;

            const auto *address = reinterpret_cast<const sockaddr *>(&addr);
            const bool share_port = (server->config.flags & NK_HTTP_SERVER_REUSE_PORT) != 0;
            uv_err = uv_tcp_bind(&server->listener, address, share_port ? UV_TCP_REUSEPORT : 0);
            // The kernel doesn't spread connections here: the port is this server's alone.
            if (share_port && uv_err == UV_ENOTSUP)
                uv_err = uv_tcp_bind(&server->listener, address, 0);
            if (uv_err == 0) {
                uv_err = uv_listen(reinterpret_cast<uv_stream_t *>(&server->listener),
                                   static_cast<int>(server->config.backlog), on_accept_connection);
            }
            if (uv_err != 0) {
                server->closing = true;
                uv_close(reinterpret_cast<uv_handle_t *>(&server->listener), on_listener_closed);
                return;
            }

            sockaddr_storage bound{};
            int bound_len = sizeof(bound);
            if (uv_tcp_getsockname(&server->listener, reinterpret_cast<sockaddr *>(&bound),
                                   &bound_len) == 0) {
                if (bound.ss_family == AF_INET)
                    server->bound_port =
                        ntohs(reinterpret_cast<const sockaddr_in *>(&bound)->sin_port);
                else if (bound.ss_family == AF_INET6)
                    server->bound_port =
                        ntohs(reinterpret_cast<const sockaddr_in6 *>(&bound)->sin6_port);
            }
        });

        if (sync_status != NK_OK || uv_err != 0) {
            if (server->listener_initialized) {
                std::unique_lock lock(server->close_mutex);
                server->close_cv.wait(lock, [&server] { return server->listener_closed.load(); });
            }
            nk::core::handles().erase(handle, nk::core::ResourceType::http_server);
            if (uv_err == UV_EADDRINUSE)
                return fail(NK_HTTP_SERVER_ERROR_ADDRESS_IN_USE,
                            "HTTP server port is already in use");
            if (uv_err == UV_EACCES)
                return fail(NK_ERROR_PERMISSION_DENIED,
                            "permission denied binding HTTP server port");
            return fail(NK_HTTP_ERROR_CONNECTION,
                        uv_err != 0 ? uv_strerror(uv_err) : "failed to start HTTP server");
        }

        {
            std::lock_guard lock(g_servers_mutex);
            g_active_servers.insert(handle);
        }

        *out_server = handle;
        return NK_OK;
    });
}

nk_result NK_CALL nk_http_server_destroy(nk_http_server handle) {
    return nk::core::result_boundary("nk_http_server", [&]() -> nk_result {
        nk::core::clear_error();
        auto server = lookup_server(handle);
        if (!server)
            return fail(NK_ERROR_INVALID_HANDLE, "invalid HTTP server handle");
        {
            std::lock_guard lock(g_servers_mutex);
            g_active_servers.erase(handle);
        }
        nk::core::handles().erase(handle, nk::core::ResourceType::http_server);
        destroy_server_state(server);
        return NK_OK;
    });
}

nk_result NK_CALL nk_http_server_info_get(nk_http_server handle, nk_http_server_info *out_info) {
    return nk::core::result_boundary("nk_http_server", [&]() -> nk_result {
        nk::core::clear_error();
        if (!out_info || out_info->struct_size < sizeof(nk_http_server_info))
            return fail(NK_ERROR_INVALID_ARGUMENT, "nk_http_server_info is missing or too small");
        auto server = lookup_server(handle);
        if (!server)
            return fail(NK_ERROR_INVALID_HANDLE, "invalid HTTP server handle");

        const uint32_t sz = out_info->struct_size;
        *out_info = {};
        out_info->struct_size = sz;
        out_info->bound_port = server->bound_port;
        out_info->active_connections = server->active_connections.load(std::memory_order_relaxed);
        out_info->total_requests = server->total_requests.load(std::memory_order_relaxed);
        out_info->rejected_requests = server->rejected_requests.load(std::memory_order_relaxed);
        return NK_OK;
    });
}

nk_result NK_CALL nk_http_server_event_request(const nk_event *event,
                                               nk_http_server_request_info *out_info) {
    return nk::core::result_boundary("nk_http_server", [&]() -> nk_result {
        nk::core::clear_error();
        if (!event || !out_info || out_info->struct_size < sizeof(nk_http_server_request_info))
            return fail(NK_ERROR_INVALID_ARGUMENT, "invalid HTTP server request event arguments");
        if (event->kind != NK_EVENT_HTTP_SERVER_REQUEST)
            return fail(NK_ERROR_INVALID_ARGUMENT, "event is not NK_EVENT_HTTP_SERVER_REQUEST");
        if (!event->data || event->data_size < sizeof(WireRequest))
            return fail(NK_ERROR_INVALID_DATA, "HTTP server request event payload is truncated");

        WireRequest wire{};
        std::memcpy(&wire, event->data, sizeof(wire));
        if (wire.magic != k_wire_magic || wire.version != k_wire_version)
            return fail(NK_ERROR_INVALID_DATA,
                        "HTTP server request event payload header is invalid");

        const auto in_bounds = [total = event->data_size](uint64_t off, uint64_t len) {
            return off <= total && len <= total - off;
        };
        if (!in_bounds(wire.target_offset, wire.target_size) || wire.path_size > wire.target_size ||
            !in_bounds(wire.query_offset, wire.query_size) ||
            !in_bounds(wire.remote_address_offset, wire.remote_address_size) ||
            !in_bounds(wire.headers_offset, wire.headers_size)) {
            return fail(NK_ERROR_INVALID_DATA, "HTTP server request event bounds are invalid");
        }

        const auto *base = static_cast<const char *>(event->data);
        const uint32_t sz = out_info->struct_size;
        *out_info = {};
        out_info->struct_size = sz;
        out_info->request = wire.request;
        out_info->method = wire.method;
        out_info->flags = wire.flags;
        out_info->http_major = wire.http_major;
        out_info->http_minor = wire.http_minor;
        out_info->header_count = wire.header_count;
        out_info->content_length = wire.content_length;
        out_info->target = base + wire.target_offset;
        out_info->target_size = wire.target_size;
        out_info->path = base + wire.target_offset;
        out_info->path_size = wire.path_size;
        out_info->query = base + wire.query_offset;
        out_info->query_size = wire.query_size;
        out_info->remote_address = base + wire.remote_address_offset;
        out_info->remote_address_size = wire.remote_address_size;
        out_info->remote_port = wire.remote_port;
        out_info->headers = base + wire.headers_offset;
        out_info->headers_size = wire.headers_size;
        return NK_OK;
    });
}

nk_result NK_CALL nk_http_server_request_header(const nk_http_server_request_info *info,
                                                uint32_t index, nk_http_header *out_header) {
    return nk::core::result_boundary("nk_http_server", [&]() -> nk_result {
        nk::core::clear_error();
        if (!info || !out_header)
            return fail(NK_ERROR_INVALID_ARGUMENT, "invalid HTTP server header query arguments");
        if (index >= info->header_count)
            return fail(NK_ERROR_INVALID_ARGUMENT, "HTTP server request header index out of range");
        const uint64_t table_bytes = uint64_t(info->header_count) * sizeof(WireHeader);
        if (!info->headers || info->headers_size < table_bytes)
            return fail(NK_ERROR_INVALID_DATA, "HTTP server header table is invalid");

        const auto *base = static_cast<const char *>(info->headers);
        WireHeader wh{};
        std::memcpy(&wh, base + uint64_t(index) * sizeof(WireHeader), sizeof(wh));
        if (wh.name_offset > info->headers_size ||
            wh.name_size > info->headers_size - wh.name_offset ||
            wh.value_offset > info->headers_size ||
            wh.value_size > info->headers_size - wh.value_offset) {
            return fail(NK_ERROR_INVALID_DATA, "HTTP server header entry is out of bounds");
        }
        out_header->name = base + wh.name_offset;
        out_header->name_size = static_cast<uint32_t>(wh.name_size);
        out_header->value = base + wh.value_offset;
        out_header->value_size = static_cast<uint32_t>(wh.value_size);
        return NK_OK;
    });
}

nk_result NK_CALL nk_http_server_request_find_header(const nk_http_server_request_info *info,
                                                     const char *name, nk_http_header *out_header) {
    return nk::core::result_boundary("nk_http_server", [&]() -> nk_result {
        nk::core::clear_error();
        if (!info || !name || !out_header)
            return fail(NK_ERROR_INVALID_ARGUMENT, "invalid HTTP server header lookup arguments");
        const std::string_view target(name);
        for (uint32_t i = 0; i < info->header_count; ++i) {
            nk_http_header hdr{};
            const nk_result r = nk_http_server_request_header(info, i, &hdr);
            if (r != NK_OK)
                return r;
            if (iequals_ascii(std::string_view(hdr.name, hdr.name_size), target)) {
                *out_header = hdr;
                return NK_OK;
            }
        }
        return NK_ERROR_NOT_FOUND;
    });
}

nk_result NK_CALL nk_http_server_body_info_get(nk_http_server_request handle,
                                               nk_http_server_body_info *out_info) {
    return nk::core::result_boundary("nk_http_server", [&]() -> nk_result {
        nk::core::clear_error();
        if (!out_info || out_info->struct_size < sizeof(nk_http_server_body_info))
            return fail(NK_ERROR_INVALID_ARGUMENT,
                        "nk_http_server_body_info is missing or too small");
        auto bridge = lookup_request(handle);
        if (!bridge)
            return fail(NK_ERROR_INVALID_HANDLE, "invalid HTTP server request handle");

        const uint32_t sz = out_info->struct_size;
        *out_info = {};
        out_info->struct_size = sz;

        std::lock_guard lock(bridge->mutex);
        nk_http_server_body_flags flags = 0;
        if (bridge->buffered_bytes > 0)
            flags |= NK_HTTP_SERVER_BODY_DATA_AVAILABLE;
        if (bridge->body_complete)
            flags |= NK_HTTP_SERVER_BODY_COMPLETE;
        if (bridge->body_closed)
            flags |= NK_HTTP_SERVER_BODY_CLOSED;
        if (bridge->body_failed)
            flags |= NK_HTTP_SERVER_BODY_FAILED;
        out_info->flags = flags;
        out_info->buffered_bytes = bridge->buffered_bytes;
        out_info->received_bytes = bridge->received_bytes;
        out_info->content_length = bridge->content_length;
        out_info->result = bridge->body_result;
        return NK_OK;
    });
}

nk_result NK_CALL nk_http_server_body_read(nk_http_server_request handle, uint8_t *buffer,
                                           uint64_t size, uint64_t *out_read) {
    return nk::core::result_boundary("nk_http_server", [&]() -> nk_result {
        nk::core::clear_error();
        if ((!buffer && size != 0) || !out_read)
            return fail(NK_ERROR_INVALID_ARGUMENT, "invalid HTTP server body read arguments");
        *out_read = 0;
        auto bridge = lookup_request(handle);
        if (!bridge)
            return fail(NK_ERROR_INVALID_HANDLE, "invalid HTTP server request handle");

        bool should_resume_io = false;
        {
            std::lock_guard lock(bridge->mutex);
            if (size == 0)
                return NK_OK;
            if (bridge->buffered_bytes == 0) {
                if (bridge->body_failed)
                    return bridge->body_result != NK_OK ? bridge->body_result
                                                        : NK_HTTP_ERROR_CONNECTION;
                if (bridge->body_complete || bridge->body_closed)
                    return NK_OK; // EOF (*out_read == 0)
                return NK_HTTP_ERROR_WOULD_BLOCK;
            }

            uint8_t *dst = buffer;
            while (size > 0 && !bridge->body_chunks.empty()) {
                auto &chunk = bridge->body_chunks.front();
                const uint64_t left = chunk.data.size() - chunk.read_offset;
                const uint64_t amount = std::min(size, left);
                std::memcpy(dst, chunk.data.data() + chunk.read_offset,
                            static_cast<size_t>(amount));
                dst += amount;
                size -= amount;
                *out_read += amount;
                bridge->buffered_bytes -= amount;
                if (amount == left)
                    bridge->body_chunks.pop_front();
                else
                    chunk.read_offset += static_cast<size_t>(amount);
            }
            if (bridge->buffered_bytes == 0)
                bridge->body_data_event_pending = false;

            if (bridge->read_paused && !bridge->body_complete && !bridge->connection_closed &&
                bridge->buffered_bytes <= bridge->body_buffer_limit / 2) {
                bridge->read_paused = false;
                should_resume_io = true;
            }
        }

        if (should_resume_io)
            nk::io::IoLoop::instance().post(resume_body_reads, bridge);
        return NK_OK;
    });
}

nk_result NK_CALL nk_http_server_respond(nk_http_server_request handle,
                                         const nk_http_server_response *response) {
    return nk::core::result_boundary("nk_http_server", [&]() -> nk_result {
        nk::core::clear_error();
        if (!response || response->struct_size < sizeof(nk_http_server_response))
            return fail(NK_ERROR_INVALID_ARGUMENT,
                        "nk_http_server_response is missing or too small");
        if (response->status_code < 100 || response->status_code > 599)
            return fail(NK_ERROR_INVALID_ARGUMENT, "HTTP response status_code must be 100..599");
        if (response->body_size > 0 && !response->body)
            return fail(NK_ERROR_INVALID_ARGUMENT,
                        "HTTP response body is null with non-zero body_size");

        if (!valid_user_headers(response->headers, response->header_count))
            return fail(NK_ERROR_INVALID_ARGUMENT, "HTTP response headers are invalid");

        auto bridge = lookup_request(handle);
        if (!bridge)
            return fail(NK_ERROR_INVALID_HANDLE, "invalid HTTP server request handle");

        {
            std::lock_guard lock(bridge->mutex);
            if (bridge->connection_closed)
                return fail(NK_HTTP_SERVER_ERROR_CLOSED, "HTTP client connection is closed");
            if (bridge->response_started)
                return fail(NK_ERROR_INVALID_REQUEST,
                            "response was already started for this request");
            bridge->response_started = true;
            bridge->response_streaming = false;
        }

        // Formatted here, once, into the connection's recycled buffer. Only an unfinished request
        // body changes the I/O thread's mind about the Connection header.
        const uint32_t status_code = response->status_code;
        const bool keep = bridge->keep_alive && (response->flags & NK_HTTP_SERVER_RESP_CLOSE) == 0;
        const bool may_have_body = status_code != 204 && status_code != 304;
        const bool send_body = may_have_body && response->body_size > 0 && !bridge->is_head;
        auto &wire = bridge->wire;
        wire.clear();
        wire.reserve(256u + (send_body ? static_cast<size_t>(response->body_size) : 0u));
        append_status_line(wire, status_code);
        for (uint32_t i = 0; i < response->header_count; ++i) {
            const auto &h = response->headers[i];
            const std::string_view name(h.name, h.name_size);
            if (!is_framing_header(name))
                append_header_line(wire, name, {h.value ? h.value : "", h.value_size});
        }
        if (may_have_body) {
            append_str(wire, "Content-Length: ");
            append_u64(wire, response->body_size);
            append_str(wire, "\r\n");
        }
        append_str(wire, "Connection: ");
        const uint64_t connection_value = wire.size();
        append_str(wire, keep ? "keep-alive\r\n\r\n" : "close\r\n\r\n");
        if (send_body) {
            const auto *body = static_cast<const char *>(static_cast<const void *>(response->body));
            wire.insert(wire.end(), body, body + response->body_size);
        }

        const nk_result post_err = nk::io::IoLoop::instance().post(
            send_response, std::move(bridge), (connection_value << 1u) | (keep ? 1u : 0u));
        if (post_err != NK_OK)
            return fail(NK_HTTP_SERVER_ERROR_CLOSED, "I/O loop is not running");
        return NK_OK;
    });
}

nk_result NK_CALL nk_http_server_stream_begin(nk_http_server_request handle,
                                              const nk_http_server_stream_options *options) {
    return nk::core::result_boundary("nk_http_server", [&]() -> nk_result {
        nk::core::clear_error();
        if (!options || options->struct_size < sizeof(nk_http_server_stream_options))
            return fail(NK_ERROR_INVALID_ARGUMENT,
                        "nk_http_server_stream_options is missing or too small");
        const uint32_t status_code = options->status_code == 0 ? 200u : options->status_code;
        if (status_code < 100 || status_code > 599)
            return fail(NK_ERROR_INVALID_ARGUMENT, "HTTP stream status_code must be 100..599");

        std::vector<OwnedHeader> headers;
        if (!copy_user_headers(options->headers, options->header_count, headers))
            return fail(NK_ERROR_INVALID_ARGUMENT, "HTTP stream headers are invalid");

        auto bridge = lookup_request(handle);
        if (!bridge)
            return fail(NK_ERROR_INVALID_HANDLE, "invalid HTTP server request handle");

        const bool is_sse = (options->flags & NK_HTTP_SERVER_STREAM_SSE) != 0;
        const bool known_len = (options->content_length != NK_HTTP_CONTENT_LENGTH_UNKNOWN) &&
                               (options->flags & NK_HTTP_SERVER_STREAM_CHUNKED) == 0 && !is_sse;
        const bool use_chunked = !known_len;
        const bool close_flag = (options->flags & NK_HTTP_SERVER_STREAM_CLOSE) != 0;
        const uint64_t content_length = options->content_length;
        const uint32_t sse_keepalive_ms = options->sse_keepalive_ms;

        {
            std::lock_guard lock(bridge->mutex);
            if (bridge->connection_closed)
                return fail(NK_HTTP_SERVER_ERROR_CLOSED, "HTTP client connection is closed");
            if (bridge->response_started)
                return fail(NK_ERROR_INVALID_REQUEST,
                            "response was already started for this request");
            bridge->response_started = true;
            bridge->response_streaming = true;
            bridge->response_chunked = use_chunked;
            bridge->response_sse = is_sse;
        }

        const nk_result post_err = nk::io::IoLoop::instance().post(
            [bridge, status_code, is_sse, use_chunked, known_len, close_flag, content_length,
             sse_keepalive_ms, headers = std::move(headers)]() mutable {
                Connection *conn = live_connection(*bridge);
                if (!conn)
                    return;

                if (close_flag)
                    conn->force_close = true;
                const bool keep = conn->keep_alive && !conn->force_close;

                std::vector<char> wire;
                wire.reserve(512);
                append_status_line(wire, status_code);
                for (const auto &h : headers) {
                    if (is_framing_header(h.name))
                        continue;
                    append_header_line(wire, h.name, h.value);
                }
                if (is_sse) {
                    if (!has_header(headers, "Content-Type"))
                        append_header_line(wire, "Content-Type", "text/event-stream");
                    if (!has_header(headers, "Cache-Control"))
                        append_header_line(wire, "Cache-Control", "no-cache");
                }
                if (use_chunked) {
                    append_header_line(wire, "Transfer-Encoding", "chunked");
                } else if (known_len) {
                    append_str(wire, "Content-Length: ");
                    append_u64(wire, content_length);
                    append_str(wire, "\r\n");
                }
                append_header_line(wire, "Connection", keep ? "keep-alive" : "close");
                append_str(wire, "\r\n");

                if (is_sse) {
                    stop_timer(conn);
                    conn->sse_active = true;
                    conn->sse_chunked = use_chunked;
                    conn->sse_interval_ms = sse_keepalive_ms != 0
                                                ? sse_keepalive_ms
                                                : conn->server->config.sse_keepalive_ms;
                    arm_sse_keepalive(conn);
                }

                queue_raw_write(conn, std::move(wire), bridge, 0, false, false);
            });
        if (post_err != NK_OK)
            return fail(NK_HTTP_SERVER_ERROR_CLOSED, "I/O loop is not running");
        return NK_OK;
    });
}

nk_result NK_CALL nk_http_server_stream_write(nk_http_server_request handle, const void *data,
                                              uint64_t size) {
    return nk::core::result_boundary("nk_http_server", [&]() -> nk_result {
        nk::core::clear_error();
        if (size > 0 && !data)
            return fail(NK_ERROR_INVALID_ARGUMENT, "stream write data is null with non-zero size");
        auto bridge = lookup_request(handle);
        if (!bridge)
            return fail(NK_ERROR_INVALID_HANDLE, "invalid HTTP server request handle");
        if (size == 0)
            return NK_OK;

        bool chunked = false;
        uint64_t framed_size = size;
        {
            std::lock_guard lock(bridge->mutex);
            if (bridge->connection_closed)
                return fail(NK_HTTP_SERVER_ERROR_CLOSED, "HTTP client connection is closed");
            if (!bridge->response_started || !bridge->response_streaming || bridge->response_ended)
                return fail(NK_ERROR_INVALID_REQUEST,
                            "request does not have an active response stream");
            if (bridge->pending_write_bytes >= bridge->high_water_bytes) {
                bridge->write_drain_needed = true;
                return NK_HTTP_ERROR_WOULD_BLOCK;
            }
            chunked = bridge->response_chunked;
            framed_size = chunked ? (size + 24u) : size;
            bridge->pending_write_bytes += framed_size;
        }

        std::vector<char> wire;
        if (chunked) {
            wire.reserve(static_cast<size_t>(size) + 24u);
            append_hex_chunk_header(wire, size);
            const auto *bytes = static_cast<const char *>(data);
            wire.insert(wire.end(), bytes, bytes + size);
            append_str(wire, "\r\n");
        } else {
            wire.resize(static_cast<size_t>(size));
            std::memcpy(wire.data(), data, static_cast<size_t>(size));
        }

        const nk_result post_err = nk::io::IoLoop::instance().post(
            [bridge, wire = std::move(wire), framed_size]() mutable {
                Connection *conn = live_connection(*bridge);
                if (!conn) {
                    release_pending_write(*bridge, framed_size);
                    return;
                }
                if (conn->sse_active && conn->sse_interval_ms > 0)
                    arm_sse_keepalive(conn);
                queue_raw_write(conn, std::move(wire), bridge, framed_size, false, false);
            });
        if (post_err != NK_OK) {
            release_pending_write(*bridge, framed_size);
            return fail(NK_HTTP_SERVER_ERROR_CLOSED, "I/O loop is not running");
        }
        return NK_OK;
    });
}

nk_result NK_CALL nk_http_server_sse_send(nk_http_server_request handle, const char *event_name,
                                          const char *event_id, const char *data) {
    return nk::core::result_boundary("nk_http_server", [&]() -> nk_result {
        nk::core::clear_error();
        if (!data)
            return fail(NK_ERROR_INVALID_ARGUMENT, "SSE data is null");
        if (event_name && has_ctl_or_crlf(event_name))
            return fail(NK_ERROR_INVALID_ARGUMENT, "SSE event_name must not contain CR/LF");
        if (event_id && has_ctl_or_crlf(event_id))
            return fail(NK_ERROR_INVALID_ARGUMENT, "SSE event_id must not contain CR/LF");

        std::string payload;
        if (event_name && event_name[0] != '\0') {
            payload += "event: ";
            payload += event_name;
            payload += "\n";
        }
        if (event_id && event_id[0] != '\0') {
            payload += "id: ";
            payload += event_id;
            payload += "\n";
        }
        std::string_view sv(data);
        size_t start = 0;
        for (;;) {
            const size_t nl = sv.find('\n', start);
            std::string_view line =
                (nl == std::string_view::npos) ? sv.substr(start) : sv.substr(start, nl - start);
            if (!line.empty() && line.back() == '\r')
                line.remove_suffix(1);
            payload += "data: ";
            payload.append(line.data(), line.size());
            payload += "\n";
            if (nl == std::string_view::npos)
                break;
            start = nl + 1;
        }
        payload += "\n";
        return nk_http_server_stream_write(handle, payload.data(), payload.size());
    });
}

nk_result NK_CALL nk_http_server_stream_end(nk_http_server_request handle) {
    return nk::core::result_boundary("nk_http_server", [&]() -> nk_result {
        nk::core::clear_error();
        auto bridge = lookup_request(handle);
        if (!bridge)
            return fail(NK_ERROR_INVALID_HANDLE, "invalid HTTP server request handle");

        bool chunked = false;
        {
            std::lock_guard lock(bridge->mutex);
            if (bridge->connection_closed)
                return fail(NK_HTTP_SERVER_ERROR_CLOSED, "HTTP client connection is closed");
            if (!bridge->response_started || !bridge->response_streaming || bridge->response_ended)
                return fail(NK_ERROR_INVALID_REQUEST,
                            "request does not have an active response stream");
            bridge->response_ended = true;
            chunked = bridge->response_chunked;
        }

        const nk_result post_err =
            nk::io::IoLoop::instance().post(end_stream, std::move(bridge), chunked ? 1u : 0u);
        if (post_err != NK_OK)
            return fail(NK_HTTP_SERVER_ERROR_CLOSED, "I/O loop is not running");
        return NK_OK;
    });
}

nk_result NK_CALL nk_http_server_respond_file(nk_http_server_request handle,
                                              const nk_http_server_file_options *options) {
    return nk::core::result_boundary("nk_http_server", [&]() -> nk_result {
        nk::core::clear_error();
        if (!options || options->struct_size < sizeof(nk_http_server_file_options))
            return fail(NK_ERROR_INVALID_ARGUMENT,
                        "nk_http_server_file_options is missing or too small");
        if (!options->file_path || options->file_path[0] == '\0')
            return fail(NK_ERROR_INVALID_ARGUMENT, "file_path is missing or empty");
        if (options->status_code != 0 && (options->status_code < 100 || options->status_code > 599))
            return fail(NK_ERROR_INVALID_ARGUMENT, "HTTP file status_code must be 0 or 100..599");
        if (options->content_type && has_ctl_or_crlf(options->content_type))
            return fail(NK_ERROR_INVALID_ARGUMENT, "content_type must not contain CR/LF");

        std::vector<OwnedHeader> headers;
        if (!copy_user_headers(options->headers, options->header_count, headers))
            return fail(NK_ERROR_INVALID_ARGUMENT, "HTTP file response headers are invalid");

        auto bridge = lookup_request(handle);
        if (!bridge)
            return fail(NK_ERROR_INVALID_HANDLE, "invalid HTTP server request handle");

        {
            std::lock_guard lock(bridge->mutex);
            if (bridge->connection_closed)
                return fail(NK_HTTP_SERVER_ERROR_CLOSED, "HTTP client connection is closed");
            if (bridge->response_started)
                return fail(NK_ERROR_INVALID_REQUEST,
                            "response was already started for this request");
            bridge->response_started = true;
            bridge->response_streaming = false;
        }

        FileSendPlan plan;
        plan.path = options->file_path;
        if (options->content_type)
            plan.content_type = options->content_type;
        plan.headers = std::move(headers);
        plan.status_code = options->status_code;
        plan.flags = options->flags;
        plan.offset = options->offset;
        plan.length = options->length;

        const nk_result post_err =
            nk::io::IoLoop::instance().post([bridge, plan = std::move(plan)]() mutable {
                Connection *conn = live_connection(*bridge);
                if (!conn)
                    return;
                conn->file_plan = std::move(plan);
                conn->file_op_pending = true;
                conn->file_req.data = conn;
                const int err =
                    uv_fs_open(nk::io::IoLoop::instance().loop(), &conn->file_req,
                               conn->file_plan.path.c_str(), UV_FS_O_RDONLY, 0, on_file_open);
                if (err != 0) {
                    conn->file_op_pending = false;
                    send_error_and_close(conn, 404, NK_ERROR_NOT_FOUND);
                }
            });
        if (post_err != NK_OK)
            return fail(NK_HTTP_SERVER_ERROR_CLOSED, "I/O loop is not running");
        return NK_OK;
    });
}

nk_result NK_CALL nk_http_server_request_abort(nk_http_server_request handle) {
    return nk::core::result_boundary("nk_http_server", [&]() -> nk_result {
        nk::core::clear_error();
        auto bridge = lookup_request(handle);
        if (!bridge)
            return fail(NK_ERROR_INVALID_HANDLE, "invalid HTTP server request handle");
        nk::core::handles().erase(handle, nk::core::ResourceType::http_server_request);
        (void)nk::io::IoLoop::instance().post(abort_request, std::move(bridge));
        return NK_OK;
    });
}

} // extern "C"
