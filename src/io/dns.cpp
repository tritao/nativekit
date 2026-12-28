#include "core/boundary.hpp"
#include "core/runtime.hpp"
#include "io/io_support.hpp"

#include <cstddef>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace {

using nk::io_net::fail;

struct Resolve {
    uv_getaddrinfo_t request{};
    nk_request_id id = NK_INVALID_REQUEST_ID;
    std::string host;
    nk_io_family family = NK_IO_FAMILY_NONE;
    /** libuv has the request, and its callback will come. */
    bool started = false;
    /** The event was sent. */
    bool complete = false;
    /** Keeps a started request alive until its callback. */
    std::shared_ptr<Resolve> self;
};

/* Requests without an event yet. */
std::mutex requests_mutex;
std::unordered_map<nk_request_id, std::shared_ptr<Resolve>> requests;

void complete(Resolve &resolve, nk_result result, const std::vector<nk_io_address> &addresses) {
    if (std::exchange(resolve.complete, true))
        return;
    {
        std::lock_guard lock(requests_mutex);
        requests.erase(resolve.id);
    }
    nk::core::QueuedEvent event;
    event.kind = NK_EVENT_DNS_COMPLETE;
    event.request_id = resolve.id;
    event.result = result;
    event.data_count = static_cast<std::uint32_t>(addresses.size());
    if (!addresses.empty()) {
        event.buffer = nk::core::EventBuffer(addresses.size() * sizeof(nk_io_address));
        std::memcpy(event.buffer.bytes.get(), addresses.data(), event.buffer.size);
    }
    nk::io_net::post_event(std::move(event));
}

void on_resolved(uv_getaddrinfo_t *request, int status, addrinfo *results) noexcept {
    const auto resolve = std::move(static_cast<Resolve *>(request->data)->self);
    std::vector<nk_io_address> addresses;
    for (const addrinfo *item = results; item; item = item->ai_next) {
        const nk_io_address address = nk::io_net::address_of(item->ai_addr);
        if (address.family != NK_IO_FAMILY_NONE)
            addresses.push_back(address);
    }
    uv_freeaddrinfo(results);
    if (status == 0 && addresses.empty())
        status = UV_EAI_NODATA;
    complete(*resolve, nk::io_net::result_of(status), addresses);
}

void start(const std::shared_ptr<void> &context, std::uint64_t) noexcept {
    const auto resolve = std::static_pointer_cast<Resolve>(context);
    addrinfo hints{};
    hints.ai_family = resolve->family == NK_IO_FAMILY_IPV4   ? AF_INET
                      : resolve->family == NK_IO_FAMILY_IPV6 ? AF_INET6
                                                             : AF_UNSPEC;
    /* One entry for an address, not one for each protocol. */
    hints.ai_socktype = SOCK_STREAM;
    resolve->request.data = resolve.get();
    resolve->self = resolve;
    const int error = uv_getaddrinfo(nk::io::IoLoop::instance().loop(), &resolve->request,
                                     on_resolved, resolve->host.c_str(), nullptr, &hints);
    if (error != 0) {
        resolve->self.reset();
        /* A name no resolver would take. */
        complete(*resolve, error == UV_EINVAL ? NK_IO_ERROR_DNS : nk::io_net::result_of(error), {});
        return;
    }
    resolve->started = true;
}

void cancel(const std::shared_ptr<void> &context, std::uint64_t) noexcept {
    auto &resolve = *static_cast<Resolve *>(context.get());
    if (resolve.complete)
        return;
    complete(resolve, NK_ERROR_CANCELLED, {});
    /* Fails for a name that a thread is resolving now, whose answer is then ignored. */
    if (resolve.started)
        (void)uv_cancel(reinterpret_cast<uv_req_t *>(&resolve.request));
}

template <typename Function> nk_result call(Function &&function) noexcept {
    nk::core::clear_error();
    return nk::core::result_boundary("nk_dns", std::forward<Function>(function));
}

} // namespace

namespace nk::io_net {

void shutdown_dns() noexcept {
    std::vector<std::shared_ptr<Resolve>> pending;
    {
        std::lock_guard lock(requests_mutex);
        for (const auto &entry : requests)
            pending.push_back(entry.second);
    }
    for (const auto &resolve : pending)
        (void)nk::io::IoLoop::instance().post(cancel, resolve);
}

} // namespace nk::io_net

extern "C" {

nk_result NK_CALL nk_dns_resolve(const char *host, nk_io_family family,
                                 nk_request_id *out_request) {
    return call([&]() -> nk_result {
        if (!out_request)
            return fail(NK_ERROR_INVALID_ARGUMENT, "out_request is null");
        *out_request = NK_INVALID_REQUEST_ID;
        if (!host || !host[0])
            return fail(NK_ERROR_INVALID_ARGUMENT, "a request needs a host name");
        if (family != NK_IO_FAMILY_NONE && family != NK_IO_FAMILY_IPV4 &&
            family != NK_IO_FAMILY_IPV6)
            return fail(NK_ERROR_INVALID_ARGUMENT, "unknown address family");
        if (const nk_result ready = nk::io_net::require_loop(); ready != NK_OK)
            return ready;
        auto resolve = std::make_shared<Resolve>();
        resolve->id = nk::core::next_request_id();
        resolve->host = host;
        resolve->family = family;
        const nk_request_id id = resolve->id;
        {
            std::lock_guard lock(requests_mutex);
            requests.emplace(id, resolve);
        }
        const nk_result posted = nk::io::IoLoop::instance().post(start, resolve);
        if (posted != NK_OK) {
            std::lock_guard lock(requests_mutex);
            requests.erase(id);
            return fail(posted, "the I/O loop is stopping");
        }
        *out_request = id;
        return NK_OK;
    });
}

nk_result NK_CALL nk_dns_cancel(nk_request_id request) {
    return call([&]() -> nk_result {
        std::shared_ptr<Resolve> resolve;
        {
            std::lock_guard lock(requests_mutex);
            const auto found = requests.find(request);
            if (found == requests.end())
                return fail(NK_ERROR_NOT_FOUND, "the request is complete or unknown");
            resolve = found->second;
        }
        return nk::io::IoLoop::instance().post(cancel, resolve);
    });
}

nk_result NK_CALL nk_dns_event_address(const nk_event *event, uint32_t index,
                                       nk_io_address *out_address) {
    return call([&]() -> nk_result {
        if (!nk::io_net::valid_struct(event) || !nk::io_net::valid_struct(out_address) ||
            event->kind != NK_EVENT_DNS_COMPLETE || index >= event->data_count || !event->data ||
            event->data_size / sizeof(nk_io_address) < event->data_count)
            return fail(NK_ERROR_INVALID_ARGUMENT,
                        "not an NK_EVENT_DNS_COMPLETE event with that address");
        std::memcpy(out_address,
                    static_cast<const std::byte *>(event->data) +
                        std::size_t{index} * sizeof(nk_io_address),
                    sizeof(nk_io_address));
        return NK_OK;
    });
}
}
