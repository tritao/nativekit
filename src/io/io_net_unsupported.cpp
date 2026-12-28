#include "nativekit_io.h"

#include "core/error.hpp"
#include "io/io_net.hpp"

/* The browser has no sockets of its own: nativekit_io.h exists here so that portable programs link,
 * and NK_CAP_ASYNC_IO is not reported. */

namespace {

nk_result unsupported() noexcept {
    nk::core::set_error("this NativeKit build has no native I/O loop");
    return NK_ERROR_UNSUPPORTED;
}

} // namespace

namespace nk::io_net {

nk_capabilities capabilities() noexcept {
    return 0;
}

void shutdown() noexcept {}

} // namespace nk::io_net

extern "C" {
nk_result NK_CALL nk_io_address_parse(const char *, uint16_t, nk_io_address *) {
    return unsupported();
}
nk_result NK_CALL nk_io_address_format(const nk_io_address *, char *, uint32_t *) {
    return unsupported();
}
nk_result NK_CALL nk_tcp_listen(const nk_tcp_listen_options *, nk_tcp_listener *out_listener) {
    if (out_listener)
        *out_listener = 0;
    return unsupported();
}
nk_result NK_CALL nk_tcp_listener_address(nk_tcp_listener, nk_io_address *) {
    return unsupported();
}
nk_result NK_CALL nk_tcp_listener_accept(nk_tcp_listener, nk_tcp *out_tcp) {
    if (out_tcp)
        *out_tcp = 0;
    return unsupported();
}
nk_result NK_CALL nk_tcp_listener_close(nk_tcp_listener) {
    return unsupported();
}
nk_result NK_CALL nk_tcp_connect(const nk_tcp_connect_options *, nk_tcp *out_tcp) {
    if (out_tcp)
        *out_tcp = 0;
    return unsupported();
}
nk_result NK_CALL nk_tcp_read(nk_tcp, uint8_t *, uint64_t, uint64_t *out_read) {
    if (out_read)
        *out_read = 0;
    return unsupported();
}
nk_result NK_CALL nk_tcp_write(nk_tcp, const void *, uint64_t) {
    return unsupported();
}
nk_result NK_CALL nk_tcp_shutdown(nk_tcp) {
    return unsupported();
}
nk_result NK_CALL nk_tcp_set_no_delay(nk_tcp, nk_bool) {
    return unsupported();
}
nk_result NK_CALL nk_tcp_set_keepalive(nk_tcp, uint32_t) {
    return unsupported();
}
nk_result NK_CALL nk_tcp_info_get(nk_tcp, nk_io_stream_info *) {
    return unsupported();
}
nk_result NK_CALL nk_tcp_close(nk_tcp) {
    return unsupported();
}
nk_result NK_CALL nk_pipe_listen(const nk_pipe_listen_options *, nk_pipe_listener *out_listener) {
    if (out_listener)
        *out_listener = 0;
    return unsupported();
}
nk_result NK_CALL nk_pipe_listener_accept(nk_pipe_listener, nk_pipe *out_pipe) {
    if (out_pipe)
        *out_pipe = 0;
    return unsupported();
}
nk_result NK_CALL nk_pipe_listener_close(nk_pipe_listener) {
    return unsupported();
}
nk_result NK_CALL nk_pipe_connect(const nk_pipe_connect_options *, nk_pipe *out_pipe) {
    if (out_pipe)
        *out_pipe = 0;
    return unsupported();
}
nk_result NK_CALL nk_pipe_read(nk_pipe, uint8_t *, uint64_t, uint64_t *out_read) {
    if (out_read)
        *out_read = 0;
    return unsupported();
}
nk_result NK_CALL nk_pipe_write(nk_pipe, const void *, uint64_t) {
    return unsupported();
}
nk_result NK_CALL nk_pipe_shutdown(nk_pipe) {
    return unsupported();
}
nk_result NK_CALL nk_pipe_info_get(nk_pipe, nk_io_stream_info *) {
    return unsupported();
}
nk_result NK_CALL nk_pipe_close(nk_pipe) {
    return unsupported();
}
nk_result NK_CALL nk_udp_open(const nk_udp_options *, nk_udp *out_udp) {
    if (out_udp)
        *out_udp = 0;
    return unsupported();
}
nk_result NK_CALL nk_udp_send(nk_udp, const nk_io_address *, const void *, uint64_t) {
    return unsupported();
}
nk_result NK_CALL nk_udp_receive(nk_udp, uint8_t *, uint64_t, uint64_t *out_read, nk_io_address *) {
    if (out_read)
        *out_read = 0;
    return unsupported();
}
nk_result NK_CALL nk_udp_set_broadcast(nk_udp, nk_bool) {
    return unsupported();
}
nk_result NK_CALL nk_udp_set_membership(nk_udp, const char *, const char *, nk_bool) {
    return unsupported();
}
nk_result NK_CALL nk_udp_set_multicast(nk_udp, uint32_t, nk_bool) {
    return unsupported();
}
nk_result NK_CALL nk_udp_info_get(nk_udp, nk_udp_info *) {
    return unsupported();
}
nk_result NK_CALL nk_udp_close(nk_udp) {
    return unsupported();
}
nk_result NK_CALL nk_dns_resolve(const char *, nk_io_family, nk_request_id *out_request) {
    if (out_request)
        *out_request = 0;
    return unsupported();
}
nk_result NK_CALL nk_dns_cancel(nk_request_id) {
    return unsupported();
}
nk_result NK_CALL nk_dns_event_address(const nk_event *, uint32_t, nk_io_address *) {
    return unsupported();
}
}
