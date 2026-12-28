#include "nativekit.h"
#include "nativekit_http_server.h"
#include "nativekit_time.h"
#include "nativekit_window.h"

#include "core/runtime.hpp"

#include <arpa/inet.h>
#include <fcntl.h>
#include <malloc.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/epoll.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cassert>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <vector>

namespace {

using Clock = std::chrono::steady_clock;

uint64_t now_ns() noexcept {
    return static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now().time_since_epoch())
            .count());
}

uint64_t read_rss_kb() {
    std::ifstream f("/proc/self/status");
    std::string line;
    while (std::getline(f, line)) {
        if (line.rfind("VmRSS:", 0) == 0) {
            return std::strtoull(line.c_str() + 6, nullptr, 10);
        }
    }
    return 0;
}

void raise_nofile_limit(rlim_t want) {
    rlimit rl{};
    if (getrlimit(RLIMIT_NOFILE, &rl) == 0) {
        if (rl.rlim_cur < want) {
            rl.rlim_cur = std::min(want, rl.rlim_max);
            setrlimit(RLIMIT_NOFILE, &rl);
        }
    }
}

uint64_t fnv1a_step(uint64_t h, const uint8_t *data, size_t len) noexcept {
    for (size_t i = 0; i < len; ++i) {
        h ^= data[i];
        h *= 1099511628211ull;
    }
    return h;
}

constexpr uint64_t k_fnv_offset = 14695981039346656037ull;

int connect_nonblocking(uint16_t port) {
    int fd = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK, 0);
    if (fd < 0)
        return -1;
    int one = 1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
    int r = connect(fd, reinterpret_cast<sockaddr *>(&addr), sizeof(addr));
    if (r != 0 && errno != EINPROGRESS) {
        close(fd);
        return -1;
    }
    return fd;
}

int connect_blocking(uint16_t port) {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    assert(fd >= 0);
    int one = 1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
    timeval tv{};
    tv.tv_sec = 10;
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    assert(inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr) == 1);
    assert(connect(fd, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) == 0);
    return fd;
}

bool send_all_blocking(int fd, const void *data, size_t len) {
    const auto *p = static_cast<const char *>(data);
    while (len > 0) {
        ssize_t n = send(fd, p, len, MSG_NOSIGNAL);
        if (n <= 0)
            return false;
        p += n;
        len -= static_cast<size_t>(n);
    }
    return true;
}

double percentile_us(std::vector<uint64_t> &samples_ns, double p) {
    if (samples_ns.empty())
        return 0.0;
    std::sort(samples_ns.begin(), samples_ns.end());
    size_t idx = static_cast<size_t>((p / 100.0) * static_cast<double>(samples_ns.size() - 1));
    return static_cast<double>(samples_ns[idx]) / 1000.0;
}

// ---------------------------------------------------------------------------
// 1. Measure I/O-thread -> EventQueue hop cost
// ---------------------------------------------------------------------------
void bench_io_to_event_queue_hop() {
    constexpr int k_iters = 10000;
    std::vector<uint64_t> hops;
    hops.reserve(k_iters);

    std::atomic<int> trigger{0};
    std::atomic<uint64_t> posted_ns{0};
    std::atomic<bool> stop_worker{false};

    std::thread producer([&] {
        int seen = 0;
        while (!stop_worker.load(std::memory_order_acquire)) {
            int cur = trigger.load(std::memory_order_acquire);
            if (cur == seen)
                continue;
            seen = cur;
            posted_ns.store(now_ns(), std::memory_order_release);
            nk::core::QueuedEvent q{};
            q.kind = NK_EVENT_HTTP_SERVER_WRITE_DRAIN;
            q.request_id = static_cast<nk_request_id>(seen);
            q.result = NK_OK;
            (void)nk::core::push_event(std::move(q));
        }
    });

    nk_event ev{};
    ev.struct_size = sizeof(ev);

    for (int i = 1; i <= k_iters; ++i) {
        trigger.store(i, std::memory_order_release);
        for (;;) {
            (void)nk_wait_events_timeout(0.05);
            assert(nk_poll_event(&ev) == NK_OK);
            if (ev.kind == NK_EVENT_HTTP_SERVER_WRITE_DRAIN) {
                const uint64_t t1 = now_ns();
                const uint64_t t0 = posted_ns.load(std::memory_order_acquire);
                if (t1 >= t0)
                    hops.push_back(t1 - t0);
                nk_event_release(&ev);
                break;
            }
            nk_event_release(&ev);
        }
    }

    stop_worker.store(true, std::memory_order_release);
    producer.join();

    const double p50 = percentile_us(hops, 50.0);
    const double p95 = percentile_us(hops, 95.0);
    const double p99 = percentile_us(hops, 99.0);
    std::printf("BENCH_HOP iters=%d p50_us=%.2f p95_us=%.2f p99_us=%.2f\n", k_iters, p50, p95, p99);
}

// ---------------------------------------------------------------------------
// 2. 1,000 keep-alive clients + 1,000 SSE watchers from one I/O thread
//    Client load generator runs in a forked child so server RSS is exact!
// ---------------------------------------------------------------------------
struct ClientConn {
    int fd = -1;
    bool is_sse = false;
    bool connected = false;
    bool req_sent = false;
    uint64_t req_start_ns = 0;
    int completed = 0;
    int sse_events_received = 0;
    std::string rbuf;
    std::string wbuf;
    size_t woff = 0;
};

struct ChildReport {
    uint64_t total_ka_requests;
    uint64_t elapsed_ns;
    uint32_t sse_watchers_ok;
    uint32_t sse_total_events;
    double p50_us;
    double p95_us;
    double p99_us;
    double p999_us;
};

void run_forked_client_driver(uint16_t port, int report_fd, int k_ka_clients, int k_sse_clients,
                              int reqs_per_ka_client) {
    raise_nofile_limit(16384);
    int ep = epoll_create1(0);
    assert(ep >= 0);

    const int total = k_ka_clients + k_sse_clients;
    std::vector<ClientConn> conns(total);
    std::unordered_map<int, int> fd_to_idx;
    fd_to_idx.reserve(total * 2);

    const std::string ka_req = "GET /ping HTTP/1.1\r\nHost: localhost\r\n\r\n";
    const std::string sse_req = "GET /events HTTP/1.1\r\nHost: localhost\r\n\r\n";

    // Connect all 1,000 SSE clients first, then all 1,000 keep-alive clients.
    for (int i = 0; i < total; ++i) {
        conns[i].is_sse = (i < k_sse_clients);
        conns[i].fd = connect_nonblocking(port);
        assert(conns[i].fd >= 0);
        conns[i].wbuf = conns[i].is_sse ? sse_req : "";
        fd_to_idx[conns[i].fd] = i;

        epoll_event ev{};
        ev.events = EPOLLIN | EPOLLOUT | EPOLLRDHUP;
        ev.data.fd = conns[i].fd;
        assert(epoll_ctl(ep, EPOLL_CTL_ADD, conns[i].fd, &ev) == 0);
    }

    std::vector<uint64_t> latencies;
    latencies.reserve(static_cast<size_t>(k_ka_clients) * reqs_per_ka_client);

    int sse_headers_ready = 0;
    int ka_connected = 0;
    bool ka_started = false;
    uint64_t bench_start_ns = 0;
    uint64_t total_ka_done = 0;
    const uint64_t target_ka = static_cast<uint64_t>(k_ka_clients) * reqs_per_ka_client;

    std::vector<epoll_event> events(512);
    char tmp[8192];

    while (total_ka_done < target_ka || sse_headers_ready < k_sse_clients) {
        int n = epoll_wait(ep, events.data(), static_cast<int>(events.size()), 100);
        if (n < 0 && errno == EINTR)
            continue;

        for (int e = 0; e < n; ++e) {
            int fd = events[e].data.fd;
            auto it = fd_to_idx.find(fd);
            if (it == fd_to_idx.end())
                continue;
            ClientConn &c = conns[it->second];

            if (!c.connected && (events[e].events & EPOLLOUT)) {
                int so_err = 0;
                socklen_t slen = sizeof(so_err);
                getsockopt(fd, SOL_SOCKET, SO_ERROR, &so_err, &slen);
                assert(so_err == 0);
                c.connected = true;
                if (!c.is_sse)
                    ++ka_connected;
            }

            if (c.connected && !c.wbuf.empty() && (events[e].events & EPOLLOUT)) {
                if (!c.is_sse && c.woff == 0)
                    c.req_start_ns = now_ns();
                while (c.woff < c.wbuf.size()) {
                    ssize_t w =
                        send(fd, c.wbuf.data() + c.woff, c.wbuf.size() - c.woff, MSG_NOSIGNAL);
                    if (w > 0) {
                        c.woff += static_cast<size_t>(w);
                    } else if (w < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
                        break;
                    } else {
                        assert(false && "send failed");
                    }
                }
                if (c.woff == c.wbuf.size()) {
                    c.wbuf.clear();
                    c.woff = 0;
                    epoll_event mod{};
                    mod.events = EPOLLIN | EPOLLRDHUP;
                    mod.data.fd = fd;
                    epoll_ctl(ep, EPOLL_CTL_MOD, fd, &mod);
                }
            }

            if (events[e].events & EPOLLIN) {
                for (;;) {
                    ssize_t r = recv(fd, tmp, sizeof(tmp), 0);
                    if (r > 0) {
                        c.rbuf.append(tmp, static_cast<size_t>(r));
                    } else if (r < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
                        break;
                    } else {
                        break;
                    }
                }

                if (c.is_sse) {
                    if (!c.req_sent) {
                        size_t pos = c.rbuf.find("\r\n\r\n");
                        if (pos != std::string::npos) {
                            c.req_sent = true;
                            ++sse_headers_ready;
                            c.rbuf.erase(0, pos + 4);
                        }
                    }
                    if (c.req_sent) {
                        size_t pos;
                        while ((pos = c.rbuf.find("data: tick")) != std::string::npos) {
                            ++c.sse_events_received;
                            c.rbuf.erase(0, pos + 10);
                        }
                    }
                } else {
                    // Keep-alive response parsing (Content-Length: 2, body "ok")
                    for (;;) {
                        size_t pos = c.rbuf.find("\r\n\r\nok");
                        if (pos == std::string::npos)
                            break;
                        c.rbuf.erase(0, pos + 6);
                        uint64_t t1 = now_ns();
                        if (c.completed >= 1 && t1 >= c.req_start_ns)
                            latencies.push_back(t1 - c.req_start_ns);
                        ++c.completed;
                        ++total_ka_done;
                        if (c.completed < reqs_per_ka_client) {
                            c.req_start_ns = now_ns();
                            c.wbuf = ka_req;
                            c.woff = 0;
                            ssize_t w = send(fd, c.wbuf.data(), c.wbuf.size(), MSG_NOSIGNAL);
                            if (w > 0)
                                c.woff += static_cast<size_t>(w);
                            if (c.woff == c.wbuf.size()) {
                                c.wbuf.clear();
                                c.woff = 0;
                            } else {
                                epoll_event mod{};
                                mod.events = EPOLLIN | EPOLLOUT | EPOLLRDHUP;
                                mod.data.fd = fd;
                                epoll_ctl(ep, EPOLL_CTL_MOD, fd, &mod);
                            }
                        }
                    }
                }
            }
        }

        // Start keep-alive wave once all 1,000 SSE watchers + 1,000 keep-alive clients are live!
        if (!ka_started && sse_headers_ready == k_sse_clients && ka_connected == k_ka_clients) {
            ka_started = true;
            bench_start_ns = now_ns();
            for (int i = k_sse_clients; i < total; ++i) {
                auto &c = conns[i];
                c.req_start_ns = now_ns();
                c.wbuf = ka_req;
                c.woff = 0;
                epoll_event mod{};
                mod.events = EPOLLIN | EPOLLOUT | EPOLLRDHUP;
                mod.data.fd = c.fd;
                epoll_ctl(ep, EPOLL_CTL_MOD, c.fd, &mod);
            }
        }
    }

    const uint64_t elapsed_ns = now_ns() - bench_start_ns;

    // Wait briefly so all 1,000 SSE clients drain at least 1 broadcast event.
    auto sse_wait_start = Clock::now();
    for (;;) {
        int got_any = 0;
        for (int i = 0; i < k_sse_clients; ++i) {
            if (conns[i].sse_events_received > 0)
                ++got_any;
        }
        if (got_any == k_sse_clients)
            break;
        if (std::chrono::duration_cast<std::chrono::seconds>(Clock::now() - sse_wait_start)
                .count() >= 5)
            break;
        int n = epoll_wait(ep, events.data(), static_cast<int>(events.size()), 50);
        for (int e = 0; e < n; ++e) {
            auto it = fd_to_idx.find(events[e].data.fd);
            if (it == fd_to_idx.end())
                continue;
            ClientConn &c = conns[it->second];
            if (!c.is_sse)
                continue;
            for (;;) {
                ssize_t r = recv(c.fd, tmp, sizeof(tmp), 0);
                if (r > 0)
                    c.rbuf.append(tmp, static_cast<size_t>(r));
                else
                    break;
            }
            size_t pos;
            while ((pos = c.rbuf.find("data: tick")) != std::string::npos) {
                ++c.sse_events_received;
                c.rbuf.erase(0, pos + 10);
            }
        }
    }

    uint32_t sse_ok = 0;
    uint32_t sse_events_sum = 0;
    for (int i = 0; i < k_sse_clients; ++i) {
        if (conns[i].sse_events_received > 0)
            ++sse_ok;
        sse_events_sum += static_cast<uint32_t>(conns[i].sse_events_received);
    }

    // Tell server we're done via pipe BEFORE closing connections so server can sample peak RSS!
    ChildReport rep{};
    rep.total_ka_requests = total_ka_done;
    rep.elapsed_ns = elapsed_ns;
    rep.sse_watchers_ok = sse_ok;
    rep.sse_total_events = sse_events_sum;
    rep.p50_us = percentile_us(latencies, 50.0);
    rep.p95_us = percentile_us(latencies, 95.0);
    rep.p99_us = percentile_us(latencies, 99.0);
    rep.p999_us = percentile_us(latencies, 99.9);
    const ssize_t wr = write(report_fd, &rep, sizeof(rep));
    assert(wr == static_cast<ssize_t>(sizeof(rep)));

    // Keep sockets open briefly until parent reads report and kills/signals, or wait 150ms.
    std::this_thread::sleep_for(std::chrono::milliseconds(150));
    for (auto &c : conns)
        close(c.fd);
    close(ep);
    close(report_fd);
    _exit(0);
}

void bench_1000_ka_and_1000_sse() {
    constexpr int k_ka_clients = 1000;
    constexpr int k_sse_clients = 1000;
    constexpr int k_reqs_per_ka =
        50; // 50,000 keep-alive requests while 1,000 SSE watchers stay live

    nk_http_server_options opts{};
    opts.struct_size = sizeof(opts);
    opts.bind_host = "127.0.0.1";
    opts.port = 0;
    opts.backlog = 2048;
    opts.max_connections = 4096;
    opts.sse_keepalive_ms = 0;

    nk_http_server server = NK_INVALID_HANDLE;
    assert(nk_http_server_create(&opts, &server) == NK_OK);
    nk_http_server_info info{};
    info.struct_size = sizeof(info);
    assert(nk_http_server_info_get(server, &info) == NK_OK);

    const uint64_t rss_before_kb = read_rss_kb();

    int pipefd[2];
    assert(pipe(pipefd) == 0);
    fcntl(pipefd[0], F_SETFL, O_NONBLOCK);

    pid_t pid = fork();
    assert(pid >= 0);
    if (pid == 0) {
        close(pipefd[0]);
        run_forked_client_driver(info.bound_port, pipefd[1], k_ka_clients, k_sse_clients,
                                 k_reqs_per_ka);
    }
    close(pipefd[1]);

    std::vector<nk_http_server_request> sse_watchers;
    sse_watchers.reserve(k_sse_clients);
    bool broadcasted = false;
    ChildReport rep{};
    bool got_report = false;
    uint64_t peak_rss_kb = rss_before_kb;
    uint32_t peak_conns = 0;

    nk_event ev{};
    ev.struct_size = sizeof(ev);

    while (!got_report) {
        (void)nk_wait_events_timeout(0.002);
        for (;;) {
            assert(nk_poll_event(&ev) == NK_OK);
            if (ev.kind == NK_EVENT_NONE) {
                nk_event_release(&ev);
                break;
            }
            if (ev.kind == NK_EVENT_HTTP_SERVER_REQUEST) {
                nk_http_server_request_info req{};
                req.struct_size = sizeof(req);
                assert(nk_http_server_event_request(&ev, &req) == NK_OK);
                std::string_view path(req.path, req.path_size);
                if (path == "/events") {
                    nk_http_server_stream_options sopts{};
                    sopts.struct_size = sizeof(sopts);
                    sopts.status_code = 200;
                    sopts.flags = NK_HTTP_SERVER_STREAM_SSE;
                    sopts.content_length = NK_HTTP_CONTENT_LENGTH_UNKNOWN;
                    assert(nk_http_server_stream_begin(req.request, &sopts) == NK_OK);
                    sse_watchers.push_back(req.request);
                } else {
                    nk_http_server_response resp{};
                    resp.struct_size = sizeof(resp);
                    resp.status_code = 200;
                    resp.body = "ok";
                    resp.body_size = 2;
                    assert(nk_http_server_respond(req.request, &resp) == NK_OK);
                }
            }
            nk_event_release(&ev);
        }

        if (!broadcasted && static_cast<int>(sse_watchers.size()) == k_sse_clients) {
            broadcasted = true;
            for (nk_http_server_request w : sse_watchers) {
                (void)nk_http_server_sse_send(w, "tick", "1", "tick");
            }
        }

        ssize_t r = read(pipefd[0], &rep, sizeof(rep));
        if (r == static_cast<ssize_t>(sizeof(rep))) {
            got_report = true;
            // Sample server RSS while all 2,000 connections are still open!
            assert(nk_http_server_info_get(server, &info) == NK_OK);
            peak_conns = info.active_connections;
            peak_rss_kb = read_rss_kb();
        }
    }

    close(pipefd[0]);
    int wstatus = 0;
    waitpid(pid, &wstatus, 0);
    assert(WIFEXITED(wstatus) && WEXITSTATUS(wstatus) == 0);
    assert(rep.sse_watchers_ok == static_cast<uint32_t>(k_sse_clients));
    assert(rep.total_ka_requests == static_cast<uint64_t>(k_ka_clients) * k_reqs_per_ka);

    const double secs = static_cast<double>(rep.elapsed_ns) / 1e9;
    const double rps = static_cast<double>(rep.total_ka_requests) / secs;
    const double rss_delta_kb =
        (peak_rss_kb > rss_before_kb) ? static_cast<double>(peak_rss_kb - rss_before_kb) : 0.0;
    const double kb_per_conn =
        peak_conns > 0 ? (rss_delta_kb / static_cast<double>(peak_conns)) : 0.0;

    std::printf("BENCH_CONCURRENCY ka_clients=%d sse_watchers=%u/%d reqs=%llu rps=%.1f "
                "p50_us=%.1f p95_us=%.1f p99_us=%.1f p999_us=%.1f "
                "active_conns=%u rss_before_kb=%llu rss_peak_kb=%llu mem_per_conn_kb=%.2f\n",
                k_ka_clients, rep.sse_watchers_ok, k_sse_clients,
                static_cast<unsigned long long>(rep.total_ka_requests), rps, rep.p50_us, rep.p95_us,
                rep.p99_us, rep.p999_us, peak_conns, static_cast<unsigned long long>(rss_before_kb),
                static_cast<unsigned long long>(peak_rss_kb), kb_per_conn);

    assert(nk_http_server_destroy(server) == NK_OK);
}

// ---------------------------------------------------------------------------
// 3. Streamed 64 MiB upload hashing with bounded backpressure
// ---------------------------------------------------------------------------
void bench_streamed_upload_hashing() {
    nk_http_server_options opts{};
    opts.struct_size = sizeof(opts);
    opts.bind_host = "127.0.0.1";
    opts.port = 0;
    opts.max_body_bytes = UINT64_MAX;
    opts.body_buffer_bytes = 64u * 1024u;

    nk_http_server server = NK_INVALID_HANDLE;
    assert(nk_http_server_create(&opts, &server) == NK_OK);
    nk_http_server_info info{};
    info.struct_size = sizeof(info);
    assert(nk_http_server_info_get(server, &info) == NK_OK);

    constexpr size_t k_total = 64u * 1024u * 1024u;
    std::vector<uint8_t> slab(256u * 1024u);
    for (size_t i = 0; i < slab.size(); ++i)
        slab[i] = static_cast<uint8_t>((i * 73u + 11u) & 0xffu);
    uint64_t expected_hash = k_fnv_offset;
    for (size_t sent = 0; sent < k_total; sent += slab.size())
        expected_hash = fnv1a_step(expected_hash, slab.data(), slab.size());

    std::atomic<bool> done{false};
    uint64_t upload_ns = 0;

    std::thread client([port = info.bound_port, &slab, expected_hash, &done, &upload_ns] {
        int fd = connect_blocking(port);
        uint64_t t0 = now_ns();
        std::string hdr =
            "POST /hash HTTP/1.1\r\nHost: localhost\r\nContent-Length: " + std::to_string(k_total) +
            "\r\nConnection: close\r\n\r\n";
        assert(send_all_blocking(fd, hdr.data(), hdr.size()));
        for (size_t sent = 0; sent < k_total; sent += slab.size())
            assert(send_all_blocking(fd, slab.data(), slab.size()));
        std::string resp;
        char tmp[1024];
        for (;;) {
            ssize_t n = recv(fd, tmp, sizeof(tmp), 0);
            if (n <= 0)
                break;
            resp.append(tmp, static_cast<size_t>(n));
        }
        upload_ns = now_ns() - t0;
        assert(resp.find("HTTP/1.1 200 OK") == 0);
        assert(resp.find(std::to_string(expected_hash)) != std::string::npos);
        close(fd);
        done.store(true, std::memory_order_release);
    });

    nk_http_server_request active_req = NK_INVALID_HANDLE;
    uint64_t hash = k_fnv_offset;
    uint64_t peak_buf = 0;
    uint8_t read_buf[32768];

    auto drain = [&] {
        if (active_req == NK_INVALID_HANDLE)
            return;
        nk_http_server_body_info bi{};
        bi.struct_size = sizeof(bi);
        if (nk_http_server_body_info_get(active_req, &bi) == NK_OK)
            peak_buf = std::max(peak_buf, bi.buffered_bytes);
        for (;;) {
            uint64_t n = 0;
            nk_result r = nk_http_server_body_read(active_req, read_buf, sizeof(read_buf), &n);
            if (r == NK_HTTP_ERROR_WOULD_BLOCK)
                break;
            assert(r == NK_OK);
            if (n == 0) {
                std::string body = std::to_string(hash);
                nk_http_server_response resp{};
                resp.struct_size = sizeof(resp);
                resp.status_code = 200;
                resp.body = body.data();
                resp.body_size = body.size();
                assert(nk_http_server_respond(active_req, &resp) == NK_OK);
                active_req = NK_INVALID_HANDLE;
                break;
            }
            hash = fnv1a_step(hash, read_buf, static_cast<size_t>(n));
        }
    };

    nk_event ev{};
    ev.struct_size = sizeof(ev);
    while (!done.load(std::memory_order_acquire)) {
        (void)nk_wait_events_timeout(0.005);
        for (;;) {
            assert(nk_poll_event(&ev) == NK_OK);
            if (ev.kind == NK_EVENT_NONE) {
                nk_event_release(&ev);
                break;
            }
            if (ev.kind == NK_EVENT_HTTP_SERVER_REQUEST) {
                nk_http_server_request_info req{};
                req.struct_size = sizeof(req);
                assert(nk_http_server_event_request(&ev, &req) == NK_OK);
                active_req = req.request;
                drain();
            } else if (ev.kind == NK_EVENT_HTTP_SERVER_BODY_DATA) {
                drain();
            }
            nk_event_release(&ev);
        }
    }

    client.join();
    assert(peak_buf <= 128u * 1024u);
    const double mib_s = (64.0) / (static_cast<double>(upload_ns) / 1e9);
    std::printf("BENCH_UPLOAD size_mib=64 throughput_mib_s=%.1f peak_buffered_kb=%.1f\n", mib_s,
                static_cast<double>(peak_buf) / 1024.0);
    assert(nk_http_server_destroy(server) == NK_OK);
}

// ---------------------------------------------------------------------------
// 4. Large 64 MiB file Range responses via uv_fs_sendfile
// ---------------------------------------------------------------------------
void bench_large_file_sendfile() {
    const std::string file_path =
        "/tmp/nk_http_server_bench_64m_" + std::to_string(getpid()) + ".bin";
    constexpr size_t k_file_size = 64u * 1024u * 1024u;
    std::vector<uint8_t> pattern(1024u * 1024u);
    for (size_t i = 0; i < pattern.size(); ++i)
        pattern[i] = static_cast<uint8_t>((i * 37u + 5u) & 0xffu);
    uint64_t range_expected_hash = k_fnv_offset;
    {
        std::ofstream ofs(file_path, std::ios::binary);
        for (size_t m = 0; m < 64; ++m)
            ofs.write(reinterpret_cast<const char *>(pattern.data()),
                      static_cast<std::streamsize>(pattern.size()));
    }
    // Range: bytes=16777216-50331647 (32 MiB middle slice)
    for (size_t m = 0; m < 32; ++m)
        range_expected_hash = fnv1a_step(range_expected_hash, pattern.data(), pattern.size());

    nk_http_server_options opts{};
    opts.struct_size = sizeof(opts);
    opts.bind_host = "127.0.0.1";
    opts.port = 0;
    nk_http_server server = NK_INVALID_HANDLE;
    assert(nk_http_server_create(&opts, &server) == NK_OK);
    nk_http_server_info info{};
    info.struct_size = sizeof(info);
    assert(nk_http_server_info_get(server, &info) == NK_OK);

    const uint64_t rss_before = read_rss_kb();
    std::atomic<bool> done{false};
    uint64_t range_ns = 0;
    uint64_t full_ns = 0;

    std::thread client([port = info.bound_port, range_expected_hash, &done, &range_ns, &full_ns] {
        int fd = connect_blocking(port);
        char tmp[65536];

        // 1) 32 MiB Range request (206)
        uint64_t t0 = now_ns();
        std::string r1 =
            "GET /asset.bin HTTP/1.1\r\nHost: localhost\r\nRange: bytes=16777216-50331647\r\n\r\n";
        assert(send_all_blocking(fd, r1.data(), r1.size()));
        std::string hdrs;
        uint64_t h = k_fnv_offset;
        size_t got = 0;
        const size_t want_range = 32u * 1024u * 1024u;
        bool in_body = false;
        while (got < want_range) {
            ssize_t n = recv(fd, tmp, sizeof(tmp), 0);
            assert(n > 0);
            if (!in_body) {
                hdrs.append(tmp, static_cast<size_t>(n));
                size_t p = hdrs.find("\r\n\r\n");
                if (p != std::string::npos) {
                    assert(hdrs.find("HTTP/1.1 206 Partial Content") == 0);
                    in_body = true;
                    size_t extra = hdrs.size() - (p + 4);
                    if (extra > 0) {
                        h = fnv1a_step(h, reinterpret_cast<const uint8_t *>(hdrs.data() + p + 4),
                                       extra);
                        got += extra;
                    }
                }
            } else {
                h = fnv1a_step(h, reinterpret_cast<const uint8_t *>(tmp), static_cast<size_t>(n));
                got += static_cast<size_t>(n);
            }
        }
        range_ns = now_ns() - t0;
        assert(h == range_expected_hash);

        // 2) Full 64 MiB download
        t0 = now_ns();
        std::string r2 = "GET /asset.bin HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n";
        assert(send_all_blocking(fd, r2.data(), r2.size()));
        hdrs.clear();
        got = 0;
        in_body = false;
        while (got < k_file_size) {
            ssize_t n = recv(fd, tmp, sizeof(tmp), 0);
            assert(n > 0);
            if (!in_body) {
                hdrs.append(tmp, static_cast<size_t>(n));
                size_t p = hdrs.find("\r\n\r\n");
                if (p != std::string::npos) {
                    assert(hdrs.find("HTTP/1.1 200 OK") == 0);
                    in_body = true;
                    got += hdrs.size() - (p + 4);
                }
            } else {
                got += static_cast<size_t>(n);
            }
        }
        full_ns = now_ns() - t0;
        close(fd);
        done.store(true, std::memory_order_release);
    });

    nk_event ev{};
    ev.struct_size = sizeof(ev);
    while (!done.load(std::memory_order_acquire)) {
        (void)nk_wait_events_timeout(0.005);
        for (;;) {
            assert(nk_poll_event(&ev) == NK_OK);
            if (ev.kind == NK_EVENT_NONE) {
                nk_event_release(&ev);
                break;
            }
            if (ev.kind == NK_EVENT_HTTP_SERVER_REQUEST) {
                nk_http_server_request_info req{};
                req.struct_size = sizeof(req);
                assert(nk_http_server_event_request(&ev, &req) == NK_OK);
                nk_http_server_file_options fopts{};
                fopts.struct_size = sizeof(fopts);
                fopts.flags = NK_HTTP_SERVER_FILE_HONOR_RANGE;
                fopts.file_path = file_path.c_str();
                fopts.content_type = "application/octet-stream";
                fopts.length = NK_HTTP_CONTENT_LENGTH_UNKNOWN;
                assert(nk_http_server_respond_file(req.request, &fopts) == NK_OK);
            }
            nk_event_release(&ev);
        }
    }

    client.join();
    const uint64_t rss_after = read_rss_kb();
    std::remove(file_path.c_str());

    const double range_mib_s = 32.0 / (static_cast<double>(range_ns) / 1e9);
    const double full_mib_s = 64.0 / (static_cast<double>(full_ns) / 1e9);
    const int64_t rss_delta_kb = static_cast<int64_t>(rss_after) - static_cast<int64_t>(rss_before);
    std::printf(
        "BENCH_SENDFILE file_mib=64 range_32m_mib_s=%.1f full_64m_mib_s=%.1f rss_delta_kb=%lld\n",
        range_mib_s, full_mib_s, static_cast<long long>(rss_delta_kb));
    assert(nk_http_server_destroy(server) == NK_OK);
}

// ---------------------------------------------------------------------------
// 5. The rate must not depend on how many requests a server has answered
// ---------------------------------------------------------------------------
void bench_aging() {
    // NK_HTTP_AGING_REQUESTS=5000000 for a real check; the default only exercises the path.
    const char *wanted = std::getenv("NK_HTTP_AGING_REQUESTS");
    constexpr uint64_t k_batch = 100;
    constexpr uint64_t k_windows = 10;
    const uint64_t batches = std::max<uint64_t>(
        1, (wanted ? std::strtoull(wanted, nullptr, 10) : 100000u) / (k_batch * k_windows));
    nk_http_server_options opts{};
    opts.struct_size = sizeof(opts);
    nk_http_server server = NK_INVALID_HANDLE;
    assert(nk_http_server_create(&opts, &server) == NK_OK);
    nk_http_server_info info{};
    info.struct_size = sizeof(info);
    assert(nk_http_server_info_get(server, &info) == NK_OK);

    double rates[k_windows] = {};
    std::atomic<bool> done{false};
    std::thread client([port = info.bound_port, batches, &rates, &done] {
        const int fd = connect_blocking(port);
        std::string requests;
        std::string expected;
        for (uint64_t i = 0; i < k_batch; ++i) {
            requests += "GET /a HTTP/1.1\r\nHost: x\r\n\r\n";
            expected += "HTTP/1.1 200 OK\r\nContent-Length: 2\r\nConnection: keep-alive\r\n\r\nok";
        }
        std::string got(expected.size(), '\0');
        for (double &rate : rates) {
            const uint64_t t0 = now_ns();
            for (uint64_t b = 0; b < batches; ++b) {
                assert(send_all_blocking(fd, requests.data(), requests.size()));
                assert(recv(fd, got.data(), got.size(), MSG_WAITALL) ==
                       static_cast<ssize_t>(got.size()));
                assert(got == expected);
            }
            rate =
                static_cast<double>(batches * k_batch) * 1e9 / static_cast<double>(now_ns() - t0);
        }
        close(fd);
        done.store(true, std::memory_order_release);
    });

    uint32_t highest_slot = 0;
    nk_event ev{};
    ev.struct_size = sizeof(ev);
    while (!done.load(std::memory_order_acquire)) {
        (void)nk_wait_events_timeout(0.005);
        for (;;) {
            assert(nk_poll_event(&ev) == NK_OK);
            if (ev.kind == NK_EVENT_NONE)
                break;
            if (ev.kind == NK_EVENT_HTTP_SERVER_REQUEST) {
                nk_http_server_request_info req{};
                req.struct_size = sizeof(req);
                assert(nk_http_server_event_request(&ev, &req) == NK_OK);
                highest_slot = std::max(highest_slot, req.request & 0xfffffu);
                nk_http_server_response resp{};
                resp.struct_size = sizeof(resp);
                resp.status_code = 200;
                resp.body = "ok";
                resp.body_size = 2;
                assert(nk_http_server_respond(req.request, &resp) == NK_OK);
            }
            nk_event_release(&ev);
        }
    }
    client.join();
    std::printf("BENCH_AGING requests=%llu highest_handle_slot=%u first_tenth_rps=%.0f "
                "last_tenth_rps=%.0f\n",
                static_cast<unsigned long long>(batches * k_batch * k_windows), highest_slot,
                rates[0], rates[k_windows - 1]);
    // One slot for each 4,095 requests, beside those of the 2,000 connections before.
    assert(highest_slot <= batches * k_batch * k_windows / 4095u + 4096u);
    assert(nk_http_server_destroy(server) == NK_OK);
}

// ---------------------------------------------------------------------------
// 6. 1,000 WebSockets on one I/O thread: echo, then broadcast
// ---------------------------------------------------------------------------
constexpr int k_ws_clients = 1000;
constexpr int k_ws_echoes = 100;    // For each client, one at a time.
constexpr int k_ws_broadcasts = 50; // To every client, all queued at once.
constexpr size_t k_ws_payload = 64;

struct WsReport {
    uint64_t echo_ns;
    double echo_p50_us;
    double echo_p99_us;
    double echo_p999_us;
    uint64_t broadcast_ns;
    double broadcast_p99_us;
};

/* A masked frame of k_ws_payload bytes that starts with the time. */
void send_ws_stamp(int fd) {
    uint8_t frame[6 + k_ws_payload] = {0x82, 0x80 | k_ws_payload, 1, 2, 3, 4};
    const uint64_t stamp = now_ns();
    std::memcpy(frame + 6, &stamp, sizeof(stamp));
    for (size_t i = 0; i < k_ws_payload; ++i)
        frame[6 + i] ^= frame[2 + i % 4];
    assert(send_all_blocking(fd, frame, sizeof(frame)));
}

void run_forked_ws_driver(uint16_t port, int report_fd, int go_fd) {
    constexpr size_t k_frame = 2 + k_ws_payload;
    const std::string request = "GET /ws HTTP/1.1\r\nHost: x\r\nUpgrade: websocket\r\n"
                                "Connection: Upgrade\r\nSec-WebSocket-Version: 13\r\n"
                                "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n\r\n";
    struct Client {
        int fd = -1;
        int received = 0;
        std::string input;
    };
    std::vector<Client> clients(k_ws_clients);
    const int ep = epoll_create1(0);
    assert(ep >= 0);
    for (int i = 0; i < k_ws_clients; ++i) {
        auto &client = clients[static_cast<size_t>(i)];
        client.fd = connect_blocking(port);
        assert(send_all_blocking(client.fd, request.data(), request.size()));
        epoll_event ev{};
        ev.events = EPOLLIN;
        ev.data.u32 = static_cast<uint32_t>(i);
        assert(epoll_ctl(ep, EPOLL_CTL_ADD, client.fd, &ev) == 0);
    }

    // Calls `on_data` for each client with new input, until it has returned true `count` times.
    const auto receive = [&](int count, auto &&on_data) {
        std::vector<epoll_event> events(512);
        char tmp[8192];
        while (count > 0) {
            const int n = epoll_wait(ep, events.data(), static_cast<int>(events.size()), 10000);
            assert(n > 0);
            for (int e = 0; e < n; ++e) {
                auto &client = clients[events[static_cast<size_t>(e)].data.u32];
                const ssize_t got = recv(client.fd, tmp, sizeof(tmp), 0);
                assert(got > 0);
                client.input.append(tmp, static_cast<size_t>(got));
                if (on_data(client))
                    --count;
            }
        }
    };
    std::vector<uint64_t> latencies;
    // Takes the whole frames of a client, and answers how many there were.
    const auto take_frames = [&](Client &client) {
        const size_t count = client.input.size() / k_frame;
        const uint64_t now = now_ns();
        for (size_t i = 0; i < count; ++i) {
            const char *frame = client.input.data() + i * k_frame;
            assert(static_cast<uint8_t>(frame[0]) == 0x82 && frame[1] == k_ws_payload);
            uint64_t stamp = 0;
            std::memcpy(&stamp, frame + 2, sizeof(stamp));
            latencies.push_back(now - stamp);
        }
        client.input.erase(0, count * k_frame);
        client.received += static_cast<int>(count);
        return static_cast<int>(count);
    };

    receive(k_ws_clients, [](Client &client) {
        if (client.input.find("\r\n\r\n") == std::string::npos)
            return false;
        assert(client.input.find("s3pPLMBiTxaQ9kYGzzhZRbK+xOo=") != std::string::npos);
        client.input.clear();
        return true;
    });
    char byte = 'u';
    assert(write(report_fd, &byte, 1) == 1 && read(go_fd, &byte, 1) == 1);

    WsReport report{};
    latencies.reserve(static_cast<size_t>(k_ws_clients) * k_ws_echoes);
    uint64_t start = now_ns();
    for (auto &client : clients)
        send_ws_stamp(client.fd);
    receive(k_ws_clients, [&](Client &client) {
        if (take_frames(client) == 0)
            return false;
        if (client.received == k_ws_echoes)
            return true;
        send_ws_stamp(client.fd);
        return false;
    });
    report.echo_ns = now_ns() - start;
    report.echo_p50_us = percentile_us(latencies, 50.0);
    report.echo_p99_us = percentile_us(latencies, 99.0);
    report.echo_p999_us = percentile_us(latencies, 99.9);

    latencies.clear();
    for (auto &client : clients)
        client.received = 0;
    start = now_ns();
    assert(write(report_fd, &byte, 1) == 1);
    receive(k_ws_clients, [&](Client &client) {
        return take_frames(client) > 0 && client.received == k_ws_broadcasts;
    });
    report.broadcast_ns = now_ns() - start;
    report.broadcast_p99_us = percentile_us(latencies, 99.0);
    assert(write(report_fd, &report, sizeof(report)) == static_cast<ssize_t>(sizeof(report)));
    // The parent reads its memory while the connections are open.
    assert(read(go_fd, &byte, 1) == 1);
    _exit(0);
}

void bench_1000_websockets() {
    nk_http_server_options opts{};
    opts.struct_size = sizeof(opts);
    opts.backlog = 2048;
    nk_http_server server = NK_INVALID_HANDLE;
    assert(nk_http_server_create(&opts, &server) == NK_OK);
    nk_http_server_info info{};
    info.struct_size = sizeof(info);
    assert(nk_http_server_info_get(server, &info) == NK_OK);

    int report_pipe[2];
    int go_pipe[2];
    assert(pipe(report_pipe) == 0 && pipe(go_pipe) == 0);
#if defined(__GLIBC__)
    // What the benchmarks before this one freed must not hide what these connections take.
    malloc_trim(0);
#endif
    const uint64_t rss_before = read_rss_kb();
    const pid_t pid = fork();
    assert(pid >= 0);
    if (pid == 0)
        run_forked_ws_driver(info.bound_port, report_pipe[1], go_pipe[0]);
    close(report_pipe[1]);
    close(go_pipe[0]);
    fcntl(report_pipe[0], F_SETFL, O_NONBLOCK);

    std::vector<nk_http_server_request> sockets;
    uint64_t rss_idle = 0;
    WsReport report{};
    bool done = false;
    int phase = 0;
    nk_event ev{};
    ev.struct_size = sizeof(ev);
    while (!done) {
        (void)nk_wait_events_timeout(0.002);
        for (;;) {
            assert(nk_poll_event(&ev) == NK_OK);
            if (ev.kind == NK_EVENT_NONE)
                break;
            if (ev.kind == NK_EVENT_HTTP_SERVER_REQUEST) {
                nk_http_server_request_info req{};
                req.struct_size = sizeof(req);
                assert(nk_http_server_event_request(&ev, &req) == NK_OK);
                nk_http_server_ws_options ws{};
                ws.struct_size = sizeof(ws);
                assert(nk_http_server_upgrade_websocket(req.request, &ws) == NK_OK);
                sockets.push_back(req.request);
            } else if (ev.kind == NK_EVENT_HTTP_SERVER_WS_MESSAGE) {
                nk_http_server_ws_message message{};
                message.struct_size = sizeof(message);
                assert(nk_http_server_ws_event_message(&ev, &message) == NK_OK);
                assert(nk_http_server_ws_send(message.request, message.opcode, message.data,
                                              message.data_size) == NK_OK);
            }
            nk_event_release(&ev);
        }
        char byte = 0;
        if (phase == 0 && read(report_pipe[0], &byte, 1) == 1) {
            phase = 1;
            rss_idle = read_rss_kb();
            assert(write(go_pipe[1], &byte, 1) == 1);
        } else if (phase == 1 && read(report_pipe[0], &byte, 1) == 1) {
            phase = 2;
            uint8_t payload[k_ws_payload] = {};
            for (int i = 0; i < k_ws_broadcasts; ++i) {
                const uint64_t stamp = now_ns();
                std::memcpy(payload, &stamp, sizeof(stamp));
                for (const nk_http_server_request socket : sockets)
                    assert(nk_http_server_ws_send(socket, NK_HTTP_SERVER_WS_BINARY, payload,
                                                  sizeof(payload)) == NK_OK);
            }
        } else if (phase == 2 && read(report_pipe[0], &report, sizeof(report)) ==
                                     static_cast<ssize_t>(sizeof(report))) {
            done = true;
        }
    }
    const uint64_t rss_active = read_rss_kb();
    assert(nk_http_server_info_get(server, &info) == NK_OK);
    assert(info.active_connections == static_cast<uint32_t>(k_ws_clients));
    assert(write(go_pipe[1], "q", 1) == 1);
    close(go_pipe[1]);
    close(report_pipe[0]);
    int status = 0;
    assert(waitpid(pid, &status, 0) == pid && WIFEXITED(status) && WEXITSTATUS(status) == 0);

    const auto per_second = [](int messages, uint64_t ns) {
        return static_cast<double>(messages) * 1e9 / static_cast<double>(ns);
    };
    const auto per_connection = [&](uint64_t rss) {
        return (static_cast<double>(rss) - static_cast<double>(rss_before)) / k_ws_clients;
    };
    std::printf("BENCH_WS_ECHO clients=%d messages=%d payload=%zu msg_s=%.0f p50_us=%.1f "
                "p99_us=%.1f p999_us=%.1f\n",
                k_ws_clients, k_ws_clients * k_ws_echoes, k_ws_payload,
                per_second(k_ws_clients * k_ws_echoes, report.echo_ns), report.echo_p50_us,
                report.echo_p99_us, report.echo_p999_us);
    std::printf("BENCH_WS_BROADCAST clients=%d messages=%d msg_s=%.0f p99_us=%.1f\n", k_ws_clients,
                k_ws_clients * k_ws_broadcasts,
                per_second(k_ws_clients * k_ws_broadcasts, report.broadcast_ns),
                report.broadcast_p99_us);
    std::printf("BENCH_WS_MEMORY idle_kb_per_conn=%.2f after_kb_per_conn=%.2f\n",
                per_connection(rss_idle), per_connection(rss_active));
    assert(nk_http_server_destroy(server) == NK_OK);
}

} // namespace

int main() {
    raise_nofile_limit(16384);
    nk_init_options init{};
    init.struct_size = sizeof(init);
    init.api_version = NK_API_VERSION;
    init.event_queue_capacity = 8192;
    assert(nk_init(&init) == NK_OK);
    assert((nk_get_capabilities() & NK_CAP_HTTP_SERVER) != 0);

    std::printf("=== ADR 0020 nk_http_server Phase 1 Spike Benchmark ===\n");
    bench_io_to_event_queue_hop();
    bench_1000_ka_and_1000_sse();
    bench_streamed_upload_hashing();
    bench_large_file_sendfile();
    bench_aging();
    bench_1000_websockets();

    nk_shutdown();
    std::printf("=== Spike Benchmark Complete ===\n");
    return 0;
}
