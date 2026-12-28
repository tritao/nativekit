#include "nativekit_http_server.h"

#include "core/error.hpp"
#include "io/io_loop.hpp"
#include "net/http_server.hpp"

namespace nk::io {
void shutdown() noexcept {}
} // namespace nk::io

namespace nk::http_server {

nk_capabilities capabilities() noexcept {
    return 0;
}

void shutdown() noexcept {}

} // namespace nk::http_server

namespace {
nk_result unsupported() noexcept {
    nk::core::set_error("HTTP server is not supported on this backend");
    return NK_ERROR_UNSUPPORTED;
}
} // namespace

extern "C" {

nk_result NK_CALL nk_http_server_create(const nk_http_server_options *,
                                        nk_http_server *out_server) {
    if (out_server)
        *out_server = NK_INVALID_HANDLE;
    return unsupported();
}

nk_result NK_CALL nk_http_server_destroy(nk_http_server) {
    return unsupported();
}

nk_result NK_CALL nk_http_server_info_get(nk_http_server, nk_http_server_info *) {
    return unsupported();
}

nk_result NK_CALL nk_http_server_event_request(const nk_event *, nk_http_server_request_info *) {
    return unsupported();
}

nk_result NK_CALL nk_http_server_request_header(const nk_http_server_request_info *, uint32_t,
                                                nk_http_header *) {
    return unsupported();
}

nk_result NK_CALL nk_http_server_request_find_header(const nk_http_server_request_info *,
                                                     const char *, nk_http_header *) {
    return unsupported();
}

nk_result NK_CALL nk_http_server_body_info_get(nk_http_server_request, nk_http_server_body_info *) {
    return unsupported();
}

nk_result NK_CALL nk_http_server_body_read(nk_http_server_request, uint8_t *, uint64_t,
                                           uint64_t *out_read) {
    if (out_read)
        *out_read = 0;
    return unsupported();
}

nk_result NK_CALL nk_http_server_respond(nk_http_server_request, const nk_http_server_response *) {
    return unsupported();
}

nk_result NK_CALL nk_http_server_stream_begin(nk_http_server_request,
                                              const nk_http_server_stream_options *) {
    return unsupported();
}

nk_result NK_CALL nk_http_server_stream_write(nk_http_server_request, const void *, uint64_t) {
    return unsupported();
}

nk_result NK_CALL nk_http_server_sse_send(nk_http_server_request, const char *, const char *,
                                          const char *) {
    return unsupported();
}

nk_result NK_CALL nk_http_server_stream_end(nk_http_server_request) {
    return unsupported();
}

nk_result NK_CALL nk_http_server_respond_file(nk_http_server_request,
                                              const nk_http_server_file_options *) {
    return unsupported();
}

nk_result NK_CALL nk_http_server_request_abort(nk_http_server_request) {
    return unsupported();
}

nk_result NK_CALL nk_http_server_upgrade_websocket(nk_http_server_request,
                                                   const nk_http_server_ws_options *) {
    return unsupported();
}

nk_result NK_CALL nk_http_server_ws_event_message(const nk_event *, nk_http_server_ws_message *) {
    return unsupported();
}

nk_result NK_CALL nk_http_server_ws_event_close(const nk_event *, nk_http_server_ws_close_info *) {
    return unsupported();
}

nk_result NK_CALL nk_http_server_ws_send(nk_http_server_request, nk_http_server_ws_opcode,
                                         const void *, uint64_t) {
    return unsupported();
}

nk_result NK_CALL nk_http_server_ws_ping(nk_http_server_request, const void *, uint64_t) {
    return unsupported();
}

nk_result NK_CALL nk_http_server_ws_close(nk_http_server_request, uint32_t, const void *,
                                          uint64_t) {
    return unsupported();
}

} // extern "C"
