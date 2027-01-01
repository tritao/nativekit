#ifndef NATIVEKIT_HTTP_SERVER_H
#define NATIVEKIT_HTTP_SERVER_H

#include "nativekit.h"
#include "nativekit_net.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ------------------------------------------------------------------------- */
/* Handles, flags, and errors                                                */
/* ------------------------------------------------------------------------- */

/** An HTTP/1.1 server running on NativeKit's private I/O loop (ADR 0020). */
typedef uint32_t nk_http_server NK_HANDLE NK_HANDLE_DESTROY(nk_http_server_destroy);

/** One active incoming HTTP/1.1 request/response exchange on a server, or the WebSocket it was
 * upgraded to with nk_http_server_upgrade_websocket(). */
typedef uint32_t nk_http_server_request NK_HANDLE;

/** Server-specific error codes reported via nk_result / event.result. */
typedef int32_t nk_http_server_error;
enum NK_ENUM(nk_http_server_error) {
    /** The requested bind address and port are already in use. */
    NK_HTTP_SERVER_ERROR_ADDRESS_IN_USE = -110,
    /** The underlying client connection was already closed. */
    NK_HTTP_SERVER_ERROR_CLOSED = -111
};

/** Flags for nk_http_server_options.flags. */
typedef uint32_t nk_http_server_flags;
enum NK_FLAGS(nk_http_server_flags) {
    /** Disable SO_REUSEADDR when binding the listening socket. */
    NK_HTTP_SERVER_NO_REUSE_ADDR = 1u << 0,
    /** Share the port with other servers of the same user that set this flag too, usually one in
     * each of several processes: the kernel spreads new connections over them (SO_REUSEPORT on
     * Linux, Android and DragonFly BSD, SO_REUSEPORT_LB on FreeBSD). Elsewhere, as on macOS and
     * Windows, the flag has no effect: the first server takes the port, and another gets
     * NK_HTTP_SERVER_ERROR_ADDRESS_IN_USE. */
    NK_HTTP_SERVER_REUSE_PORT = 1u << 1
};

/** Flags reported in nk_http_server_request_info.flags. */
typedef uint32_t nk_http_server_request_flags;
enum NK_FLAGS(nk_http_server_request_flags) {
    /** The client requested HTTP/1.1 keep-alive (or omitted Connection: close). */
    NK_HTTP_SERVER_REQ_KEEP_ALIVE = 1u << 0,
    /** The request carries a body (Content-Length > 0 or Transfer-Encoding: chunked). */
    NK_HTTP_SERVER_REQ_HAS_BODY = 1u << 1,
    /** The request body uses chunked transfer encoding. */
    NK_HTTP_SERVER_REQ_CHUNKED = 1u << 2,
    /** The entire request body had already arrived when headers were dispatched. */
    NK_HTTP_SERVER_REQ_BODY_COMPLETE = 1u << 3,
    /** The request is a valid RFC 6455 opening handshake: nk_http_server_upgrade_websocket()
     * accepts it. */
    NK_HTTP_SERVER_REQ_WEBSOCKET = 1u << 4
};

/** Flags reported in nk_http_server_body_info.flags. */
typedef uint32_t nk_http_server_body_flags;
enum NK_FLAGS(nk_http_server_body_flags) {
    /** At least one byte is currently buffered and ready for nk_http_server_body_read(). */
    NK_HTTP_SERVER_BODY_DATA_AVAILABLE = 1u << 0,
    /** The complete request body has been received from the client. */
    NK_HTTP_SERVER_BODY_COMPLETE = 1u << 1,
    /** The body stream was closed or abandoned before completion. */
    NK_HTTP_SERVER_BODY_CLOSED = 1u << 2,
    /** Receiving the body failed due to a protocol, limit, timeout, or connection error. */
    NK_HTTP_SERVER_BODY_FAILED = 1u << 3
};

/** Flags for nk_http_server_response.flags. */
typedef uint32_t nk_http_server_response_flags;
enum NK_FLAGS(nk_http_server_response_flags) {
    /** Close the TCP connection after sending this response instead of keeping it alive. */
    NK_HTTP_SERVER_RESP_CLOSE = 1u << 0
};

/** Flags for nk_http_server_stream_options.flags. */
typedef uint32_t nk_http_server_stream_flags;
enum NK_FLAGS(nk_http_server_stream_flags) {
    /** Frame response chunks using HTTP/1.1 Transfer-Encoding: chunked. */
    NK_HTTP_SERVER_STREAM_CHUNKED = 1u << 0,
    /** Configure the stream as Server-Sent Events (text/event-stream, keep-alive comments). */
    NK_HTTP_SERVER_STREAM_SSE = 1u << 1,
    /** Close the TCP connection after nk_http_server_stream_end(). */
    NK_HTTP_SERVER_STREAM_CLOSE = 1u << 2
};

/** Flags for nk_http_server_file_options.flags. */
typedef uint32_t nk_http_server_file_flags;
enum NK_FLAGS(nk_http_server_file_flags) {
    /** Parse and honor the incoming request's Range header (206 Partial Content / 416). */
    NK_HTTP_SERVER_FILE_HONOR_RANGE = 1u << 0,
    /** Close the TCP connection after the file transfer finishes. */
    NK_HTTP_SERVER_FILE_CLOSE = 1u << 1
};

/** The type of a WebSocket message, by its RFC 6455 opcode. */
typedef uint32_t nk_http_server_ws_opcode;
enum NK_ENUM(nk_http_server_ws_opcode) {
    /** UTF-8 text. */
    NK_HTTP_SERVER_WS_TEXT = 1,
    /** Arbitrary bytes. */
    NK_HTTP_SERVER_WS_BINARY = 2
};

/* ------------------------------------------------------------------------- */
/* Configuration, info, and event views                                      */
/* ------------------------------------------------------------------------- */

/** Server configuration copied by nk_http_server_create(). Zero selects defaults. */
typedef struct nk_http_server_options {
    uint32_t struct_size NK_STRUCT_SIZE;
    nk_http_server_flags flags;
    /** Bind IPv4/IPv6 literal (e.g. "127.0.0.1", "0.0.0.0", "::1"). NULL defaults to "127.0.0.1".
     */
    const char *bind_host NK_NULLABLE_UTF8;
    /** TCP port to listen on; 0 selects an OS-assigned ephemeral port. */
    uint16_t port;
    uint16_t reserved0;
    /** Listen backlog (0 defaults to 512). */
    uint32_t backlog;
    /** Maximum concurrent TCP connections (0 defaults to 4096). */
    uint32_t max_connections;
    /** Maximum request-line URL bytes enforced in llhttp (0 defaults to 8192). */
    uint32_t max_request_line_bytes;
    /** Maximum total header bytes enforced in llhttp (0 defaults to 32768). */
    uint32_t max_header_bytes;
    /** Maximum header field count enforced in llhttp (0 defaults to 100). */
    uint32_t max_header_count;
    uint32_t reserved1;
    /** Maximum request body bytes (0 defaults to 16 MiB; UINT64_MAX disables the cap). */
    uint64_t max_body_bytes;
    /** Per-request bounded pull-stream buffer size before read backpressure (0 defaults to 64 KiB).
     */
    uint64_t body_buffer_bytes;
    /** Per-connection streamed write high-water mark before WOULD_BLOCK (0 defaults to 256 KiB). */
    uint64_t response_high_water_bytes;
    /** Timeout in ms to finish receiving request headers (0 defaults to 10000). */
    uint32_t header_timeout_ms;
    /** Keep-alive idle timeout in ms between requests (0 defaults to 60000). */
    uint32_t idle_timeout_ms;
    /** Timeout in ms waiting for request body progress (0 defaults to 30000). */
    uint32_t body_timeout_ms;
    /** Default SSE keep-alive comment interval in ms (0 disables automatic comments). */
    uint32_t sse_keepalive_ms;
    uint64_t reserved[2];
} nk_http_server_options;

/** Snapshot of bound address and live server counters. */
typedef struct nk_http_server_info {
    uint32_t struct_size NK_STRUCT_SIZE;
    /** Actual bound TCP port (populated even when created with port == 0). */
    uint16_t bound_port;
    uint16_t reserved0;
    /** Current number of open TCP client connections. */
    uint32_t active_connections;
    uint32_t reserved1;
    /** Total requests accepted and dispatched to the application. */
    uint64_t total_requests;
    /** Total requests or connections rejected by protocol/limit/timeout checks. */
    uint64_t rejected_requests;
    uint64_t reserved[2];
} nk_http_server_info;

/** Request view decoded from NK_EVENT_HTTP_SERVER_REQUEST; valid until nk_event_release(). */
typedef struct nk_http_server_request_info {
    uint32_t struct_size NK_STRUCT_SIZE;
    nk_http_server_request request;
    nk_http_method method;
    nk_http_server_request_flags flags;
    uint16_t http_major;
    uint16_t http_minor;
    uint32_t header_count;
    uint64_t content_length;
    const char *target NK_BORROWED_BUFFER(target_size);
    uint32_t target_size;
    uint32_t reserved0;
    const char *path NK_BORROWED_BUFFER(path_size);
    uint32_t path_size;
    uint32_t reserved1;
    const char *query NK_BORROWED_BUFFER(query_size);
    uint32_t query_size;
    uint32_t reserved2;
    const char *remote_address NK_BORROWED_BUFFER(remote_address_size);
    uint32_t remote_address_size;
    uint16_t remote_port;
    uint16_t reserved3;
    /** The header table: for each header in turn four uint64_t in native byte order, its name's
     * offset and size and its value's offset and size, and after them the text. Offsets are from
     * `headers`. nk_http_server_request_header() reads it; a copy of its headers_size bytes is a
     * table too, which bindings can read without a call for each header. */
    const void *headers NK_BORROWED_BUFFER(headers_size);
    uint64_t headers_size;
    uint64_t reserved[2];
} nk_http_server_request_info;

/** The first word of an NK_EVENT_HTTP_SERVER_REQUEST payload: "NKHS". */
#define NK_HTTP_SERVER_REQUEST_HEAD_MAGIC 0x4e4b4853u
/** The layout of nk_http_server_request_head. */
#define NK_HTTP_SERVER_REQUEST_HEAD_VERSION 1u

/**
 * What the payload of NK_EVENT_HTTP_SERVER_REQUEST starts with, in native byte order. The payload is
 * one block: this record, then the target, the client's address and the header table of
 * nk_http_server_request_info. Offsets are from its first byte and every part lies inside
 * event->data_size bytes.
 *
 * nk_http_server_event_request() reads it into borrowed pointers. A binding can instead copy the
 * whole payload once and read what it needs from the copy, which stays valid after the event is
 * released and needs no further call.
 */
typedef struct nk_http_server_request_head {
    uint32_t magic;
    uint32_t version;
    nk_http_server_request request;
    nk_http_method method;
    nk_http_server_request_flags flags;
    uint16_t http_major;
    uint16_t http_minor;
    uint32_t header_count;
    uint32_t reserved0;
    uint64_t content_length;
    uint64_t target_offset;
    uint32_t target_size;
    /** The path is the first path_size bytes of the target. */
    uint32_t path_size;
    uint64_t query_offset;
    uint32_t query_size;
    uint32_t remote_address_size;
    uint64_t remote_address_offset;
    uint16_t remote_port;
    uint16_t reserved1;
    uint32_t reserved2;
    uint64_t headers_offset;
    uint64_t headers_size;
} nk_http_server_request_head;

/** Pull-stream state for an incoming request body. */
typedef struct nk_http_server_body_info {
    uint32_t struct_size NK_STRUCT_SIZE;
    nk_http_server_body_flags flags;
    uint64_t buffered_bytes;
    uint64_t received_bytes;
    uint64_t content_length;
    nk_result result;
    uint32_t reserved0;
    uint64_t reserved[2];
} nk_http_server_body_info;

/** Whole-body HTTP response copied before nk_http_server_respond() returns. */
typedef struct nk_http_server_response {
    uint32_t struct_size NK_STRUCT_SIZE;
    uint32_t status_code;
    nk_http_server_response_flags flags;
    uint32_t header_count;
    const nk_http_header *headers NK_BORROWED_ARRAY(header_count);
    const void *body NK_BORROWED_BUFFER(body_size);
    uint64_t body_size;
    uint64_t reserved[2];
} nk_http_server_response;

/** Configuration for a streamed HTTP response or SSE channel. */
typedef struct nk_http_server_stream_options {
    uint32_t struct_size NK_STRUCT_SIZE;
    uint32_t status_code;
    nk_http_server_stream_flags flags;
    uint32_t header_count;
    const nk_http_header *headers NK_BORROWED_ARRAY(header_count);
    /** Known byte length, or NK_HTTP_CONTENT_LENGTH_UNKNOWN for chunked framing. */
    uint64_t content_length;
    /** Optional per-stream SSE keep-alive interval in ms (0 uses server default). */
    uint32_t sse_keepalive_ms;
    uint32_t reserved0;
    uint64_t reserved[2];
} nk_http_server_stream_options;

/** Configuration for a zero-copy file response served on the I/O thread. */
typedef struct nk_http_server_file_options {
    uint32_t struct_size NK_STRUCT_SIZE;
    /** HTTP status code (0 defaults to 200, or 206 when a Range header is honored). */
    uint32_t status_code;
    nk_http_server_file_flags flags;
    uint32_t header_count;
    const nk_http_header *headers NK_BORROWED_ARRAY(header_count);
    /** UTF-8 local filesystem path opened and transmitted on the I/O thread. */
    const char *file_path NK_UTF8;
    /** Optional Content-Type (defaults to application/octet-stream if omitted). */
    const char *content_type NK_NULLABLE_UTF8;
    /** Explicit starting byte offset when NK_HTTP_SERVER_FILE_HONOR_RANGE is not set. */
    uint64_t offset;
    /** Explicit byte count, or NK_HTTP_CONTENT_LENGTH_UNKNOWN to send through EOF. */
    uint64_t length;
    uint64_t reserved[2];
} nk_http_server_file_options;

/** Configuration for a WebSocket upgrade. Zero selects defaults. */
typedef struct nk_http_server_ws_options {
    uint32_t struct_size NK_STRUCT_SIZE;
    uint32_t header_count;
    /** Extra headers for the 101 response. Those the handshake decides are left out. */
    const nk_http_header *headers NK_BORROWED_ARRAY(header_count);
    /** The subprotocol to select, which must be one the client offered in Sec-WebSocket-Protocol,
     * or NULL for none. */
    const char *protocol NK_NULLABLE_UTF8;
    /** Largest message accepted, over all its fragments (0 defaults to 1 MiB). A larger one closes
     * the connection with status 1009. */
    uint64_t max_message_bytes;
    /** Pending writes at which nk_http_server_ws_send() answers WOULD_BLOCK (0 defaults to the
     * server's response_high_water_bytes). */
    uint64_t write_high_water_bytes;
    /** Received bytes waiting for the application at which the socket is no longer read (0 defaults
     * to 256 KiB). Each message counts 64 bytes more than its payload. */
    uint64_t receive_high_water_bytes;
    /** Sends a Ping to a client silent for this many ms, and closes the connection when it stays
     * silent for as long again (0 disables both). */
    uint32_t ping_interval_ms;
    uint32_t reserved0;
    uint64_t reserved[2];
} nk_http_server_ws_options;

/** Message view decoded from NK_EVENT_HTTP_SERVER_WS_MESSAGE; valid until nk_event_release(). */
typedef struct nk_http_server_ws_message {
    uint32_t struct_size NK_STRUCT_SIZE;
    nk_http_server_request request;
    nk_http_server_ws_opcode opcode;
    uint32_t reserved0;
    const void *data NK_BORROWED_BUFFER(data_size);
    uint64_t data_size;
    uint64_t reserved[2];
} nk_http_server_ws_message;

/** How a WebSocket ended, decoded from its NK_EVENT_HTTP_SERVER_REQUEST_CLOSED; valid until
 * nk_event_release(). */
typedef struct nk_http_server_ws_close_info {
    uint32_t struct_size NK_STRUCT_SIZE;
    nk_http_server_request request;
    /** The client's close status, 1005 when its Close frame had none, or 1006 when the connection
     * was lost without one. When NativeKit failed the connection, the status it sent: 1002, 1007
     * or 1009. */
    uint32_t status_code;
    uint32_t reason_size;
    /** The client's UTF-8 close reason. */
    const char *reason NK_BORROWED_BUFFER(reason_size);
    uint64_t reserved[2];
} nk_http_server_ws_close_info;

/* ------------------------------------------------------------------------- */
/* Server lifecycle, request inspection, body streaming, and responses       */
/* ------------------------------------------------------------------------- */

/** Creates and binds an HTTP/1.1 server on NativeKit's private I/O loop. */
NK_API nk_result NK_CALL nk_http_server_create(const nk_http_server_options *options,
                                               nk_http_server *out_server NK_OUT NK_OWNED);

/** Stops listening, closes all active connections, and destroys the server handle. */
NK_API nk_result NK_CALL nk_http_server_destroy(nk_http_server server);

/** Queries the bound port and current counters for a live server. Thread-safe. */
NK_API nk_result NK_CALL nk_http_server_info_get(nk_http_server server,
                                                 nk_http_server_info *out_info NK_OUT);

/** Decodes request metadata and borrowed views from an NK_EVENT_HTTP_SERVER_REQUEST event. */
NK_API nk_result NK_CALL nk_http_server_event_request(const nk_event *event,
                                                      nk_http_server_request_info *out_info NK_OUT);

/** Reads one header by index from a decoded request view. The view is event-owned. */
NK_API nk_result NK_CALL nk_http_server_request_header(const nk_http_server_request_info *info,
                                                       uint32_t index,
                                                       nk_http_header *out_header NK_OUT);

/** Finds the first header matching `name` (ASCII case-insensitive) in a decoded request view. */
NK_API nk_result NK_CALL nk_http_server_request_find_header(const nk_http_server_request_info *info,
                                                            const char *name NK_UTF8,
                                                            nk_http_header *out_header NK_OUT);

/** Queries the current pull-stream state of a request body. Thread-safe. */
NK_API nk_result NK_CALL nk_http_server_body_info_get(nk_http_server_request request,
                                                      nk_http_server_body_info *out_info NK_OUT);

/**
 * Reads currently buffered request body bytes without blocking.
 * Returns NK_HTTP_ERROR_WOULD_BLOCK when no bytes are buffered yet and EOF has not arrived.
 * Returns NK_OK with *out_read == 0 once the complete body has been consumed.
 * Resumes socket reads on the I/O thread when buffered bytes drop below the low-water mark.
 */
NK_API nk_result NK_CALL nk_http_server_body_read(nk_http_server_request request, uint8_t *buffer,
                                                  uint64_t size, uint64_t *out_read NK_OUT);

/** Sends a complete response (headers + optional body) and finishes the request exchange. */
NK_API nk_result NK_CALL nk_http_server_respond(nk_http_server_request request,
                                                const nk_http_server_response *response);

/** Begins a streamed HTTP response or Server-Sent Events channel. */
NK_API nk_result NK_CALL nk_http_server_stream_begin(nk_http_server_request request,
                                                     const nk_http_server_stream_options *options);

/**
 * Queues bytes onto a streamed response.
 * Returns NK_HTTP_ERROR_WOULD_BLOCK when pending writes reach response_high_water_bytes;
 * NK_EVENT_HTTP_SERVER_WRITE_DRAIN is posted once pending writes drain below the low-water mark.
 */
NK_API nk_result NK_CALL nk_http_server_stream_write(nk_http_server_request request,
                                                     const void *data NK_IN_ARRAY(size),
                                                     uint64_t size);

/**
 * Formats and queues one Server-Sent Event frame (`event:`, `id:`, `data:` lines + blank line).
 * Honors the same high-water backpressure contract as nk_http_server_stream_write().
 */
NK_API nk_result NK_CALL nk_http_server_sse_send(nk_http_server_request request,
                                                 const char *event_name NK_NULLABLE_UTF8,
                                                 const char *event_id NK_NULLABLE_UTF8,
                                                 const char *data NK_UTF8);

/** Finishes a streamed response (emitting the terminal chunk when chunked). */
NK_API nk_result NK_CALL nk_http_server_stream_end(nk_http_server_request request);

/** Serves a local file (with optional HTTP Range support) entirely on the I/O thread. */
NK_API nk_result NK_CALL nk_http_server_respond_file(nk_http_server_request request,
                                                     const nk_http_server_file_options *options);

/** Aborts an active request and closes its TCP connection. */
NK_API nk_result NK_CALL nk_http_server_request_abort(nk_http_server_request request);

/* ------------------------------------------------------------------------- */
/* WebSocket (RFC 6455)                                                      */
/* ------------------------------------------------------------------------- */

/**
 * Answers a request that has NK_HTTP_SERVER_REQ_WEBSOCKET with 101 Switching Protocols. Its handle
 * is then the WebSocket's, until NK_EVENT_HTTP_SERVER_REQUEST_CLOSED, which
 * nk_http_server_ws_event_close() decodes. Messages may be sent as soon as this returns.
 *
 * Returns NK_ERROR_INVALID_DATA when the client's request is no valid opening handshake, and
 * NK_ERROR_NOT_FOUND when the client did not offer options->protocol. The request is then
 * still unanswered, for the application to refuse (426 with "Sec-WebSocket-Version: 13" tells a
 * client of another version what to use).
 *
 * The I/O thread answers Pings, joins fragments and answers a client's Close by itself.
 */
NK_API nk_result NK_CALL nk_http_server_upgrade_websocket(nk_http_server_request request,
                                                          const nk_http_server_ws_options *options);

/**
 * Decodes the message of an NK_EVENT_HTTP_SERVER_WS_MESSAGE event. Text is valid UTF-8.
 * This also tells NativeKit that the application took this message and those before it: a client
 * whose messages are not decoded is no longer read at receive_high_water_bytes.
 */
NK_API nk_result NK_CALL nk_http_server_ws_event_message(
    const nk_event *event, nk_http_server_ws_message *out_message NK_OUT);

/** Decodes how a WebSocket ended from its NK_EVENT_HTTP_SERVER_REQUEST_CLOSED event. Returns
 * NK_ERROR_INVALID_DATA for a request that was not upgraded. */
NK_API nk_result NK_CALL
nk_http_server_ws_event_close(const nk_event *event, nk_http_server_ws_close_info *out_info NK_OUT);

/**
 * Queues one message. Thread-safe; text must be valid UTF-8.
 * Returns NK_HTTP_ERROR_WOULD_BLOCK, having queued nothing, when pending writes have reached
 * write_high_water_bytes; NK_EVENT_HTTP_SERVER_WRITE_DRAIN is posted once they drain to half of it.
 * Returns NK_HTTP_SERVER_ERROR_CLOSED while the WebSocket is closing, and NK_ERROR_INVALID_HANDLE
 * once it closed, which may be before the application has polled the event for that.
 */
NK_API nk_result NK_CALL nk_http_server_ws_send(nk_http_server_request request,
                                                nk_http_server_ws_opcode opcode,
                                                const void *data NK_IN_ARRAY(size), uint64_t size);

/** Queues a Ping with up to 125 bytes of payload. As nk_http_server_ws_send() otherwise. The Pong
 * is not reported; ping_interval_ms finds clients that are gone. */
NK_API nk_result NK_CALL nk_http_server_ws_ping(nk_http_server_request request,
                                                const void *data NK_IN_ARRAY(size), uint64_t size);

/**
 * Starts the closing handshake after everything already queued. The connection closes when the
 * client answers, or after 5 seconds; messages it sends meanwhile are dropped.
 * status_code is 1000 to 1003, 1007 to 1014, 3000 to 4999, or 0 for none. `reason` is up to 123
 * bytes of UTF-8, and needs a status.
 */
NK_API nk_result NK_CALL nk_http_server_ws_close(nk_http_server_request request,
                                                 uint32_t status_code,
                                                 const void *reason NK_IN_ARRAY(reason_size),
                                                 uint64_t reason_size);

#ifdef __cplusplus
}
#endif

#endif
