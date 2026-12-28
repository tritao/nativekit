#include "core/boundary.hpp"
#include "core/handle_registry.hpp"
#include "core/runtime.hpp"
#include "io/io_support.hpp"

#include <algorithm>
#include <cstring>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

namespace {

using nk::core::ResourceType;
using nk::io_net::fail;
using nk::io_net::fail_uv;

/* What a datagram counts beside its payload, so that empty ones are limited too. */
constexpr std::uint64_t k_datagram_overhead = 64;
constexpr std::uint64_t k_max_ipv4_payload = 65507;
constexpr std::uint64_t k_max_ipv6_payload = 65527;
constexpr nk_udp_flags k_udp_flags = NK_UDP_REUSE_ADDRESS | NK_UDP_BROADCAST | NK_UDP_IPV6_ONLY;

struct Datagram {
    std::vector<char> data;
    sockaddr_storage address{};

    std::uint64_t cost() const noexcept { return data.size() + k_datagram_overhead; }
};

struct UdpSocket;

struct Udp final : nk::core::Resource {
    std::uint64_t read_high_water = 0;
    std::uint64_t write_high_water = 0;
    nk_handle handle = NK_INVALID_HANDLE;
    /** Set before nk_udp_open() returns. */
    nk_io_address local{};

    std::mutex mutex;
    std::deque<Datagram> received;
    std::uint64_t received_cost = 0;
    /** The application saw an empty queue: the next datagram is announced. */
    bool announce_data = true;
    bool read_paused = false;
    std::vector<Datagram> outgoing;
    std::uint64_t pending_cost = 0;
    bool flush_posted = false;
    bool announce_drain = false;
    std::uint64_t send_failures = 0;

    // The I/O thread's.
    UdpSocket *socket = nullptr;
};

/** The libuv handle, which keeps its socket alive until libuv has let go of it. */
struct UdpSocket {
    uv_udp_t udp{};
    std::shared_ptr<Udp> owner;
    std::vector<Datagram> sending;
    bool reading = false;
};

struct SendRequest {
    uv_udp_send_t request{};
    std::shared_ptr<Udp> owner;
    Datagram datagram;
};

std::shared_ptr<Udp> find(nk_udp handle) noexcept {
    return std::static_pointer_cast<Udp>(nk::core::handles().get(handle, ResourceType::udp));
}

nk_result invalid() noexcept {
    return fail(NK_ERROR_INVALID_HANDLE, "not a live UDP socket");
}

void close_socket(Udp &udp) noexcept {
    UdpSocket *socket = std::exchange(udp.socket, nullptr);
    if (!socket)
        return;
    uv_close(reinterpret_cast<uv_handle_t *>(&socket->udp),
             [](uv_handle_t *handle) { delete static_cast<UdpSocket *>(handle->data); });
}

void on_received(uv_udp_t *handle, ssize_t count, const uv_buf_t *buffer, const sockaddr *from,
                 unsigned) noexcept {
    auto *socket = static_cast<UdpSocket *>(handle->data);
    Udp &udp = *socket->owner;
    /* Without an address nothing was read; an error is an earlier datagram's, and the socket goes
     * on. */
    if (udp.socket != socket || count < 0 || !from) {
        nk::io_net::release_read_buffer(buffer);
        return;
    }
    Datagram datagram;
    datagram.data.assign(buffer->base, buffer->base + count);
    std::memcpy(&datagram.address, from,
                from->sa_family == AF_INET6 ? sizeof(sockaddr_in6) : sizeof(sockaddr_in));
    nk::io_net::release_read_buffer(buffer);
    bool announce = false;
    bool pause = false;
    {
        std::lock_guard lock(udp.mutex);
        udp.received_cost += datagram.cost();
        udp.received.push_back(std::move(datagram));
        pause = udp.received_cost >= udp.read_high_water;
        udp.read_paused = pause;
        announce = std::exchange(udp.announce_data, false);
    }
    if (pause) {
        uv_udp_recv_stop(&socket->udp);
        socket->reading = false;
    }
    if (announce)
        nk::io_net::post_event(NK_EVENT_IO_DATA, udp.handle);
}

int start_receiving(UdpSocket &socket) noexcept {
    if (socket.reading)
        return 0;
    const int error = uv_udp_recv_start(&socket.udp, nk::io_net::allocate_read_buffer, on_received);
    socket.reading = error == 0;
    return error;
}

/** Accounts for datagrams that left, or could not. */
void release_pending(Udp &udp, std::uint64_t cost, std::uint64_t failures) noexcept {
    bool announce = false;
    {
        std::lock_guard lock(udp.mutex);
        udp.pending_cost -= cost;
        udp.send_failures += failures;
        if (udp.announce_drain && udp.pending_cost <= udp.write_high_water / 2) {
            udp.announce_drain = false;
            announce = udp.socket != nullptr;
        }
    }
    if (announce)
        nk::io_net::post_event(NK_EVENT_IO_WRITE_DRAIN, udp.handle);
}

void on_sent(uv_udp_send_t *request, int status) noexcept {
    const std::unique_ptr<SendRequest> send(static_cast<SendRequest *>(request->data));
    release_pending(*send->owner, send->datagram.cost(), status < 0 ? 1 : 0);
}

void send_queued(const std::shared_ptr<void> &context, std::uint64_t) noexcept {
    const auto udp = std::static_pointer_cast<Udp>(context);
    UdpSocket *socket = udp->socket;
    if (!socket)
        return;
    {
        std::lock_guard lock(udp->mutex);
        udp->flush_posted = false;
        socket->sending.swap(udp->outgoing);
    }
    std::uint64_t cost = 0;
    std::uint64_t failures = 0;
    for (Datagram &datagram : socket->sending) {
        const std::uint64_t datagram_cost = datagram.cost();
        const auto *address = reinterpret_cast<const sockaddr *>(&datagram.address);
        auto buffer =
            uv_buf_init(datagram.data.data(), static_cast<unsigned int>(datagram.data.size()));
        int status = uv_udp_try_send(&socket->udp, &buffer, 1, address);
        if (status == UV_EAGAIN) {
            /* The socket is full, or earlier datagrams wait: libuv keeps their order. */
            auto *send = new SendRequest();
            send->owner = udp;
            send->datagram = std::move(datagram);
            send->request.data = send;
            buffer = uv_buf_init(send->datagram.data.data(),
                                 static_cast<unsigned int>(send->datagram.data.size()));
            status =
                uv_udp_send(&send->request, &socket->udp, &buffer, 1,
                            reinterpret_cast<const sockaddr *>(&send->datagram.address), on_sent);
            if (status == 0)
                continue;
            delete send;
        }
        cost += datagram_cost;
        failures += status < 0 ? 1 : 0;
    }
    socket->sending.clear();
    if (cost != 0)
        release_pending(*udp, cost, failures);
}

int open_socket(const std::shared_ptr<Udp> &udp, const sockaddr_storage &address,
                nk_udp_flags flags) noexcept {
    auto *socket = new UdpSocket();
    int error = uv_udp_init(nk::io::IoLoop::instance().loop(), &socket->udp);
    if (error != 0) {
        delete socket;
        return error;
    }
    socket->udp.data = socket;
    socket->owner = udp;
    udp->socket = socket;
    unsigned bind_flags = 0;
    if ((flags & NK_UDP_REUSE_ADDRESS) != 0)
        bind_flags |= UV_UDP_REUSEADDR;
    if ((flags & NK_UDP_IPV6_ONLY) != 0 && address.ss_family == AF_INET6)
        bind_flags |= UV_UDP_IPV6ONLY;
    error = uv_udp_bind(&socket->udp, reinterpret_cast<const sockaddr *>(&address), bind_flags);
    if (error == 0 && (flags & NK_UDP_BROADCAST) != 0)
        error = uv_udp_set_broadcast(&socket->udp, 1);
    if (error == 0) {
        sockaddr_storage bound{};
        int length = sizeof(bound);
        error = uv_udp_getsockname(&socket->udp, reinterpret_cast<sockaddr *>(&bound), &length);
        udp->local = nk::io_net::address_of(reinterpret_cast<const sockaddr *>(&bound));
    }
    if (error == 0)
        error = start_receiving(*socket);
    if (error != 0)
        close_socket(*udp);
    return error;
}

/** Runs `change` on an open socket, on the I/O thread, and reports its result. */
template <typename Change> nk_result change_socket(nk_udp handle, Change &&change) noexcept {
    const auto udp = find(handle);
    if (!udp)
        return invalid();
    int error = UV_EBADF;
    const nk_result ran = nk::io::IoLoop::instance().run_sync([&] {
        if (udp->socket)
            error = change(udp->socket->udp);
    });
    if (ran != NK_OK)
        return fail(ran, "the I/O loop is stopping");
    return error == 0 ? static_cast<nk_result>(NK_OK) : fail_uv(error);
}

nk_result close(nk_udp handle) noexcept {
    const auto udp = find(handle);
    if (!udp || !nk::core::handles().erase(handle, ResourceType::udp))
        return invalid();
    /* Waits, so that the port is free when this returns. */
    (void)nk::io::IoLoop::instance().run_sync([&udp] { close_socket(*udp); });
    return NK_OK;
}

template <typename Function> nk_result call(Function &&function) noexcept {
    nk::core::clear_error();
    return nk::core::result_boundary("nk_udp", std::forward<Function>(function));
}

} // namespace

namespace nk::io_net {

void shutdown_udp() noexcept {
    for (const nk_handle handle : nk::core::handles().handles_of_type(ResourceType::udp))
        (void)close(handle);
}

} // namespace nk::io_net

extern "C" {

nk_result NK_CALL nk_udp_open(const nk_udp_options *options, nk_udp *out_udp) {
    return call([&]() -> nk_result {
        if (!out_udp)
            return fail(NK_ERROR_INVALID_ARGUMENT, "out_udp is null");
        *out_udp = NK_INVALID_HANDLE;
        if (!nk::io_net::valid_struct(options) || (options->flags & ~k_udp_flags) != 0)
            return fail(NK_ERROR_INVALID_ARGUMENT,
                        "nk_udp_options is too small or has unknown flags");
        const char *host = options->host && options->host[0] ? options->host : "127.0.0.1";
        sockaddr_storage address{};
        if (!nk::io_net::parse_literal(host, options->port, address))
            return fail(NK_ERROR_INVALID_ARGUMENT, "host must be an IPv4 or IPv6 literal");
        if (const nk_result ready = nk::io_net::require_loop(); ready != NK_OK)
            return ready;
        auto udp = std::make_shared<Udp>();
        udp->read_high_water = nk::io_net::high_water(options->read_high_water_bytes);
        udp->write_high_water = nk::io_net::high_water(options->write_high_water_bytes);
        const nk_handle handle = nk::core::handles().insert(ResourceType::udp, udp);
        if (handle == NK_INVALID_HANDLE)
            return fail(NK_ERROR_OUT_OF_MEMORY, "no handle is free");
        udp->handle = handle;
        int error = 0;
        const nk_result ran = nk::io::IoLoop::instance().run_sync(
            [&] { error = open_socket(udp, address, options->flags); });
        if (ran == NK_OK && error == 0) {
            *out_udp = handle;
            return NK_OK;
        }
        nk::core::handles().erase(handle, ResourceType::udp);
        return ran != NK_OK ? fail(ran, "the I/O loop is stopping") : fail_uv(error);
    });
}

nk_result NK_CALL nk_udp_send(nk_udp handle, const nk_io_address *address, const void *data,
                              uint64_t size) {
    return call([&]() -> nk_result {
        Datagram datagram;
        if (!nk::io_net::socket_address(address, datagram.address) || (!data && size != 0))
            return fail(NK_ERROR_INVALID_ARGUMENT, "a datagram needs an address and its data");
        if (size > (address->family == NK_IO_FAMILY_IPV4 ? k_max_ipv4_payload : k_max_ipv6_payload))
            return fail(NK_ERROR_PAYLOAD_TOO_LARGE, "no datagram is that large");
        const auto udp = find(handle);
        if (!udp)
            return invalid();
        bool post = false;
        {
            std::lock_guard lock(udp->mutex);
            if (udp->pending_cost >= udp->write_high_water) {
                udp->announce_drain = true;
                return fail(NK_IO_ERROR_WOULD_BLOCK, "too much waits to be sent");
            }
            const auto *bytes = static_cast<const char *>(data);
            if (size != 0)
                datagram.data.assign(bytes, bytes + size);
            udp->pending_cost += datagram.cost();
            udp->outgoing.push_back(std::move(datagram));
            post = !std::exchange(udp->flush_posted, true);
        }
        return post ? nk::io::IoLoop::instance().post(send_queued, udp)
                    : static_cast<nk_result>(NK_OK);
    });
}

nk_result NK_CALL nk_udp_receive(nk_udp handle, uint8_t *buffer, uint64_t size, uint64_t *out_read,
                                 nk_io_address *out_address) {
    return call([&]() -> nk_result {
        if (!out_read || (!buffer && size != 0) || !nk::io_net::valid_struct(out_address))
            return fail(NK_ERROR_INVALID_ARGUMENT,
                        "the read has no buffer, no count or no address");
        *out_read = 0;
        const auto udp = find(handle);
        if (!udp)
            return invalid();
        Datagram datagram;
        bool resume = false;
        {
            std::lock_guard lock(udp->mutex);
            if (udp->received.empty()) {
                udp->announce_data = true;
                return fail(NK_IO_ERROR_WOULD_BLOCK, "no datagram waits");
            }
            if (udp->received.front().data.size() > size) {
                *out_read = udp->received.front().data.size();
                return fail(NK_ERROR_BUFFER_TOO_SMALL, "the datagram needs a larger buffer");
            }
            datagram = std::move(udp->received.front());
            udp->received.pop_front();
            udp->received_cost -= datagram.cost();
            if (udp->read_paused && udp->received_cost <= udp->read_high_water / 2) {
                udp->read_paused = false;
                resume = true;
            }
        }
        if (!datagram.data.empty())
            std::memcpy(buffer, datagram.data.data(), datagram.data.size());
        *out_read = datagram.data.size();
        *out_address =
            nk::io_net::address_of(reinterpret_cast<const sockaddr *>(&datagram.address));
        if (resume) {
            (void)nk::io::IoLoop::instance().post(
                [](const std::shared_ptr<void> &context, std::uint64_t) noexcept {
                    if (UdpSocket *socket = static_cast<Udp *>(context.get())->socket)
                        (void)start_receiving(*socket);
                },
                udp);
        }
        return NK_OK;
    });
}

nk_result NK_CALL nk_udp_set_broadcast(nk_udp handle, nk_bool enabled) {
    return call([&] {
        return change_socket(
            handle, [enabled](uv_udp_t &udp) { return uv_udp_set_broadcast(&udp, enabled != 0); });
    });
}

nk_result NK_CALL nk_udp_set_membership(nk_udp handle, const char *group,
                                        const char *interface_address, nk_bool joined) {
    return call([&]() -> nk_result {
        if (!group)
            return fail(NK_ERROR_INVALID_ARGUMENT, "group is null");
        return change_socket(handle, [&](uv_udp_t &udp) {
            return uv_udp_set_membership(&udp, group, interface_address,
                                         joined != 0 ? UV_JOIN_GROUP : UV_LEAVE_GROUP);
        });
    });
}

nk_result NK_CALL nk_udp_set_multicast(nk_udp handle, uint32_t time_to_live, nk_bool loopback) {
    return call([&]() -> nk_result {
        if (time_to_live < 1 || time_to_live > 255)
            return fail(NK_ERROR_INVALID_ARGUMENT, "time_to_live must be 1 to 255");
        return change_socket(handle, [&](uv_udp_t &udp) {
            const int error = uv_udp_set_multicast_ttl(&udp, static_cast<int>(time_to_live));
            return error != 0 ? error : uv_udp_set_multicast_loop(&udp, loopback != 0);
        });
    });
}

nk_result NK_CALL nk_udp_info_get(nk_udp handle, nk_udp_info *out_info) {
    return call([&]() -> nk_result {
        if (!nk::io_net::valid_struct(out_info))
            return fail(NK_ERROR_INVALID_ARGUMENT, "nk_udp_info is missing or too small");
        const auto udp = find(handle);
        if (!udp)
            return invalid();
        nk_udp_info info{};
        info.struct_size = sizeof(info);
        info.local = udp->local;
        std::lock_guard lock(udp->mutex);
        info.buffered_bytes = udp->received_cost;
        info.pending_bytes = udp->pending_cost;
        info.send_failures = udp->send_failures;
        *out_info = info;
        return NK_OK;
    });
}

nk_result NK_CALL nk_udp_close(nk_udp handle) {
    return call([&] { return close(handle); });
}
}
