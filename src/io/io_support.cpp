#include "io/io_support.hpp"

#include "core/boundary.hpp"
#include "core/runtime.hpp"
#include "io/io_net.hpp"

#include <algorithm>
#include <cstring>
#include <utility>

#if !defined(_WIN32)
#include <netinet/in.h>
#include <sys/socket.h>
#endif

namespace nk::io_net {

nk_capabilities capabilities() noexcept {
    return NK_CAP_ASYNC_IO;
}

void shutdown() noexcept {
    shutdown_streams();
    shutdown_udp();
    shutdown_dns();
}

nk_result fail(nk_result code, std::string_view message) noexcept {
    nk::core::set_error(message);
    return code;
}

nk_result fail_uv(int uv_error) noexcept {
    return fail(result_of(uv_error), uv_strerror(uv_error));
}

nk_result result_of(int uv_error) noexcept {
    switch (uv_error) {
    case 0:
        return NK_OK;
    case UV_EADDRINUSE:
        return NK_IO_ERROR_ADDRESS_IN_USE;
    case UV_ETIMEDOUT:
        return NK_IO_ERROR_TIMEOUT;
    case UV_EACCES:
    case UV_EPERM:
        return NK_ERROR_PERMISSION_DENIED;
    case UV_ENOENT:
        return NK_ERROR_NOT_FOUND;
    case UV_ENOMEM:
    case UV_EAI_MEMORY:
        return NK_ERROR_OUT_OF_MEMORY;
    case UV_ECANCELED:
    case UV_EAI_CANCELED:
        return NK_ERROR_CANCELLED;
    case UV_EINVAL:
    case UV_ENAMETOOLONG:
        return NK_ERROR_INVALID_ARGUMENT;
    case UV_ENOTSUP:
    case UV_ENOSYS:
        return NK_ERROR_UNSUPPORTED;
    case UV_EMSGSIZE:
        return NK_ERROR_PAYLOAD_TOO_LARGE;
    case UV_EAI_ADDRFAMILY:
    case UV_EAI_AGAIN:
    case UV_EAI_BADFLAGS:
    case UV_EAI_BADHINTS:
    case UV_EAI_FAIL:
    case UV_EAI_FAMILY:
    case UV_EAI_NODATA:
    case UV_EAI_NONAME:
    case UV_EAI_OVERFLOW:
    case UV_EAI_PROTOCOL:
    case UV_EAI_SERVICE:
    case UV_EAI_SOCKTYPE:
        return NK_IO_ERROR_DNS;
    default:
        return NK_IO_ERROR_CONNECTION;
    }
}

std::uint64_t high_water(std::uint64_t option) noexcept {
    return option == 0 ? k_default_high_water_bytes : std::min(option, k_max_transfer_bytes);
}

void post_event(nk_event_kind kind, nk_handle source, nk_result result) noexcept {
    nk::core::QueuedEvent event;
    event.kind = kind;
    event.source = source;
    event.result = result;
    post_event(std::move(event));
}

void post_event(nk::core::QueuedEvent event) noexcept {
    if (nk::core::push_event_deferring_wake(std::move(event)) == NK_OK)
        nk::io::IoLoop::instance().note_deferred_event();
}

nk_io_address address_of(const sockaddr *address) noexcept {
    nk_io_address out{};
    out.struct_size = sizeof(out);
    if (!address)
        return out;
    if (address->sa_family == AF_INET) {
        sockaddr_in in{};
        std::memcpy(&in, address, sizeof(in));
        out.family = NK_IO_FAMILY_IPV4;
        out.port = ntohs(in.sin_port);
        std::memcpy(out.bytes, &in.sin_addr, 4);
    } else if (address->sa_family == AF_INET6) {
        sockaddr_in6 in6{};
        std::memcpy(&in6, address, sizeof(in6));
        out.family = NK_IO_FAMILY_IPV6;
        out.port = ntohs(in6.sin6_port);
        out.scope_id = static_cast<std::uint32_t>(in6.sin6_scope_id);
        std::memcpy(out.bytes, &in6.sin6_addr, 16);
    }
    return out;
}

bool parse_literal(const char *host, std::uint16_t port, sockaddr_storage &out) noexcept {
    out = {};
    return host && (uv_ip4_addr(host, port, reinterpret_cast<sockaddr_in *>(&out)) == 0 ||
                    uv_ip6_addr(host, port, reinterpret_cast<sockaddr_in6 *>(&out)) == 0);
}

bool socket_address(const nk_io_address *address, sockaddr_storage &out) noexcept {
    out = {};
    if (!valid_struct(address))
        return false;
    if (address->family == NK_IO_FAMILY_IPV4) {
        sockaddr_in in{};
        in.sin_family = AF_INET;
        in.sin_port = htons(address->port);
        std::memcpy(&in.sin_addr, address->bytes, 4);
        std::memcpy(&out, &in, sizeof(in));
        return true;
    }
    if (address->family == NK_IO_FAMILY_IPV6) {
        sockaddr_in6 in6{};
        in6.sin6_family = AF_INET6;
        in6.sin6_port = htons(address->port);
        in6.sin6_scope_id = address->scope_id;
        std::memcpy(&in6.sin6_addr, address->bytes, 16);
        std::memcpy(&out, &in6, sizeof(in6));
        return true;
    }
    return false;
}

void allocate_read_buffer(uv_handle_t *, std::size_t, uv_buf_t *buffer) noexcept {
    /* The largest datagram fits, so none is cut short. */
    constexpr std::size_t size = 64u * 1024u;
#if defined(_WIN32)
    /* The buffer can belong to an overlapped read that stays pending. */
    buffer->base = new char[size];
#else
    /* libuv calls back right after the read, on the loop's one thread: no two reads overlap. */
    static char slab[size];
    buffer->base = slab;
#endif
    buffer->len = static_cast<decltype(buffer->len)>(size);
}

void release_read_buffer(const uv_buf_t *buffer) noexcept {
#if defined(_WIN32)
    if (buffer)
        delete[] buffer->base;
#else
    (void)buffer;
#endif
}

nk_result require_loop() noexcept {
    if (nk::core::runtime_generation() == 0)
        return fail(NK_ERROR_NOT_INITIALIZED, "NativeKit is not initialized");
    return nk::io::IoLoop::instance().ensure_started();
}

} // namespace nk::io_net

extern "C" {

nk_result NK_CALL nk_io_address_parse(const char *literal, uint16_t port,
                                      nk_io_address *out_address) {
    nk::core::clear_error();
    if (!literal || !nk::io_net::valid_struct(out_address))
        return nk::io_net::fail(NK_ERROR_INVALID_ARGUMENT,
                                "nk_io_address_parse needs a literal and an address");
    sockaddr_storage address{};
    if (!nk::io_net::parse_literal(literal, port, address))
        return nk::io_net::fail(NK_ERROR_INVALID_DATA, "not an IPv4 or IPv6 literal");
    *out_address = nk::io_net::address_of(reinterpret_cast<const sockaddr *>(&address));
    return NK_OK;
}

nk_result NK_CALL nk_io_address_format(const nk_io_address *address, char *buffer,
                                       uint32_t *inout_size) {
    nk::core::clear_error();
    if (!inout_size || !nk::io_net::valid_struct(address))
        return nk::io_net::fail(NK_ERROR_INVALID_ARGUMENT,
                                "nk_io_address_format needs an address and a size");
    if (address->family != NK_IO_FAMILY_IPV4 && address->family != NK_IO_FAMILY_IPV6)
        return nk::io_net::fail(NK_ERROR_INVALID_ARGUMENT, "the address has no family");
    char text[64] = {};
    const int status = uv_inet_ntop(address->family == NK_IO_FAMILY_IPV4 ? AF_INET : AF_INET6,
                                    address->bytes, text, sizeof(text));
    if (status != 0)
        return nk::io_net::fail_uv(status);
    const auto needed = static_cast<uint32_t>(std::strlen(text) + 1);
    const uint32_t capacity = *inout_size;
    *inout_size = needed;
    if (!buffer || capacity < needed)
        return nk::io_net::fail(NK_ERROR_BUFFER_TOO_SMALL, "the address needs a larger buffer");
    std::memcpy(buffer, text, needed);
    return NK_OK;
}
}
