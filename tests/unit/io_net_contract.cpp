/*
 * nativekit_io.h against itself on the loopback interface. The test uses public functions only, so
 * that it runs unchanged with nativekit and with nativekit_io (ADR 0021).
 */
#include "nativekit.h"
#include "nativekit_io.h"
#include "nativekit_time.h"
#include "nativekit_window.h"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <filesystem>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace {

#define CHECK(condition)                                                                           \
    do {                                                                                           \
        if (!(condition)) {                                                                        \
            std::fprintf(stderr, "%s:%d: %s (last error: %s)\n", __FILE__, __LINE__, #condition,   \
                         nk_last_error());                                                         \
            std::exit(1);                                                                          \
        }                                                                                          \
    } while (false)

constexpr double k_wait_seconds = 10.0;

struct Seen {
    nk_event_kind kind = NK_EVENT_NONE;
    nk_handle source = NK_INVALID_HANDLE;
    nk_request_id request = NK_INVALID_REQUEST_ID;
    nk_result result = NK_OK;
    std::vector<nk_io_address> addresses;
};

std::deque<Seen> seen_events;

void poll_all() {
    for (;;) {
        nk_event event{};
        event.struct_size = sizeof(event);
        CHECK(nk_poll_event(&event) == NK_OK);
        if (event.kind == NK_EVENT_NONE)
            return;
        Seen seen;
        seen.kind = event.kind;
        seen.source = event.source;
        seen.request = event.request_id;
        seen.result = event.result;
        if (event.kind == NK_EVENT_DNS_COMPLETE) {
            for (std::uint32_t index = 0; index < event.data_count; ++index) {
                nk_io_address address{};
                address.struct_size = sizeof(address);
                CHECK(nk_dns_event_address(&event, index, &address) == NK_OK);
                seen.addresses.push_back(address);
            }
            nk_io_address beyond{};
            beyond.struct_size = sizeof(beyond);
            CHECK(nk_dns_event_address(&event, event.data_count, &beyond) ==
                  NK_ERROR_INVALID_ARGUMENT);
        }
        nk_event_release(&event);
        seen_events.push_back(std::move(seen));
    }
}

/** Pumps events until `done` answers true. */
template <typename Done> bool pump_until(Done &&done, double seconds = k_wait_seconds) {
    const double end = nk_time_seconds() + seconds;
    for (;;) {
        poll_all();
        if (done())
            return true;
        const double left = end - nk_time_seconds();
        if (left <= 0)
            return false;
        CHECK(nk_wait_events_timeout(std::min(left, 0.1)) == NK_OK);
    }
}

/** Takes the first event of a kind from a source out of those seen. */
bool take(nk_event_kind kind, nk_handle source, Seen *out = nullptr) {
    const auto found = std::find_if(seen_events.begin(), seen_events.end(), [&](const Seen &event) {
        return event.kind == kind && event.source == source;
    });
    if (found == seen_events.end())
        return false;
    if (out)
        *out = *found;
    seen_events.erase(found);
    return true;
}

Seen expect(nk_event_kind kind, nk_handle source) {
    Seen event;
    if (!pump_until([&] { return take(kind, source, &event); })) {
        std::fprintf(stderr, "no event %d from %u\n", static_cast<int>(kind), source);
        std::exit(1);
    }
    return event;
}

nk_io_address address_storage() {
    nk_io_address address{};
    address.struct_size = sizeof(address);
    return address;
}

nk_io_address loopback(std::uint16_t port) {
    auto address = address_storage();
    CHECK(nk_io_address_parse("127.0.0.1", port, &address) == NK_OK);
    return address;
}

std::vector<std::uint8_t> pattern(std::size_t size) {
    std::vector<std::uint8_t> data(size);
    std::uint32_t state = 0x9e3779b9u;
    for (auto &byte : data) {
        state = state * 1664525u + 1013904223u;
        byte = static_cast<std::uint8_t>(state >> 24);
    }
    return data;
}

/** TCP connections and pipes, which behave alike. */
struct Kind {
    nk_result (*accept)(nk_handle, nk_handle *);
    nk_result (*close_listener)(nk_handle);
    nk_result (*read)(nk_handle, std::uint8_t *, std::uint64_t, std::uint64_t *);
    nk_result (*write)(nk_handle, const void *, std::uint64_t);
    nk_result (*shutdown)(nk_handle);
    nk_result (*info)(nk_handle, nk_io_stream_info *);
    nk_result (*close)(nk_handle);
};

const Kind k_tcp = {nk_tcp_listener_accept, nk_tcp_listener_close, nk_tcp_read, nk_tcp_write,
                    nk_tcp_shutdown,        nk_tcp_info_get,       nk_tcp_close};
const Kind k_pipe = {nk_pipe_listener_accept, nk_pipe_listener_close, nk_pipe_read, nk_pipe_write,
                     nk_pipe_shutdown,        nk_pipe_info_get,       nk_pipe_close};

nk_io_stream_info info_of(const Kind &kind, nk_handle stream) {
    nk_io_stream_info info{};
    info.struct_size = sizeof(info);
    CHECK(kind.info(stream, &info) == NK_OK);
    return info;
}

nk_handle accept_one(const Kind &kind, nk_handle listener) {
    nk_handle stream = NK_INVALID_HANDLE;
    CHECK(pump_until([&] {
        const nk_result result = kind.accept(listener, &stream);
        CHECK(result == NK_OK || result == NK_IO_ERROR_WOULD_BLOCK);
        return result == NK_OK;
    }));
    CHECK(stream != NK_INVALID_HANDLE);
    return stream;
}

/** Reads what is buffered. True at the end of the peer's data. */
bool read_available(const Kind &kind, nk_handle stream, std::vector<std::uint8_t> &out) {
    std::uint8_t buffer[16 * 1024];
    for (;;) {
        std::uint64_t count = 0;
        const nk_result result = kind.read(stream, buffer, sizeof(buffer), &count);
        if (result == NK_IO_ERROR_WOULD_BLOCK)
            return false;
        CHECK(result == NK_OK);
        if (count == 0)
            return true;
        out.insert(out.end(), buffer, buffer + count);
    }
}

std::vector<std::uint8_t> read_exactly(const Kind &kind, nk_handle stream, std::size_t size) {
    std::vector<std::uint8_t> data;
    CHECK(pump_until([&] { return read_available(kind, stream, data) || data.size() >= size; }));
    CHECK(data.size() == size);
    return data;
}

void write_text(const Kind &kind, nk_handle stream, const char *text) {
    CHECK(kind.write(stream, text, std::strlen(text)) == NK_OK);
}

void expect_text(const Kind &kind, nk_handle stream, const char *text) {
    const auto data = read_exactly(kind, stream, std::strlen(text));
    CHECK(std::memcmp(data.data(), text, data.size()) == 0);
}

nk_tcp_listen_options listen_options() {
    nk_tcp_listen_options options{};
    options.struct_size = sizeof(options);
    return options;
}

nk_tcp_listener tcp_listen(const nk_tcp_listen_options &options, std::uint16_t &port) {
    nk_tcp_listener listener = NK_INVALID_HANDLE;
    CHECK(nk_tcp_listen(&options, &listener) == NK_OK);
    auto address = address_storage();
    CHECK(nk_tcp_listener_address(listener, &address) == NK_OK);
    CHECK(address.port != 0);
    port = address.port;
    return listener;
}

nk_tcp_connect_options connect_options(std::uint16_t port, const char *host = "127.0.0.1") {
    nk_tcp_connect_options options{};
    options.struct_size = sizeof(options);
    options.host = host;
    options.port = port;
    return options;
}

nk_tcp tcp_connect(const nk_tcp_connect_options &options) {
    nk_tcp tcp = NK_INVALID_HANDLE;
    CHECK(nk_tcp_connect(&options, &tcp) == NK_OK);
    return tcp;
}

struct Pair {
    nk_handle listener = NK_INVALID_HANDLE;
    nk_handle server = NK_INVALID_HANDLE;
    nk_handle client = NK_INVALID_HANDLE;
};

Pair tcp_pair(const nk_tcp_listen_options &options = listen_options()) {
    Pair pair;
    std::uint16_t port = 0;
    pair.listener = tcp_listen(options, port);
    pair.client = tcp_connect(connect_options(port));
    CHECK(expect(NK_EVENT_IO_CONNECTED, pair.client).result == NK_OK);
    pair.server = accept_one(k_tcp, pair.listener);
    return pair;
}

void close_pair(const Kind &kind, const Pair &pair) {
    CHECK(kind.close(pair.client) == NK_OK);
    CHECK(kind.close(pair.server) == NK_OK);
    CHECK(kind.close_listener(pair.listener) == NK_OK);
    seen_events.clear();
}

// ---------------------------------------------------------------------------

void test_addresses() {
    auto address = address_storage();
    char text[64];
    std::uint32_t size = sizeof(text);
    CHECK(nk_io_address_parse("192.0.2.7", 8080, &address) == NK_OK);
    CHECK(address.family == NK_IO_FAMILY_IPV4 && address.port == 8080);
    CHECK(address.bytes[0] == 192 && address.bytes[3] == 7);
    CHECK(nk_io_address_format(&address, text, &size) == NK_OK);
    CHECK(std::strcmp(text, "192.0.2.7") == 0 && size == 10);

    CHECK(nk_io_address_parse("2001:db8::1", 1, &address) == NK_OK);
    CHECK(address.family == NK_IO_FAMILY_IPV6 && address.bytes[0] == 0x20);
    size = 4;
    CHECK(nk_io_address_format(&address, text, &size) == NK_ERROR_BUFFER_TOO_SMALL);
    CHECK(size == sizeof("2001:db8::1"));
    CHECK(nk_io_address_format(&address, text, &size) == NK_OK);
    CHECK(std::strcmp(text, "2001:db8::1") == 0);

    CHECK(nk_io_address_parse("localhost", 1, &address) == NK_ERROR_INVALID_DATA);
    CHECK(nk_io_address_parse("1.2.3", 1, &address) == NK_ERROR_INVALID_DATA);
    CHECK(nk_io_address_parse(nullptr, 1, &address) == NK_ERROR_INVALID_ARGUMENT);
}

/** Echoes `size` bytes through a pair whose buffers are far smaller, then ends both sides. */
void echo(const Kind &kind, const Pair &pair, std::size_t size) {
    const auto sent = pattern(size);
    std::vector<std::uint8_t> received;
    std::vector<std::uint8_t> carry;
    std::size_t written = 0;
    bool client_ended = false;
    bool server_ended = false;
    bool client_done = false;
    CHECK(pump_until([&] {
        while (written < sent.size()) {
            const std::size_t count = std::min<std::size_t>(sent.size() - written, 10'000);
            const nk_result result = kind.write(pair.client, sent.data() + written, count);
            CHECK(result == NK_OK || result == NK_IO_ERROR_WOULD_BLOCK);
            if (result != NK_OK)
                break;
            written += count;
        }
        if (written == sent.size() && !std::exchange(client_ended, true))
            CHECK(kind.shutdown(pair.client) == NK_OK);
        if (!server_ended) {
            /* What the socket doesn't take now stays in `carry`, and the peer is not read. */
            bool end = false;
            if (carry.empty())
                end = read_available(kind, pair.server, carry);
            if (!carry.empty() && kind.write(pair.server, carry.data(), carry.size()) == NK_OK)
                carry.clear();
            if (end || (carry.empty() && read_available(kind, pair.server, carry))) {
                if (carry.empty()) {
                    server_ended = true;
                    CHECK(kind.shutdown(pair.server) == NK_OK);
                }
            }
        }
        client_done = client_done || read_available(kind, pair.client, received);
        return client_done;
    }));
    CHECK(received == sent);
    CHECK(expect(NK_EVENT_IO_CLOSED, pair.client).result == NK_OK);
    CHECK(expect(NK_EVENT_IO_CLOSED, pair.server).result == NK_OK);
    CHECK((info_of(kind, pair.client).flags & NK_IO_STREAM_CLOSED) != 0);
    CHECK(kind.write(pair.client, "x", 1) == NK_IO_ERROR_CLOSED);
}

void test_tcp_echo() {
    auto options = listen_options();
    options.read_high_water_bytes = 32 * 1024;
    options.write_high_water_bytes = 32 * 1024;
    const Pair pair = tcp_pair(options);
    const auto client = info_of(k_tcp, pair.client);
    const auto server = info_of(k_tcp, pair.server);
    CHECK(client.flags == NK_IO_STREAM_CONNECTED && server.flags == NK_IO_STREAM_CONNECTED);
    CHECK(client.local.port == server.remote.port && client.remote.port == server.local.port);
    CHECK(client.local.port != 0 && client.remote.bytes[0] == 127);
    CHECK(nk_tcp_set_no_delay(pair.client, 0) == NK_OK);
    CHECK(nk_tcp_set_no_delay(pair.client, 1) == NK_OK);
    CHECK(nk_tcp_set_keepalive(pair.client, 30) == NK_OK);
    CHECK(nk_tcp_set_keepalive(pair.client, 0) == NK_OK);
    echo(k_tcp, pair, 2 * 1024 * 1024);
    CHECK(nk_tcp_set_no_delay(pair.client, 1) == NK_IO_ERROR_CLOSED);
    close_pair(k_tcp, pair);
}

/** The peer doesn't read: writes must stop being taken, and memory must stay bounded. */
void backpressure(const Kind &kind, const Pair &pair, std::uint64_t high_water) {
    const auto chunk = pattern(16 * 1024);
    constexpr std::uint64_t k_limit = 256ull * 1024 * 1024;
    std::uint64_t written = 0;
    double blocked_since = 0;
    CHECK(pump_until([&] {
        nk_result result = NK_OK;
        while ((result = kind.write(pair.client, chunk.data(), chunk.size())) == NK_OK) {
            written += chunk.size();
            blocked_since = 0;
            CHECK(written < k_limit);
        }
        CHECK(result == NK_IO_ERROR_WOULD_BLOCK);
        CHECK(info_of(kind, pair.client).pending_bytes < high_water + chunk.size());
        if (blocked_since == 0)
            blocked_since = nk_time_seconds();
        return nk_time_seconds() - blocked_since > 0.3;
    }));
    /* One read of the I/O thread, at most 64 KiB, may pass the mark. */
    const auto stalled = info_of(kind, pair.server);
    CHECK(stalled.buffered_bytes >= high_water && stalled.buffered_bytes <= high_water + 64 * 1024);
    seen_events.clear();

    CHECK(kind.shutdown(pair.client) == NK_OK);
    CHECK(kind.write(pair.client, "x", 1) == NK_IO_ERROR_CLOSED);
    std::uint64_t received = 0;
    bool intact = true;
    CHECK(pump_until([&] {
        std::vector<std::uint8_t> data;
        const bool end = read_available(kind, pair.server, data);
        for (const auto byte : data)
            intact = intact && byte == chunk[received++ % chunk.size()];
        return end;
    }));
    CHECK(intact && received == written);
}

void test_tcp_backpressure() {
    auto options = listen_options();
    options.read_high_water_bytes = 64 * 1024;
    Pair pair;
    std::uint16_t port = 0;
    pair.listener = tcp_listen(options, port);
    auto client = connect_options(port);
    client.write_high_water_bytes = 64 * 1024;
    pair.client = tcp_connect(client);
    expect(NK_EVENT_IO_CONNECTED, pair.client);
    pair.server = accept_one(k_tcp, pair.listener);
    backpressure(k_tcp, pair, 64 * 1024);
    close_pair(k_tcp, pair);
}

/** A refused write is followed by one NK_EVENT_IO_WRITE_DRAIN once the peer reads. */
void test_tcp_write_drain() {
    auto options = listen_options();
    options.write_high_water_bytes = 32 * 1024;
    const Pair pair = tcp_pair(options);
    const auto chunk = pattern(64 * 1024);
    double blocked_since = 0;
    /* Until the kernel's buffers are full too. */
    CHECK(pump_until([&] {
        while (nk_tcp_write(pair.server, chunk.data(), chunk.size()) == NK_OK)
            blocked_since = 0;
        if (blocked_since == 0)
            blocked_since = nk_time_seconds();
        return nk_time_seconds() - blocked_since > 0.3;
    }));
    seen_events.clear();
    std::vector<std::uint8_t> data;
    CHECK(pump_until([&] {
        CHECK(!read_available(k_tcp, pair.client, data));
        return take(NK_EVENT_IO_WRITE_DRAIN, pair.server);
    }));
    CHECK(nk_tcp_write(pair.server, chunk.data(), chunk.size()) == NK_OK);
    close_pair(k_tcp, pair);
}

/** Without a read that finds nothing, more data makes no more events. */
void test_tcp_readiness_is_coalesced() {
    const Pair pair = tcp_pair();
    write_text(k_tcp, pair.client, "one");
    expect(NK_EVENT_IO_DATA, pair.server);
    write_text(k_tcp, pair.client, "two");
    CHECK(pump_until([&] { return info_of(k_tcp, pair.server).buffered_bytes == 6; }));
    CHECK(!pump_until([&] { return take(NK_EVENT_IO_DATA, pair.server); }, 0.1));
    expect_text(k_tcp, pair.server, "onetwo");
    std::uint64_t count = 0;
    std::uint8_t byte = 0;
    CHECK(nk_tcp_read(pair.server, &byte, 1, &count) == NK_IO_ERROR_WOULD_BLOCK);
    write_text(k_tcp, pair.client, "three");
    expect(NK_EVENT_IO_DATA, pair.server);
    expect_text(k_tcp, pair.server, "three");
    close_pair(k_tcp, pair);
}

void test_tcp_half_close() {
    const Pair pair = tcp_pair();
    write_text(k_tcp, pair.client, "question");
    CHECK(nk_tcp_shutdown(pair.client) == NK_OK);
    std::vector<std::uint8_t> data;
    CHECK(pump_until([&] { return read_available(k_tcp, pair.server, data); }));
    CHECK(std::string(data.begin(), data.end()) == "question");
    CHECK((info_of(k_tcp, pair.server).flags & (NK_IO_STREAM_END | NK_IO_STREAM_CLOSED)) ==
          NK_IO_STREAM_END);
    write_text(k_tcp, pair.server, "answer");
    expect_text(k_tcp, pair.client, "answer");
    CHECK(nk_tcp_shutdown(pair.server) == NK_OK);
    CHECK(expect(NK_EVENT_IO_CLOSED, pair.server).result == NK_OK);
    CHECK(expect(NK_EVENT_IO_CLOSED, pair.client).result == NK_OK);
    close_pair(k_tcp, pair);
}

/** Writes are taken before the connection is made; a host name is resolved on the way. */
void test_tcp_connect_by_name() {
    std::uint16_t port = 0;
    const auto listener = tcp_listen(listen_options(), port);
    auto options = connect_options(port, "localhost");
    options.timeout_ms = 10'000;
    options.keepalive_seconds = 60;
    const auto client = tcp_connect(options);
    write_text(k_tcp, client, "early");
    const auto server = accept_one(k_tcp, listener);
    expect_text(k_tcp, server, "early");
    close_pair(k_tcp, {listener, server, client});
}

void test_tcp_failures() {
    std::uint16_t port = 0;
    auto listener = tcp_listen(listen_options(), port);

    auto options = listen_options();
    options.port = port;
    nk_tcp_listener second = 1;
    CHECK(nk_tcp_listen(&options, &second) == NK_IO_ERROR_ADDRESS_IN_USE);
    CHECK(second == NK_INVALID_HANDLE);
    options.host = "localhost";
    CHECK(nk_tcp_listen(&options, &second) == NK_ERROR_INVALID_ARGUMENT);

    /* The port is free when the close returns, and nobody listens there. */
    CHECK(nk_tcp_listener_close(listener) == NK_OK);
    CHECK(nk_tcp_listener_close(listener) == NK_ERROR_INVALID_HANDLE);
    const auto refused = tcp_connect(connect_options(port));
    CHECK(expect(NK_EVENT_IO_CLOSED, refused).result == NK_IO_ERROR_CONNECTION);
    std::uint8_t byte = 0;
    std::uint64_t count = 0;
    CHECK(nk_tcp_read(refused, &byte, 1, &count) == NK_IO_ERROR_CONNECTION);
    CHECK(nk_tcp_close(refused) == NK_OK);
    CHECK(nk_tcp_close(refused) == NK_ERROR_INVALID_HANDLE);
    CHECK(nk_tcp_read(refused, &byte, 1, &count) == NK_ERROR_INVALID_HANDLE);
    CHECK(nk_tcp_write(refused, &byte, 1) == NK_ERROR_INVALID_HANDLE);

    options = listen_options();
    options.port = port;
    listener = tcp_listen(options, port);
    /* A handle of one kind is not one of another. */
    CHECK(nk_tcp_close(listener) == NK_ERROR_INVALID_HANDLE);
    CHECK(nk_pipe_listener_close(listener) == NK_ERROR_INVALID_HANDLE);

    /* A close that leaves data unread, or a reset, ends the other side. */
    const auto client = tcp_connect(connect_options(port));
    const auto server = accept_one(k_tcp, listener);
    write_text(k_tcp, client, "never read");
    expect(NK_EVENT_IO_DATA, server);
    CHECK(nk_tcp_close(server) == NK_OK);
    CHECK(pump_until([&] {
        const nk_result result = nk_tcp_read(client, &byte, 1, &count);
        return result != NK_IO_ERROR_WOULD_BLOCK && count == 0;
    }));
    CHECK(nk_tcp_close(client) == NK_OK);
    CHECK(nk_tcp_listener_close(listener) == NK_OK);
    seen_events.clear();
}

void test_tcp_close_reports_nothing() {
    const Pair pair = tcp_pair();
    CHECK(nk_tcp_close(pair.client) == NK_OK);
    expect(NK_EVENT_IO_DATA, pair.server);
    CHECK(!take(NK_EVENT_IO_CLOSED, pair.client));
    CHECK(nk_tcp_close(pair.server) == NK_OK);
    /* Connections nobody took go with their listener. */
    auto address = address_storage();
    CHECK(nk_tcp_listener_address(pair.listener, &address) == NK_OK);
    const auto untaken = tcp_connect(connect_options(address.port));
    expect(NK_EVENT_IO_CONNECTED, untaken);
    expect(NK_EVENT_IO_ACCEPT, pair.listener);
    CHECK(nk_tcp_listener_close(pair.listener) == NK_OK);
    CHECK(pump_until([&] {
        std::uint8_t byte = 0;
        std::uint64_t count = 0;
        return nk_tcp_read(untaken, &byte, 1, &count) != NK_IO_ERROR_WOULD_BLOCK;
    }));
    CHECK(nk_tcp_close(untaken) == NK_OK);
    seen_events.clear();
}

/** More connections than the listener keeps wait in the kernel, and all are served. */
void test_tcp_many_connections() {
    constexpr std::size_t k_count = 100;
    auto options = listen_options();
    options.max_pending = 4;
    std::uint16_t port = 0;
    const auto listener = tcp_listen(options, port);
    std::vector<nk_tcp> clients;
    for (std::size_t index = 0; index < k_count; ++index) {
        clients.push_back(tcp_connect(connect_options(port)));
        const auto number = static_cast<std::uint8_t>(index);
        CHECK(nk_tcp_write(clients.back(), &number, 1) == NK_OK);
    }
    std::vector<nk_tcp> servers;
    std::vector<bool> answered(k_count);
    for (std::size_t index = 0; index < k_count; ++index) {
        servers.push_back(accept_one(k_tcp, listener));
        const auto number = read_exactly(k_tcp, servers.back(), 1).front();
        CHECK(number < k_count && !answered[number]);
        answered[number] = true;
        CHECK(nk_tcp_write(servers.back(), &number, 1) == NK_OK);
    }
    for (std::size_t index = 0; index < k_count; ++index)
        CHECK(read_exactly(k_tcp, clients[index], 1).front() == index);
    for (std::size_t index = 0; index < k_count; ++index) {
        CHECK(nk_tcp_close(clients[index]) == NK_OK);
        CHECK(nk_tcp_close(servers[index]) == NK_OK);
    }
    CHECK(nk_tcp_listener_close(listener) == NK_OK);
    seen_events.clear();
}

void test_tcp_reuse_port() {
#if defined(__linux__)
    auto options = listen_options();
    options.flags = NK_TCP_REUSE_PORT;
    std::uint16_t port = 0;
    const auto first = tcp_listen(options, port);
    options.port = port;
    const auto second = tcp_listen(options, port);
    std::vector<nk_tcp> open;
    std::size_t counts[2] = {0, 0};
    for (int index = 0; index < 64; ++index)
        open.push_back(tcp_connect(connect_options(port)));
    CHECK(pump_until([&] {
        const nk_tcp_listener listeners[2] = {first, second};
        for (std::size_t which = 0; which < 2; ++which) {
            nk_tcp tcp = NK_INVALID_HANDLE;
            while (nk_tcp_listener_accept(listeners[which], &tcp) == NK_OK) {
                open.push_back(tcp);
                ++counts[which];
            }
        }
        return counts[0] + counts[1] == 64;
    }));
    /* The kernel spreads by a hash of the ports: all on one side has odds of 2 to the -63. */
    CHECK(counts[0] > 0 && counts[1] > 0);
    for (const auto tcp : open)
        CHECK(nk_tcp_close(tcp) == NK_OK);
    CHECK(nk_tcp_listener_close(first) == NK_OK);
    CHECK(nk_tcp_listener_close(second) == NK_OK);
    seen_events.clear();
#endif
}

void test_tcp_timeout() {
#if defined(__linux__)
    /* Linux drops connection requests while a listener's queue is full. */
    auto options = listen_options();
    options.backlog = 1;
    options.max_pending = 1;
    std::uint16_t port = 0;
    const auto listener = tcp_listen(options, port);
    auto connect = connect_options(port);
    connect.timeout_ms = 300;
    std::vector<nk_tcp> clients;
    for (int index = 0; index < 12; ++index)
        clients.push_back(tcp_connect(connect));
    std::size_t timed_out = 0;
    CHECK(pump_until([&] {
        for (const auto client : clients) {
            Seen event;
            if (take(NK_EVENT_IO_CLOSED, client, &event)) {
                CHECK(event.result == NK_IO_ERROR_TIMEOUT);
                ++timed_out;
            }
        }
        return timed_out > 0;
    }));
    for (const auto client : clients)
        CHECK(nk_tcp_close(client) == NK_OK);
    CHECK(nk_tcp_listener_close(listener) == NK_OK);
    seen_events.clear();
#endif
}

void test_tcp_ipv6() {
    auto options = listen_options();
    options.host = "::1";
    options.flags = NK_TCP_IPV6_ONLY;
    nk_tcp_listener listener = NK_INVALID_HANDLE;
    if (nk_tcp_listen(&options, &listener) != NK_OK) {
        std::puts("  this machine has no IPv6 loopback address; skipped");
        return;
    }
    auto address = address_storage();
    CHECK(nk_tcp_listener_address(listener, &address) == NK_OK);
    CHECK(address.family == NK_IO_FAMILY_IPV6);
    const auto client = tcp_connect(connect_options(address.port, "::1"));
    expect(NK_EVENT_IO_CONNECTED, client);
    const auto server = accept_one(k_tcp, listener);
    CHECK(info_of(k_tcp, server).remote.family == NK_IO_FAMILY_IPV6);
    write_text(k_tcp, client, "six");
    expect_text(k_tcp, server, "six");
    close_pair(k_tcp, {listener, server, client});
}

/** The functions may be called from any thread. */
void test_other_threads() {
    const Pair pair = tcp_pair();
    constexpr int k_threads = 4;
    constexpr int k_writes = 500;
    std::vector<std::thread> threads;
    for (int index = 0; index < k_threads; ++index) {
        threads.emplace_back([&pair] {
            for (int write = 0; write < k_writes; ++write) {
                while (nk_tcp_write(pair.client, "abcdefgh", 8) == NK_IO_ERROR_WOULD_BLOCK)
                    std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
        });
    }
    const auto data = read_exactly(k_tcp, pair.server, k_threads * k_writes * 8);
    for (auto &thread : threads)
        thread.join();
    for (std::size_t index = 0; index < data.size(); ++index)
        CHECK(data[index] == 'a' + index % 8);
    close_pair(k_tcp, pair);
}

// ---------------------------------------------------------------------------

nk_udp_options udp_options() {
    nk_udp_options options{};
    options.struct_size = sizeof(options);
    return options;
}

nk_udp_info udp_info(nk_udp udp) {
    nk_udp_info info{};
    info.struct_size = sizeof(info);
    CHECK(nk_udp_info_get(udp, &info) == NK_OK);
    return info;
}

nk_udp udp_open(const nk_udp_options &options) {
    nk_udp udp = NK_INVALID_HANDLE;
    CHECK(nk_udp_open(&options, &udp) == NK_OK);
    CHECK(udp_info(udp).local.port != 0);
    return udp;
}

std::string receive_text(nk_udp udp, nk_io_address &from) {
    std::vector<std::uint8_t> buffer(65535);
    std::uint64_t count = 0;
    CHECK(pump_until([&] {
        const nk_result result = nk_udp_receive(udp, buffer.data(), buffer.size(), &count, &from);
        CHECK(result == NK_OK || result == NK_IO_ERROR_WOULD_BLOCK);
        return result == NK_OK;
    }));
    return std::string(buffer.begin(), buffer.begin() + static_cast<std::ptrdiff_t>(count));
}

void test_udp_round_trip() {
    const auto first = udp_open(udp_options());
    const auto second = udp_open(udp_options());
    const auto first_port = udp_info(first).local.port;
    auto to = udp_info(second).local;
    auto from = address_storage();

    CHECK(nk_udp_send(first, &to, "ping", 4) == NK_OK);
    expect(NK_EVENT_IO_DATA, second);
    CHECK(receive_text(second, from) == "ping");
    CHECK(from.port == first_port && from.family == NK_IO_FAMILY_IPV4 && from.bytes[0] == 127);
    /* The sender's address is what an answer is sent to. */
    CHECK(nk_udp_send(second, &from, "pong", 4) == NK_OK);
    CHECK(receive_text(first, from) == "pong");
    CHECK(from.port == to.port);

    /* Datagrams keep their bounds, also empty ones, and wait for a buffer that holds them. */
    CHECK(nk_udp_send(first, &to, nullptr, 0) == NK_OK);
    CHECK(nk_udp_send(first, &to, "longer", 6) == NK_OK);
    CHECK(receive_text(second, from).empty());
    std::uint8_t small[2];
    std::uint64_t count = 0;
    CHECK(pump_until([&] {
        return nk_udp_receive(second, small, sizeof(small), &count, &from) !=
               NK_IO_ERROR_WOULD_BLOCK;
    }));
    CHECK(nk_udp_receive(second, small, sizeof(small), &count, &from) == NK_ERROR_BUFFER_TOO_SMALL);
    CHECK(count == 6);
    CHECK(receive_text(second, from) == "longer");

    const std::vector<std::uint8_t> huge(70'000);
    CHECK(nk_udp_send(first, &to, huge.data(), huge.size()) == NK_ERROR_PAYLOAD_TOO_LARGE);
    CHECK(nk_udp_send(first, nullptr, "x", 1) == NK_ERROR_INVALID_ARGUMENT);

    CHECK(nk_udp_close(first) == NK_OK);
    CHECK(nk_udp_close(first) == NK_ERROR_INVALID_HANDLE);
    CHECK(nk_udp_send(first, &to, "x", 1) == NK_ERROR_INVALID_HANDLE);
    /* The port is free when the close returns. */
    auto options = udp_options();
    options.port = first_port;
    CHECK(nk_udp_close(udp_open(options)) == NK_OK);
    CHECK(nk_udp_close(second) == NK_OK);
    seen_events.clear();
}

/** A receiver that doesn't read stops at its mark; what the kernel drops then is UDP's nature. */
void test_udp_backpressure() {
    auto options = udp_options();
    options.read_high_water_bytes = 8 * 1024;
    const auto receiver = udp_open(options);
    const auto sender = udp_open(udp_options());
    const auto to = udp_info(receiver).local;
    const auto datagram = pattern(1000);
    for (int index = 0; index < 64; ++index)
        CHECK(nk_udp_send(sender, &to, datagram.data(), datagram.size()) == NK_OK);
    CHECK(pump_until([&] {
        return udp_info(sender).pending_bytes == 0 && udp_info(receiver).buffered_bytes >= 8 * 1024;
    }));
    CHECK(!pump_until([] { return false; }, 0.1));
    CHECK(udp_info(receiver).buffered_bytes < 8 * 1024 + 1064);
    CHECK(udp_info(sender).send_failures == 0);
    /* Reading goes on below the mark: more arrive than were held. */
    int received = 0;
    CHECK(pump_until([&] {
        std::uint8_t buffer[2000];
        std::uint64_t count = 0;
        auto from = address_storage();
        while (nk_udp_receive(receiver, buffer, sizeof(buffer), &count, &from) == NK_OK) {
            CHECK(count == datagram.size());
            CHECK(std::memcmp(buffer, datagram.data(), count) == 0);
            ++received;
        }
        return received > 16;
    }));
    CHECK(nk_udp_close(receiver) == NK_OK);
    CHECK(nk_udp_close(sender) == NK_OK);
    seen_events.clear();
}

void test_udp_multicast() {
    auto options = udp_options();
    options.host = "0.0.0.0";
    options.flags = NK_UDP_REUSE_ADDRESS | NK_UDP_BROADCAST;
    const auto udp = udp_open(options);
    CHECK(nk_udp_set_broadcast(udp, 0) == NK_OK);
    CHECK(nk_udp_set_broadcast(udp, 1) == NK_OK);
    CHECK(nk_udp_set_multicast(udp, 1, 1) == NK_OK);
    CHECK(nk_udp_set_multicast(udp, 0, 1) == NK_ERROR_INVALID_ARGUMENT);
    CHECK(nk_udp_set_membership(udp, "not a group", nullptr, 1) == NK_ERROR_INVALID_ARGUMENT);
#if defined(__linux__)
    /* The loopback interface can be named, so this needs no network. */
    CHECK(nk_udp_set_membership(udp, "239.255.83.1", "127.0.0.1", 1) == NK_OK);
    CHECK(nk_udp_set_membership(udp, "239.255.83.1", "127.0.0.1", 0) == NK_OK);
#endif
    CHECK(nk_udp_close(udp) == NK_OK);
    seen_events.clear();
}

// ---------------------------------------------------------------------------

std::string pipe_path(const char *name) {
    const auto unique =
        std::string("nk-io-") + std::to_string(nk_time_now_ns() % 1'000'000'000) + "-" + name;
#if defined(_WIN32)
    return "\\\\.\\pipe\\" + unique;
#else
    return (std::filesystem::temp_directory_path() / unique).string();
#endif
}

nk_pipe_listener pipe_listen(const std::string &path, std::uint64_t high_water = 0) {
    nk_pipe_listen_options options{};
    options.struct_size = sizeof(options);
    options.path = path.c_str();
    options.read_high_water_bytes = high_water;
    options.write_high_water_bytes = high_water;
    nk_pipe_listener listener = NK_INVALID_HANDLE;
    CHECK(nk_pipe_listen(&options, &listener) == NK_OK);
    return listener;
}

nk_pipe pipe_connect(const std::string &path, std::uint64_t high_water = 0) {
    nk_pipe_connect_options options{};
    options.struct_size = sizeof(options);
    options.path = path.c_str();
    options.read_high_water_bytes = high_water;
    options.write_high_water_bytes = high_water;
    nk_pipe pipe = NK_INVALID_HANDLE;
    CHECK(nk_pipe_connect(&options, &pipe) == NK_OK);
    return pipe;
}

void test_pipe() {
    const auto path = pipe_path("echo");
    const auto listener = pipe_listen(path);
    nk_pipe_listen_options again{};
    again.struct_size = sizeof(again);
    again.path = path.c_str();
    nk_pipe_listener second = NK_INVALID_HANDLE;
    CHECK(nk_pipe_listen(&again, &second) == NK_IO_ERROR_ADDRESS_IN_USE);

    const auto client = pipe_connect(path);
    CHECK(expect(NK_EVENT_IO_CONNECTED, client).result == NK_OK);
    const auto server = accept_one(k_pipe, listener);
    CHECK(info_of(k_pipe, server).remote.family == NK_IO_FAMILY_NONE);
    write_text(k_pipe, client, "hello");
    expect_text(k_pipe, server, "hello");
    write_text(k_pipe, server, "world");
    expect_text(k_pipe, client, "world");
    CHECK(nk_tcp_close(client) == NK_ERROR_INVALID_HANDLE);
#if !defined(_WIN32)
    echo(k_pipe, {listener, server, client}, 1024 * 1024);
#endif
    close_pair(k_pipe, {listener, server, client});

#if !defined(_WIN32)
    CHECK(!std::filesystem::exists(path));
#endif
    const auto missing = pipe_connect(path);
    const auto closed = expect(NK_EVENT_IO_CLOSED, missing);
    CHECK(closed.result == NK_ERROR_NOT_FOUND);
    CHECK(nk_pipe_close(missing) == NK_OK);
}

void test_pipe_backpressure() {
#if !defined(_WIN32)
    constexpr std::uint64_t k_high_water = 64 * 1024;
    const auto path = pipe_path("slow");
    Pair pair;
    pair.listener = pipe_listen(path, k_high_water);
    pair.client = pipe_connect(path, k_high_water);
    expect(NK_EVENT_IO_CONNECTED, pair.client);
    pair.server = accept_one(k_pipe, pair.listener);
    backpressure(k_pipe, pair, k_high_water);
    close_pair(k_pipe, pair);
#endif
}

// ---------------------------------------------------------------------------

Seen expect_resolved(nk_request_id request) {
    Seen result;
    CHECK(pump_until([&] {
        for (auto event = seen_events.begin(); event != seen_events.end(); ++event) {
            if (event->kind == NK_EVENT_DNS_COMPLETE && event->request == request) {
                result = *event;
                seen_events.erase(event);
                return true;
            }
        }
        return false;
    }));
    return result;
}

nk_request_id resolve(const char *host, nk_io_family family) {
    nk_request_id request = NK_INVALID_REQUEST_ID;
    CHECK(nk_dns_resolve(host, family, &request) == NK_OK);
    CHECK(request != NK_INVALID_REQUEST_ID);
    return request;
}

void test_dns() {
    const auto any = expect_resolved(resolve("localhost", NK_IO_FAMILY_NONE));
    CHECK(any.result == NK_OK && !any.addresses.empty());
    const auto four = expect_resolved(resolve("localhost", NK_IO_FAMILY_IPV4));
    CHECK(four.result == NK_OK && !four.addresses.empty());
    for (const auto &address : four.addresses) {
        CHECK(address.family == NK_IO_FAMILY_IPV4 && address.port == 0);
        CHECK(address.bytes[0] == 127);
    }
    const auto literal = expect_resolved(resolve("::1", NK_IO_FAMILY_IPV6));
    CHECK(literal.result == NK_OK && literal.addresses.size() == 1);
    CHECK(literal.addresses[0].family == NK_IO_FAMILY_IPV6 && literal.addresses[0].bytes[15] == 1);

    /* A label may have 63 bytes, so that no resolver sends this. */
    const auto bad = expect_resolved(resolve(std::string(100, 'x').c_str(), NK_IO_FAMILY_NONE));
    CHECK(bad.result == NK_IO_ERROR_DNS && bad.addresses.empty());

    nk_request_id request = NK_INVALID_REQUEST_ID;
    CHECK(nk_dns_resolve("", NK_IO_FAMILY_NONE, &request) == NK_ERROR_INVALID_ARGUMENT);
    CHECK(nk_dns_resolve("localhost", 5, &request) == NK_ERROR_INVALID_ARGUMENT);

    for (int index = 0; index < 20; ++index) {
        request = resolve("localhost", NK_IO_FAMILY_NONE);
        const nk_result canceled = nk_dns_cancel(request);
        CHECK(canceled == NK_OK || canceled == NK_ERROR_NOT_FOUND);
        const auto event = expect_resolved(request);
        CHECK(event.result == NK_OK || event.result == NK_ERROR_CANCELLED);
        CHECK(nk_dns_cancel(request) == NK_ERROR_NOT_FOUND);
    }
}

// ---------------------------------------------------------------------------

void init() {
    nk_init_options options{};
    options.struct_size = sizeof(options);
    options.api_version = NK_API_VERSION;
    CHECK(nk_init(&options) == NK_OK);
    CHECK((nk_get_capabilities() & NK_CAP_ASYNC_IO) != 0);
}

/** nk_shutdown() ends what the application left open, in whatever state it is. */
void test_shutdown_with_open_handles() {
    const Pair pair = tcp_pair();
    const auto chunk = pattern(64 * 1024);
    while (nk_tcp_write(pair.client, chunk.data(), chunk.size()) == NK_OK) {
    }
    const auto path = pipe_path("open");
    const auto pipe_listener = pipe_listen(path);
    const auto pipe = pipe_connect(path);
    const auto udp = udp_open(udp_options());
    const auto to = loopback(udp_info(udp).local.port);
    CHECK(nk_udp_send(udp, &to, "x", 1) == NK_OK);
    (void)resolve("localhost", NK_IO_FAMILY_NONE);
    auto address = address_storage();
    CHECK(nk_tcp_listener_address(pair.listener, &address) == NK_OK);
    (void)tcp_connect(connect_options(address.port, "localhost"));
    (void)tcp_connect(connect_options(address.port));

    nk_shutdown();
    seen_events.clear();
    std::uint64_t count = 0;
    std::uint8_t byte = 0;
    CHECK(nk_tcp_read(pair.client, &byte, 1, &count) != NK_OK);
    CHECK(nk_pipe_close(pipe) != NK_OK);
    CHECK(nk_pipe_listener_close(pipe_listener) != NK_OK);
    CHECK(nk_udp_close(udp) != NK_OK);
#if !defined(_WIN32)
    CHECK(!std::filesystem::exists(path));
#endif
    auto options = listen_options();
    nk_tcp_listener listener = NK_INVALID_HANDLE;
    CHECK(nk_tcp_listen(&options, &listener) == NK_ERROR_NOT_INITIALIZED);

    init();
    options.port = address.port;
    std::uint16_t port = 0;
    CHECK(nk_tcp_listener_close(tcp_listen(options, port)) == NK_OK);
}

struct Test {
    const char *name;
    void (*run)();
};

constexpr Test k_tests[] = {
    {"addresses", test_addresses},
    {"tcp echo", test_tcp_echo},
    {"tcp backpressure", test_tcp_backpressure},
    {"tcp write drain", test_tcp_write_drain},
    {"tcp coalesced readiness", test_tcp_readiness_is_coalesced},
    {"tcp half close", test_tcp_half_close},
    {"tcp connect by name", test_tcp_connect_by_name},
    {"tcp failures", test_tcp_failures},
    {"tcp close reports nothing", test_tcp_close_reports_nothing},
    {"tcp many connections", test_tcp_many_connections},
    {"tcp reuse port", test_tcp_reuse_port},
    {"tcp timeout", test_tcp_timeout},
    {"tcp ipv6", test_tcp_ipv6},
    {"other threads", test_other_threads},
    {"udp round trip", test_udp_round_trip},
    {"udp backpressure", test_udp_backpressure},
    {"udp multicast", test_udp_multicast},
    {"pipe", test_pipe},
    {"pipe backpressure", test_pipe_backpressure},
    {"dns", test_dns},
    {"shutdown with open handles", test_shutdown_with_open_handles},
    {"tcp echo after a restart", test_tcp_echo},
};

} // namespace

int main() {
    init();
    for (const auto &test : k_tests) {
        std::printf("%s\n", test.name);
        std::fflush(stdout);
        test.run();
    }
    nk_shutdown();
    std::puts("io_net_contract: ok");
    return 0;
}
