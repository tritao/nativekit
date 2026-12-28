#include "core/boundary.hpp"
#include "io/io_stream.hpp"

#include <algorithm>
#include <utility>

/* The C functions of nk_pipe over io_stream.cpp. */

namespace {

using nk::io_net::StreamKind;

nk::io_net::StreamConfig stream_config(uint64_t read_high_water, uint64_t write_high_water) {
    nk::io_net::StreamConfig config;
    config.kind = StreamKind::pipe;
    config.read_high_water = nk::io_net::high_water(read_high_water);
    config.write_high_water = nk::io_net::high_water(write_high_water);
    return config;
}

template <typename Function> nk_result call(Function &&function) noexcept {
    nk::core::clear_error();
    return nk::core::result_boundary("nk_pipe", std::forward<Function>(function));
}

} // namespace

extern "C" {

nk_result NK_CALL nk_pipe_listen(const nk_pipe_listen_options *options,
                                 nk_pipe_listener *out_listener) {
    return call([&]() -> nk_result {
        if (!out_listener)
            return nk::io_net::fail(NK_ERROR_INVALID_ARGUMENT, "out_listener is null");
        *out_listener = NK_INVALID_HANDLE;
        if (!nk::io_net::valid_struct(options) ||
            (options->flags & ~nk_pipe_flags{NK_PIPE_ALL_USERS}) != 0)
            return nk::io_net::fail(NK_ERROR_INVALID_ARGUMENT,
                                    "nk_pipe_listen_options is too small or has unknown flags");
        if (!options->path || !options->path[0])
            return nk::io_net::fail(NK_ERROR_INVALID_ARGUMENT, "a pipe needs a path");
        nk::io_net::ListenConfig config;
        config.stream =
            stream_config(options->read_high_water_bytes, options->write_high_water_bytes);
        config.path = options->path;
        config.all_users = (options->flags & NK_PIPE_ALL_USERS) != 0;
        if (options->backlog != 0)
            config.backlog = static_cast<int>(std::min<uint32_t>(options->backlog, 65535u));
        if (options->max_pending != 0)
            config.max_pending = options->max_pending;
        return nk::io_net::listen(config, *out_listener);
    });
}

nk_result NK_CALL nk_pipe_listener_accept(nk_pipe_listener listener, nk_pipe *out_pipe) {
    return call([&] { return nk::io_net::accept(listener, StreamKind::pipe, out_pipe); });
}

nk_result NK_CALL nk_pipe_listener_close(nk_pipe_listener listener) {
    return call([&] { return nk::io_net::close_listener(listener, StreamKind::pipe); });
}

nk_result NK_CALL nk_pipe_connect(const nk_pipe_connect_options *options, nk_pipe *out_pipe) {
    return call([&]() -> nk_result {
        if (!out_pipe)
            return nk::io_net::fail(NK_ERROR_INVALID_ARGUMENT, "out_pipe is null");
        *out_pipe = NK_INVALID_HANDLE;
        if (!nk::io_net::valid_struct(options))
            return nk::io_net::fail(NK_ERROR_INVALID_ARGUMENT,
                                    "nk_pipe_connect_options is missing or too small");
        if (!options->path || !options->path[0])
            return nk::io_net::fail(NK_ERROR_INVALID_ARGUMENT, "a pipe needs a path");
        return nk::io_net::connect_pipe(
            stream_config(options->read_high_water_bytes, options->write_high_water_bytes),
            options->path, *out_pipe);
    });
}

nk_result NK_CALL nk_pipe_read(nk_pipe pipe, uint8_t *buffer, uint64_t size, uint64_t *out_read) {
    return call([&] { return nk::io_net::read(pipe, StreamKind::pipe, buffer, size, out_read); });
}

nk_result NK_CALL nk_pipe_write(nk_pipe pipe, const void *data, uint64_t size) {
    return call([&] { return nk::io_net::write(pipe, StreamKind::pipe, data, size); });
}

nk_result NK_CALL nk_pipe_shutdown(nk_pipe pipe) {
    return call([&] { return nk::io_net::shutdown_stream(pipe, StreamKind::pipe); });
}

nk_result NK_CALL nk_pipe_info_get(nk_pipe pipe, nk_io_stream_info *out_info) {
    return call([&] { return nk::io_net::stream_info(pipe, StreamKind::pipe, out_info); });
}

nk_result NK_CALL nk_pipe_close(nk_pipe pipe) {
    return call([&] { return nk::io_net::close_stream(pipe, StreamKind::pipe); });
}
}
