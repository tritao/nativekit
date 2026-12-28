#include "core/boundary.hpp"
#include "io/io_stream.hpp"

#include <algorithm>
#include <utility>

/* The C functions of nk_tcp over io_stream.cpp. */

namespace {

using nk::io_net::StreamKind;

constexpr nk_tcp_flags k_listen_flags = NK_TCP_DELAY | NK_TCP_REUSE_PORT | NK_TCP_IPV6_ONLY;

nk::io_net::StreamConfig stream_config(nk_tcp_flags flags, uint32_t keepalive_seconds,
                                       uint64_t read_high_water, uint64_t write_high_water) {
    nk::io_net::StreamConfig config;
    config.kind = StreamKind::tcp;
    config.no_delay = (flags & NK_TCP_DELAY) == 0;
    config.keepalive_seconds = keepalive_seconds;
    config.read_high_water = nk::io_net::high_water(read_high_water);
    config.write_high_water = nk::io_net::high_water(write_high_water);
    return config;
}

template <typename Function> nk_result call(Function &&function) noexcept {
    nk::core::clear_error();
    return nk::core::result_boundary("nk_tcp", std::forward<Function>(function));
}

} // namespace

extern "C" {

nk_result NK_CALL nk_tcp_listen(const nk_tcp_listen_options *options,
                                nk_tcp_listener *out_listener) {
    return call([&]() -> nk_result {
        if (!out_listener)
            return nk::io_net::fail(NK_ERROR_INVALID_ARGUMENT, "out_listener is null");
        *out_listener = NK_INVALID_HANDLE;
        if (!nk::io_net::valid_struct(options) || (options->flags & ~k_listen_flags) != 0)
            return nk::io_net::fail(NK_ERROR_INVALID_ARGUMENT,
                                    "nk_tcp_listen_options is too small or has unknown flags");
        nk::io_net::ListenConfig config;
        config.stream =
            stream_config(options->flags, options->keepalive_seconds,
                          options->read_high_water_bytes, options->write_high_water_bytes);
        const char *host = options->host && options->host[0] ? options->host : "127.0.0.1";
        if (!nk::io_net::parse_literal(host, options->port, config.address))
            return nk::io_net::fail(NK_ERROR_INVALID_ARGUMENT,
                                    "host must be an IPv4 or IPv6 literal");
        config.reuse_port = (options->flags & NK_TCP_REUSE_PORT) != 0;
        config.ipv6_only = (options->flags & NK_TCP_IPV6_ONLY) != 0;
        if (options->backlog != 0)
            config.backlog = static_cast<int>(std::min<uint32_t>(options->backlog, 65535u));
        if (options->max_pending != 0)
            config.max_pending = options->max_pending;
        return nk::io_net::listen(config, *out_listener);
    });
}

nk_result NK_CALL nk_tcp_listener_address(nk_tcp_listener listener, nk_io_address *out_address) {
    return call(
        [&] { return nk::io_net::listener_address(listener, StreamKind::tcp, out_address); });
}

nk_result NK_CALL nk_tcp_listener_accept(nk_tcp_listener listener, nk_tcp *out_tcp) {
    return call([&] { return nk::io_net::accept(listener, StreamKind::tcp, out_tcp); });
}

nk_result NK_CALL nk_tcp_listener_close(nk_tcp_listener listener) {
    return call([&] { return nk::io_net::close_listener(listener, StreamKind::tcp); });
}

nk_result NK_CALL nk_tcp_connect(const nk_tcp_connect_options *options, nk_tcp *out_tcp) {
    return call([&]() -> nk_result {
        if (!out_tcp)
            return nk::io_net::fail(NK_ERROR_INVALID_ARGUMENT, "out_tcp is null");
        *out_tcp = NK_INVALID_HANDLE;
        if (!nk::io_net::valid_struct(options) ||
            (options->flags & ~nk_tcp_flags{NK_TCP_DELAY}) != 0)
            return nk::io_net::fail(NK_ERROR_INVALID_ARGUMENT,
                                    "nk_tcp_connect_options is too small or has unknown flags");
        if (!options->host || !options->host[0] || options->port == 0)
            return nk::io_net::fail(NK_ERROR_INVALID_ARGUMENT,
                                    "a connection needs a host and a port");
        return nk::io_net::connect_tcp(stream_config(options->flags, options->keepalive_seconds,
                                                     options->read_high_water_bytes,
                                                     options->write_high_water_bytes),
                                       options->host, options->port, options->timeout_ms, *out_tcp);
    });
}

nk_result NK_CALL nk_tcp_read(nk_tcp tcp, uint8_t *buffer, uint64_t size, uint64_t *out_read) {
    return call([&] { return nk::io_net::read(tcp, StreamKind::tcp, buffer, size, out_read); });
}

nk_result NK_CALL nk_tcp_write(nk_tcp tcp, const void *data, uint64_t size) {
    return call([&] { return nk::io_net::write(tcp, StreamKind::tcp, data, size); });
}

nk_result NK_CALL nk_tcp_shutdown(nk_tcp tcp) {
    return call([&] { return nk::io_net::shutdown_stream(tcp, StreamKind::tcp); });
}

nk_result NK_CALL nk_tcp_set_no_delay(nk_tcp tcp, nk_bool enabled) {
    return call([&] { return nk::io_net::set_no_delay(tcp, enabled != 0); });
}

nk_result NK_CALL nk_tcp_set_keepalive(nk_tcp tcp, uint32_t seconds) {
    return call([&] { return nk::io_net::set_keepalive(tcp, seconds); });
}

nk_result NK_CALL nk_tcp_info_get(nk_tcp tcp, nk_io_stream_info *out_info) {
    return call([&] { return nk::io_net::stream_info(tcp, StreamKind::tcp, out_info); });
}

nk_result NK_CALL nk_tcp_close(nk_tcp tcp) {
    return call([&] { return nk::io_net::close_stream(tcp, StreamKind::tcp); });
}
}
