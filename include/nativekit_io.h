#ifndef NATIVEKIT_IO_H
#define NATIVEKIT_IO_H

#include "nativekit.h"

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Asynchronous TCP, UDP, local pipes and host names on NativeKit's private I/O loop (ADR 0024).
 *
 * One model serves every resource here:
 *
 * - Nothing blocks on the network. A call hands work to the I/O thread, and the outcome is an event
 *   on the queue that nk_poll_event() reads. The functions may be called from any thread.
 * - Data is pulled. NK_EVENT_IO_DATA says that there is something to read; read until
 *   NK_IO_ERROR_WOULD_BLOCK. No other event follows before everything buffered was read. At a
 *   resource's read_high_water_bytes the I/O thread stops reading its socket, so a slow application
 *   slows its peer down instead of buffering without limit.
 * - Writes copy. One answers NK_IO_ERROR_WOULD_BLOCK, having taken nothing, while
 *   write_high_water_bytes wait to be sent; NK_EVENT_IO_WRITE_DRAIN then says when to go on.
 * - A handle lives until its close function, also after NK_EVENT_IO_CLOSED. Closing drops what was
 *   not sent and reports no further event. Events already queued may still name the handle.
 *
 * On the web every function returns NK_ERROR_UNSUPPORTED, and NK_CAP_ASYNC_IO is not reported.
 */

/* ------------------------------------------------------------------------- */
/* Handles, errors, and addresses                                            */
/* ------------------------------------------------------------------------- */

/** A TCP socket that accepts connections. */
typedef uint32_t nk_tcp_listener NK_HANDLE NK_HANDLE_DESTROY(nk_tcp_listener_close);

/** One TCP connection, made with nk_tcp_connect() or taken from a listener. */
typedef uint32_t nk_tcp NK_HANDLE NK_HANDLE_DESTROY(nk_tcp_close);

/** A bound UDP socket. */
typedef uint32_t nk_udp NK_HANDLE NK_HANDLE_DESTROY(nk_udp_close);

/** A Unix domain socket, or a named pipe on Windows, that accepts connections. */
typedef uint32_t nk_pipe_listener NK_HANDLE NK_HANDLE_DESTROY(nk_pipe_listener_close);

/** One connection between processes of this machine. */
typedef uint32_t nk_pipe NK_HANDLE NK_HANDLE_DESTROY(nk_pipe_close);

/** I/O error codes, reported as an nk_result by these functions and in event.result. */
typedef int32_t nk_io_error;
enum NK_ENUM(nk_io_error) {
    /** A host name did not resolve. */
    NK_IO_ERROR_DNS = -300,
    /** A connection could not be made, or broke. */
    NK_IO_ERROR_CONNECTION = -301,
    /** A connection was not made, or its peer stopped answering, within the time allowed. */
    NK_IO_ERROR_TIMEOUT = -302,
    /** The connection's sending side was shut down, or the connection has ended. */
    NK_IO_ERROR_CLOSED = -303,
    /** The address, port or path to bind is in use. */
    NK_IO_ERROR_ADDRESS_IN_USE = -304,
    /** Nothing is there to read or accept yet, or too much waits to be sent. */
    NK_IO_ERROR_WOULD_BLOCK = -305
};

/** The family of an nk_io_address. */
typedef uint32_t nk_io_family;
enum NK_ENUM(nk_io_family) {
    /** No address; where a family is asked for, either one. */
    NK_IO_FAMILY_NONE = 0,
    NK_IO_FAMILY_IPV4 = 4,
    NK_IO_FAMILY_IPV6 = 6
};

/** An IP address and a port. */
typedef struct nk_io_address {
    uint32_t struct_size NK_STRUCT_SIZE;
    nk_io_family family;
    uint16_t port;
    uint16_t reserved0;
    /** The interface of a link-local IPv6 address, else 0. */
    uint32_t scope_id;
    /** The address in network byte order: its first 4 bytes for IPv4, all 16 for IPv6. */
    uint8_t bytes[16];
} nk_io_address;

/** Reads an IPv4 or IPv6 literal, such as "127.0.0.1", "::1" or "fe80::1%eth0". */
NK_API nk_result NK_CALL nk_io_address_parse(const char *literal NK_UTF8, uint16_t port,
                                             nk_io_address *out_address NK_OUT);

/** Writes an address without its port as text. `inout_size` counts the terminating NUL. */
NK_API nk_result NK_CALL nk_io_address_format(const nk_io_address *address,
                                              char *buffer NK_OUT_BUFFER(inout_size),
                                              uint32_t *inout_size NK_INOUT);

/* ------------------------------------------------------------------------- */
/* Streams: what TCP connections and pipes have in common                    */
/* ------------------------------------------------------------------------- */

/** State of a connection, in nk_io_stream_info.flags. */
typedef uint32_t nk_io_stream_flags;
enum NK_FLAGS(nk_io_stream_flags) {
    /** The connection was made. */
    NK_IO_STREAM_CONNECTED = 1u << 0,
    /** The peer sends no more; what is buffered can still be read. */
    NK_IO_STREAM_END = 1u << 1,
    /** This side sends no more. */
    NK_IO_STREAM_SHUTDOWN = 1u << 2,
    /** The connection is over. */
    NK_IO_STREAM_CLOSED = 1u << 3
};

/** A connection's state and counters. */
typedef struct nk_io_stream_info {
    uint32_t struct_size NK_STRUCT_SIZE;
    nk_io_stream_flags flags;
    /** Received bytes that wait to be read. */
    uint64_t buffered_bytes;
    /** Written bytes that wait to be sent. */
    uint64_t pending_bytes;
    /** How the connection ended, NK_OK before that and when both sides finished. */
    nk_result result;
    uint32_t reserved0;
    /** The two ends of a TCP connection; of family NONE for a pipe, and before it is connected. */
    nk_io_address local;
    nk_io_address remote;
} nk_io_stream_info;

/* ------------------------------------------------------------------------- */
/* TCP                                                                       */
/* ------------------------------------------------------------------------- */

/** Flags for nk_tcp_listen_options.flags and nk_tcp_connect_options.flags. */
typedef uint32_t nk_tcp_flags;
enum NK_FLAGS(nk_tcp_flags) {
    /** Leave Nagle's algorithm on. By default small writes are sent at once (TCP_NODELAY). */
    NK_TCP_DELAY = 1u << 0,
    /** Listeners only: share the port with other listeners of the same user that set this flag,
     * usually one in each of several processes; the kernel spreads new connections over them
     * (SO_REUSEPORT). Without effect where the kernel does not do that, as on macOS and Windows:
     * another listener then gets NK_IO_ERROR_ADDRESS_IN_USE. */
    NK_TCP_REUSE_PORT = 1u << 1,
    /** Listeners only: an IPv6 listener takes no IPv4 connections. */
    NK_TCP_IPV6_ONLY = 1u << 2
};

/** Configuration of a listener, and of the connections it accepts. Zero selects defaults. */
typedef struct nk_tcp_listen_options {
    uint32_t struct_size NK_STRUCT_SIZE;
    nk_tcp_flags flags;
    /** IPv4 or IPv6 literal to bind. NULL is "127.0.0.1". */
    const char *host NK_NULLABLE_UTF8;
    /** Port to bind; 0 takes a free one. */
    uint16_t port;
    uint16_t reserved0;
    /** The kernel's queue of connections (0 is 512). */
    uint32_t backlog;
    /** Connections kept for nk_tcp_listener_accept() (0 is 128). Further ones wait in the
     * kernel's queue. */
    uint32_t max_pending;
    /** Seconds of silence after which the kernel probes a connection's peer (0 never does). */
    uint32_t keepalive_seconds;
    /** Received bytes at which a connection's socket is no longer read (0 is 256 KiB). */
    uint64_t read_high_water_bytes;
    /** Unsent bytes at which a write would block (0 is 256 KiB). */
    uint64_t write_high_water_bytes;
    uint64_t reserved[2];
} nk_tcp_listen_options;

/** Configuration of an outgoing connection. Zero selects defaults. */
typedef struct nk_tcp_connect_options {
    uint32_t struct_size NK_STRUCT_SIZE;
    nk_tcp_flags flags;
    /** Host name or IP literal. The addresses of a name are tried in turn. */
    const char *host NK_UTF8;
    uint16_t port;
    uint16_t reserved0;
    /** Time to resolve the name and connect, in ms (0 leaves it to the system). */
    uint32_t timeout_ms;
    /** As in nk_tcp_listen_options. */
    uint32_t keepalive_seconds;
    uint32_t reserved1;
    uint64_t read_high_water_bytes;
    uint64_t write_high_water_bytes;
    uint64_t reserved[2];
} nk_tcp_connect_options;

/** Binds a TCP listener. NK_EVENT_IO_ACCEPT announces its connections. */
NK_API nk_result NK_CALL nk_tcp_listen(const nk_tcp_listen_options *options,
                                       nk_tcp_listener *out_listener NK_OUT NK_OWNED);

/** The address a listener is bound to, with the port the system chose for port 0. */
NK_API nk_result NK_CALL nk_tcp_listener_address(nk_tcp_listener listener,
                                                 nk_io_address *out_address NK_OUT);

/**
 * Takes the next connection, or answers NK_IO_ERROR_WOULD_BLOCK. After an NK_EVENT_IO_ACCEPT, call
 * it until then: no other event follows before every waiting connection was taken. The connection
 * is made already, and reports no NK_EVENT_IO_CONNECTED.
 */
NK_API nk_result NK_CALL nk_tcp_listener_accept(nk_tcp_listener listener,
                                                nk_tcp *out_tcp NK_OUT NK_OWNED);

/** Stops listening and releases the port. Connections already taken go on. */
NK_API nk_result NK_CALL nk_tcp_listener_close(nk_tcp_listener listener);

/**
 * Starts to connect. NK_EVENT_IO_CONNECTED or NK_EVENT_IO_CLOSED follows. Writes are accepted at
 * once, and sent when the connection is made.
 */
NK_API nk_result NK_CALL nk_tcp_connect(const nk_tcp_connect_options *options,
                                        nk_tcp *out_tcp NK_OUT NK_OWNED);

/**
 * Reads buffered bytes. NK_OK with *out_read == 0 is the end of what the peer sends (for a size
 * above 0). NK_IO_ERROR_WOULD_BLOCK says that nothing is buffered. When the connection broke, the
 * bytes that came before are read first, then its error is returned.
 */
NK_API nk_result NK_CALL nk_tcp_read(nk_tcp tcp, uint8_t *buffer, uint64_t size,
                                     uint64_t *out_read NK_OUT);

/** Takes all of `data` to be sent, or none of it. */
NK_API nk_result NK_CALL nk_tcp_write(nk_tcp tcp, const void *data NK_IN_ARRAY(size),
                                      uint64_t size);

/**
 * Sends what was written and then ends this side of the connection. The peer can go on sending.
 * NK_EVENT_IO_CLOSED follows with NK_OK when both sides are done.
 */
NK_API nk_result NK_CALL nk_tcp_shutdown(nk_tcp tcp);

/** Turns TCP_NODELAY on or off on a connection that is made. */
NK_API nk_result NK_CALL nk_tcp_set_no_delay(nk_tcp tcp, nk_bool enabled);

/** Sets keepalive_seconds on a connection that is made; 0 turns the probes off. */
NK_API nk_result NK_CALL nk_tcp_set_keepalive(nk_tcp tcp, uint32_t seconds);

NK_API nk_result NK_CALL nk_tcp_info_get(nk_tcp tcp, nk_io_stream_info *out_info NK_OUT);

/** Ends the connection at once, without sending what still waits, and releases the handle. */
NK_API nk_result NK_CALL nk_tcp_close(nk_tcp tcp);

/* ------------------------------------------------------------------------- */
/* Local pipes                                                               */
/* ------------------------------------------------------------------------- */

/** Flags for nk_pipe_listen_options.flags. */
typedef uint32_t nk_pipe_flags;
enum NK_FLAGS(nk_pipe_flags) {
    /** Let every user of the machine connect. By default the system's rules for a new socket file
     * or named pipe decide. */
    NK_PIPE_ALL_USERS = 1u << 0
};

/** Configuration of a pipe listener, and of the connections it accepts. Zero selects defaults. */
typedef struct nk_pipe_listen_options {
    uint32_t struct_size NK_STRUCT_SIZE;
    nk_pipe_flags flags;
    /** A path for the socket file, at most about 100 bytes, or "\\.\pipe\NAME" on Windows. The
     * file must not exist: one that a killed process left behind is the application's to remove.
     * Closing the listener removes it. */
    const char *path NK_UTF8;
    /** As in nk_tcp_listen_options. */
    uint32_t backlog;
    uint32_t max_pending;
    uint64_t read_high_water_bytes;
    uint64_t write_high_water_bytes;
    uint64_t reserved[2];
} nk_pipe_listen_options;

/** Configuration of an outgoing pipe connection. Zero selects defaults. */
typedef struct nk_pipe_connect_options {
    uint32_t struct_size NK_STRUCT_SIZE;
    uint32_t reserved0;
    /** The listener's path. */
    const char *path NK_UTF8;
    /** As in nk_tcp_listen_options. */
    uint64_t read_high_water_bytes;
    uint64_t write_high_water_bytes;
    uint64_t reserved[2];
} nk_pipe_connect_options;

/** Binds a pipe listener. NK_EVENT_IO_ACCEPT announces its connections. */
NK_API nk_result NK_CALL nk_pipe_listen(const nk_pipe_listen_options *options,
                                        nk_pipe_listener *out_listener NK_OUT NK_OWNED);

/** As nk_tcp_listener_accept(). */
NK_API nk_result NK_CALL nk_pipe_listener_accept(nk_pipe_listener listener,
                                                 nk_pipe *out_pipe NK_OUT NK_OWNED);

/** Stops listening and removes the socket file. Connections already taken go on. */
NK_API nk_result NK_CALL nk_pipe_listener_close(nk_pipe_listener listener);

/** As nk_tcp_connect(). A path nobody listens on gives NK_ERROR_NOT_FOUND or
 * NK_IO_ERROR_CONNECTION in NK_EVENT_IO_CLOSED. */
NK_API nk_result NK_CALL nk_pipe_connect(const nk_pipe_connect_options *options,
                                         nk_pipe *out_pipe NK_OUT NK_OWNED);

/** As nk_tcp_read(). */
NK_API nk_result NK_CALL nk_pipe_read(nk_pipe pipe, uint8_t *buffer, uint64_t size,
                                      uint64_t *out_read NK_OUT);

/** As nk_tcp_write(). */
NK_API nk_result NK_CALL nk_pipe_write(nk_pipe pipe, const void *data NK_IN_ARRAY(size),
                                       uint64_t size);

/** As nk_tcp_shutdown(). A Windows named pipe has no half-closed state: there the peer sees the end
 * only when this side closes. */
NK_API nk_result NK_CALL nk_pipe_shutdown(nk_pipe pipe);

NK_API nk_result NK_CALL nk_pipe_info_get(nk_pipe pipe, nk_io_stream_info *out_info NK_OUT);

/** As nk_tcp_close(). */
NK_API nk_result NK_CALL nk_pipe_close(nk_pipe pipe);

/* ------------------------------------------------------------------------- */
/* UDP                                                                       */
/* ------------------------------------------------------------------------- */

/** Flags for nk_udp_options.flags. */
typedef uint32_t nk_udp_flags;
enum NK_FLAGS(nk_udp_flags) {
    /** Let several sockets bind the port, as receivers of one multicast group do. */
    NK_UDP_REUSE_ADDRESS = 1u << 0,
    /** Allow sending to broadcast addresses. */
    NK_UDP_BROADCAST = 1u << 1,
    /** An IPv6 socket takes no IPv4 datagrams. */
    NK_UDP_IPV6_ONLY = 1u << 2
};

/** Configuration of a UDP socket. Zero selects defaults. */
typedef struct nk_udp_options {
    uint32_t struct_size NK_STRUCT_SIZE;
    nk_udp_flags flags;
    /** IPv4 or IPv6 literal to bind. NULL is "127.0.0.1". */
    const char *host NK_NULLABLE_UTF8;
    /** Port to bind; 0 takes a free one. */
    uint16_t port;
    uint16_t reserved0;
    uint32_t reserved1;
    /** Received bytes at which the socket is no longer read (0 is 256 KiB). Each datagram counts 64
     * bytes more than its payload. The kernel then drops what its own buffer cannot hold. */
    uint64_t read_high_water_bytes;
    /** Unsent bytes at which a send would block (0 is 256 KiB), counted in the same way. */
    uint64_t write_high_water_bytes;
    uint64_t reserved[2];
} nk_udp_options;

/** A UDP socket's address and counters. */
typedef struct nk_udp_info {
    uint32_t struct_size NK_STRUCT_SIZE;
    uint32_t reserved0;
    /** Received bytes that wait to be read, and unsent ones, each with its overhead. */
    uint64_t buffered_bytes;
    uint64_t pending_bytes;
    /** Datagrams the system refused to send, as when no route leads to their address. */
    uint64_t send_failures;
    /** The address the socket is bound to. */
    nk_io_address local;
} nk_udp_info;

/** Opens and binds a UDP socket. */
NK_API nk_result NK_CALL nk_udp_open(const nk_udp_options *options,
                                     nk_udp *out_udp NK_OUT NK_OWNED);

/**
 * Takes one datagram to be sent. NK_ERROR_PAYLOAD_TOO_LARGE says that no datagram is that large
 * (65507 bytes for IPv4). As always with UDP, NK_OK does not say that it arrives.
 */
NK_API nk_result NK_CALL nk_udp_send(nk_udp udp, const nk_io_address *address,
                                     const void *data NK_IN_ARRAY(size), uint64_t size);

/**
 * Reads the next datagram and its sender, or answers NK_IO_ERROR_WOULD_BLOCK. When it is larger
 * than `size` the answer is NK_ERROR_BUFFER_TOO_SMALL, *out_read is its size, and it stays. A
 * datagram may be empty. A buffer of 65535 bytes takes any.
 */
NK_API nk_result NK_CALL nk_udp_receive(nk_udp udp, uint8_t *buffer, uint64_t size,
                                        uint64_t *out_read NK_OUT,
                                        nk_io_address *out_address NK_OUT);

/** Allows or forbids sending to broadcast addresses. */
NK_API nk_result NK_CALL nk_udp_set_broadcast(nk_udp udp, nk_bool enabled);

/** Joins or leaves a multicast group. `interface_address` is a local address, or NULL for the
 * system's choice. */
NK_API nk_result NK_CALL nk_udp_set_membership(nk_udp udp, const char *group NK_UTF8,
                                               const char *interface_address NK_NULLABLE_UTF8,
                                               nk_bool joined);

/** How many routers a multicast datagram may cross (1 to 255; the system's default is 1), and
 * whether this machine's own members receive it. */
NK_API nk_result NK_CALL nk_udp_set_multicast(nk_udp udp, uint32_t time_to_live, nk_bool loopback);

NK_API nk_result NK_CALL nk_udp_info_get(nk_udp udp, nk_udp_info *out_info NK_OUT);

/** Closes the socket at once and releases the handle. */
NK_API nk_result NK_CALL nk_udp_close(nk_udp udp);

/* ------------------------------------------------------------------------- */
/* Host names                                                                */
/* ------------------------------------------------------------------------- */

/**
 * Resolves a host name as the system does (hosts file, DNS), without blocking.
 * NK_EVENT_DNS_COMPLETE follows with this request's ID: NK_OK with event.data_count addresses, or
 * the error. `family` limits the answer to one family; NK_IO_FAMILY_NONE does not.
 *
 * The system's resolver cannot be interrupted. nk_shutdown() waits for a name being resolved, for
 * as long as the system's own timeouts allow.
 */
NK_API nk_result NK_CALL nk_dns_resolve(const char *host NK_UTF8, nk_io_family family,
                                        nk_request_id *out_request NK_OUT);

/** Ends a request at once: its event reports NK_ERROR_CANCELLED. NK_ERROR_NOT_FOUND says that it is
 * complete already. */
NK_API nk_result NK_CALL nk_dns_cancel(nk_request_id request);

/** Reads one address, with port 0, from an NK_EVENT_DNS_COMPLETE event that has not been released.
 */
NK_API nk_result NK_CALL nk_dns_event_address(const nk_event *event, uint32_t index,
                                              nk_io_address *out_address NK_OUT);

#ifdef __cplusplus
}
#endif

#endif
