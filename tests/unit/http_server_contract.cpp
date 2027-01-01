#include "nativekit.h"
#include "nativekit_http_server.h"
#include "nativekit_time.h"
#include "nativekit_window.h"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#include <unistd.h>
#if defined(__linux__)
#include <dirent.h>
#endif

#include <algorithm>
#include <atomic>
#include <cassert>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <fstream>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

namespace {

uint64_t fnv1a_step(uint64_t h, const uint8_t *data, size_t len) noexcept {
    for (size_t i = 0; i < len; ++i) {
        h ^= data[i];
        h *= 1099511628211ull;
    }
    return h;
}

constexpr uint64_t k_fnv_offset = 14695981039346656037ull;

int connect_tcp(uint16_t port) {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    assert(fd >= 0);
    int one = 1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
    timeval tv{};
    tv.tv_sec = 5;
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    assert(inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr) == 1);
    assert(connect(fd, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) == 0);
    return fd;
}

bool send_all(int fd, const void *data, size_t len) {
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

std::string recv_until(int fd, std::string_view marker) {
    std::string buf;
    char tmp[4096];
    while (buf.find(marker) == std::string::npos) {
        ssize_t n = recv(fd, tmp, sizeof(tmp), 0);
        if (n <= 0)
            break;
        buf.append(tmp, static_cast<size_t>(n));
    }
    return buf;
}

std::string recv_http_response(int fd, std::string &carry, bool is_head = false) {
    char tmp[8192];
    size_t hdr_end = carry.find("\r\n\r\n");
    while (hdr_end == std::string::npos) {
        ssize_t n = recv(fd, tmp, sizeof(tmp), 0);
        if (n <= 0)
            break;
        carry.append(tmp, static_cast<size_t>(n));
        hdr_end = carry.find("\r\n\r\n");
    }
    assert(hdr_end != std::string::npos);
    std::string headers = carry.substr(0, hdr_end + 4);
    carry.erase(0, hdr_end + 4);
    if (is_head)
        return headers;

    // Find Content-Length
    size_t cl = 0;
    size_t pos = headers.find("Content-Length:");
    if (pos == std::string::npos)
        pos = headers.find("content-length:");
    if (pos != std::string::npos) {
        pos += 15;
        while (pos < headers.size() && headers[pos] == ' ')
            ++pos;
        cl = std::strtoull(headers.c_str() + pos, nullptr, 10);
    }

    while (carry.size() < cl) {
        ssize_t n = recv(fd, tmp, sizeof(tmp), 0);
        assert(n > 0);
        carry.append(tmp, static_cast<size_t>(n));
    }
    std::string resp = headers + carry.substr(0, cl);
    carry.erase(0, cl);
    return resp;
}

// Helper to run an app event pump loop on the main (nk_init) thread while a client thread runs.
template <typename Handler, typename TickFn>
void pump_until_tick(std::atomic<bool> &done, Handler &&handler, TickFn &&tick) {
    nk_event ev{};
    ev.struct_size = sizeof(ev);
    while (!done.load(std::memory_order_acquire)) {
        (void)nk_wait_events_timeout(0.01);
        tick();
        for (;;) {
            assert(nk_poll_event(&ev) == NK_OK);
            if (ev.kind == NK_EVENT_NONE) {
                nk_event_release(&ev);
                break;
            }
            handler(ev);
            nk_event_release(&ev);
        }
    }
    // Drain any remaining events after client finishes.
    for (int i = 0; i < 4; ++i) {
        for (;;) {
            assert(nk_poll_event(&ev) == NK_OK);
            if (ev.kind == NK_EVENT_NONE) {
                nk_event_release(&ev);
                break;
            }
            handler(ev);
            nk_event_release(&ev);
        }
    }
}

template <typename Handler> void pump_until(std::atomic<bool> &done, Handler &&handler) {
    pump_until_tick(done, std::forward<Handler>(handler), [] {});
}

void test_basic_keepalive_and_pipelining() {
    nk_http_server_options opts{};
    opts.struct_size = sizeof(opts);
    opts.bind_host = "127.0.0.1";
    opts.port = 0;
    nk_http_server server = NK_INVALID_HANDLE;
    assert(nk_http_server_create(&opts, &server) == NK_OK);

    nk_http_server_info info{};
    info.struct_size = sizeof(info);
    assert(nk_http_server_info_get(server, &info) == NK_OK);
    assert(info.bound_port != 0);

    // Binding the same port twice must fail with NK_HTTP_SERVER_ERROR_ADDRESS_IN_USE.
    opts.port = info.bound_port;
    nk_http_server dup = NK_INVALID_HANDLE;
    assert(nk_http_server_create(&opts, &dup) == NK_HTTP_SERVER_ERROR_ADDRESS_IN_USE);
    assert(dup == NK_INVALID_HANDLE);

    std::atomic<bool> done{false};
    std::thread client([port = info.bound_port, &done] {
        int fd = connect_tcp(port);
        std::string carry;

        // 1) Basic GET with query and custom header.
        const std::string req1 =
            "GET /hello/world?foo=bar&x=1 HTTP/1.1\r\nHost: localhost\r\nX-Custom: Ping42\r\n\r\n";
        assert(send_all(fd, req1.data(), req1.size()));
        std::string r1 = recv_http_response(fd, carry);
        assert(r1.find("HTTP/1.1 200 OK") == 0);
        assert(r1.find("path=/hello/world;query=foo=bar&x=1;hdr=Ping42") != std::string::npos);

        // 2) Keep-alive HEAD on same socket.
        const std::string req2 = "HEAD /hello/world HTTP/1.1\r\nHost: localhost\r\n\r\n";
        assert(send_all(fd, req2.data(), req2.size()));
        std::string r2 = recv_http_response(fd, carry, true);
        assert(r2.find("HTTP/1.1 200 OK") == 0);
        assert(r2.find("Content-Length: 33\r\n") != std::string::npos);

        // 3) HTTP/1.1 pipelining: 3 requests in a single TCP send.
        const std::string pipe =
            "GET /pipe/1 HTTP/1.1\r\nHost: localhost\r\n\r\n"
            "GET /pipe/2 HTTP/1.1\r\nHost: localhost\r\n\r\n"
            "GET /pipe/3 HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n";
        assert(send_all(fd, pipe.data(), pipe.size()));
        std::string p1 = recv_http_response(fd, carry);
        std::string p2 = recv_http_response(fd, carry);
        std::string p3 = recv_http_response(fd, carry);
        assert(p1.find("path=/pipe/1;") != std::string::npos);
        assert(p2.find("path=/pipe/2;") != std::string::npos);
        assert(p3.find("path=/pipe/3;") != std::string::npos);
        assert(p3.find("Connection: close\r\n") != std::string::npos);

        close(fd);
        done.store(true, std::memory_order_release);
    });

    uint32_t handled = 0;
    pump_until(done, [&](const nk_event &ev) {
        if (ev.kind != NK_EVENT_HTTP_SERVER_REQUEST)
            return;
        nk_http_server_request_info req{};
        req.struct_size = sizeof(req);
        assert(nk_http_server_event_request(&ev, &req) == NK_OK);
        assert(req.remote_address_size > 0);
        assert(req.remote_port != 0);

        // A copy of the payload says what the decoded view does, which bindings read it by.
        const std::vector<uint8_t> copy(static_cast<const uint8_t *>(ev.data),
                                        static_cast<const uint8_t *>(ev.data) + ev.data_size);
        nk_http_server_request_head head{};
        assert(copy.size() >= sizeof(head));
        std::memcpy(&head, copy.data(), sizeof(head));
        const char *base = reinterpret_cast<const char *>(copy.data());
        assert(head.magic == NK_HTTP_SERVER_REQUEST_HEAD_MAGIC);
        assert(head.version == NK_HTTP_SERVER_REQUEST_HEAD_VERSION);
        assert(head.request == req.request && head.method == req.method && head.flags == req.flags);
        assert(head.header_count == req.header_count && head.content_length == req.content_length);
        assert(std::string_view(base + head.target_offset, head.target_size) ==
               std::string_view(req.target, req.target_size));
        assert(head.path_size == req.path_size);
        assert(std::string_view(base + head.remote_address_offset, head.remote_address_size) ==
               std::string_view(req.remote_address, req.remote_address_size));
        assert(head.remote_port == req.remote_port);
        assert(head.headers_size == req.headers_size &&
               head.headers_offset + head.headers_size <= copy.size() &&
               std::memcmp(base + head.headers_offset, req.headers, head.headers_size) == 0);

        nk_http_header custom{};
        std::string hdr_val = "none";
        if (nk_http_server_request_find_header(&req, "x-custom", &custom) == NK_OK)
            hdr_val.assign(custom.value, custom.value_size);

        std::string body = "path=" + std::string(req.path, req.path_size) +
                           ";query=" + std::string(req.query, req.query_size) + ";hdr=" + hdr_val;

        nk_http_header resp_hdr{};
        resp_hdr.name = "Content-Type";
        resp_hdr.name_size = 12;
        resp_hdr.value = "text/plain";
        resp_hdr.value_size = 10;

        nk_http_server_response resp{};
        resp.struct_size = sizeof(resp);
        resp.status_code = 200;
        resp.headers = &resp_hdr;
        resp.header_count = 1;
        resp.body = body.data();
        resp.body_size = body.size();
        assert(nk_http_server_respond(req.request, &resp) == NK_OK);
        ++handled;
    });

    client.join();
    assert(handled == 5);
    assert(nk_http_server_info_get(server, &info) == NK_OK);
    assert(info.total_requests == 5);
    assert(nk_http_server_destroy(server) == NK_OK);
    std::printf("  [PASS] basic keep-alive, HEAD, pipelining, bind conflict\n");
}

void test_streamed_upload_backpressure() {
    nk_http_server_options opts{};
    opts.struct_size = sizeof(opts);
    opts.bind_host = "127.0.0.1";
    opts.port = 0;
    opts.max_body_bytes = UINT64_MAX;
    opts.body_buffer_bytes = 8192; // Tight pull-stream cap to exercise uv_read_stop/uv_read_start!

    nk_http_server server = NK_INVALID_HANDLE;
    assert(nk_http_server_create(&opts, &server) == NK_OK);
    nk_http_server_info info{};
    info.struct_size = sizeof(info);
    assert(nk_http_server_info_get(server, &info) == NK_OK);

    constexpr size_t k_upload_bytes = 2u * 1024u * 1024u;
    std::vector<uint8_t> payload(k_upload_bytes);
    for (size_t i = 0; i < k_upload_bytes; ++i)
        payload[i] = static_cast<uint8_t>((i * 131u + 17u) & 0xffu);
    const uint64_t expected_hash = fnv1a_step(k_fnv_offset, payload.data(), payload.size());

    std::atomic<bool> done{false};
    std::thread client([port = info.bound_port, &payload, expected_hash, &done] {
        int fd = connect_tcp(port);
        std::string carry;

        // 1) Content-Length upload (2 MiB)
        std::string hdr = "POST /upload HTTP/1.1\r\nHost: localhost\r\nContent-Length: " +
                          std::to_string(payload.size()) + "\r\n\r\n";
        assert(send_all(fd, hdr.data(), hdr.size()));
        assert(send_all(fd, payload.data(), payload.size()));
        std::string resp1 = recv_http_response(fd, carry);
        assert(resp1.find("HTTP/1.1 200 OK") == 0);
        std::string want = std::to_string(expected_hash);
        assert(resp1.find(want) != std::string::npos);

        // 2) Chunked transfer-encoding upload (256 KiB in 16 KiB chunks)
        constexpr size_t k_chunked_total = 256u * 1024u;
        const uint64_t chunked_hash = fnv1a_step(k_fnv_offset, payload.data(), k_chunked_total);
        std::string hdr2 = "POST /upload-chunked HTTP/1.1\r\nHost: localhost\r\nTransfer-Encoding: "
                           "chunked\r\nConnection: close\r\n\r\n";
        assert(send_all(fd, hdr2.data(), hdr2.size()));
        for (size_t off = 0; off < k_chunked_total; off += 16384) {
            char chdr[32];
            int n = std::snprintf(chdr, sizeof(chdr), "%zx\r\n", size_t(16384));
            assert(send_all(fd, chdr, static_cast<size_t>(n)));
            assert(send_all(fd, payload.data() + off, 16384));
            assert(send_all(fd, "\r\n", 2));
        }
        assert(send_all(fd, "0\r\n\r\n", 5));
        std::string resp2 = recv_http_response(fd, carry);
        assert(resp2.find("HTTP/1.1 200 OK") == 0);
        assert(resp2.find(std::to_string(chunked_hash)) != std::string::npos);

        close(fd);
        done.store(true, std::memory_order_release);
    });

    struct UploadState {
        nk_http_server_request req = NK_INVALID_HANDLE;
        uint64_t hash = k_fnv_offset;
        uint64_t total = 0;
    };
    std::unordered_map<nk_http_server_request, UploadState> uploads;
    uint64_t peak_buffered = 0;

    auto drain_upload = [&](nk_http_server_request req_handle) {
        auto it = uploads.find(req_handle);
        if (it == uploads.end())
            return;
        nk_http_server_body_info bi{};
        bi.struct_size = sizeof(bi);
        if (nk_http_server_body_info_get(req_handle, &bi) == NK_OK) {
            if (bi.buffered_bytes > peak_buffered)
                peak_buffered = bi.buffered_bytes;
        }
        uint8_t buf[4096];
        for (;;) {
            uint64_t n = 0;
            nk_result r = nk_http_server_body_read(req_handle, buf, sizeof(buf), &n);
            if (r == NK_HTTP_ERROR_WOULD_BLOCK)
                break;
            assert(r == NK_OK);
            if (n == 0) {
                // EOF reached! Send computed hash back.
                std::string body = std::to_string(it->second.hash);
                nk_http_server_response resp{};
                resp.struct_size = sizeof(resp);
                resp.status_code = 200;
                resp.body = body.data();
                resp.body_size = body.size();
                assert(nk_http_server_respond(req_handle, &resp) == NK_OK);
                uploads.erase(it);
                break;
            }
            it->second.hash = fnv1a_step(it->second.hash, buf, static_cast<size_t>(n));
            it->second.total += n;
        }
    };

    pump_until(done, [&](const nk_event &ev) {
        if (ev.kind == NK_EVENT_HTTP_SERVER_REQUEST) {
            nk_http_server_request_info req{};
            req.struct_size = sizeof(req);
            assert(nk_http_server_event_request(&ev, &req) == NK_OK);
            uploads[req.request] = UploadState{req.request, k_fnv_offset, 0};
            drain_upload(req.request);
        } else if (ev.kind == NK_EVENT_HTTP_SERVER_BODY_DATA) {
            drain_upload(ev.source);
        }
    });

    client.join();
    // Peak buffered bytes must remain tightly bounded (8 KiB cap + at most one 32 KiB read slab).
    assert(peak_buffered <= 64u * 1024u);
    assert(nk_http_server_destroy(server) == NK_OK);
    std::printf("  [PASS] streamed upload (CL + chunked) with backpressure (peak_buf=%llu B)\n",
                static_cast<unsigned long long>(peak_buffered));
}

void test_sse_and_write_backpressure() {
    nk_http_server_options opts{};
    opts.struct_size = sizeof(opts);
    opts.bind_host = "127.0.0.1";
    opts.port = 0;
    opts.sse_keepalive_ms = 50;
    opts.response_high_water_bytes = 16384;

    nk_http_server server = NK_INVALID_HANDLE;
    assert(nk_http_server_create(&opts, &server) == NK_OK);
    nk_http_server_info info{};
    info.struct_size = sizeof(info);
    assert(nk_http_server_info_get(server, &info) == NK_OK);

    std::atomic<bool> done{false};
    std::atomic<bool> client_pause_reading{true};
    std::atomic<bool> client_got_sse{false};

    std::thread client([port = info.bound_port, &done, &client_pause_reading, &client_got_sse] {
        // 1) SSE client
        int sse_fd = connect_tcp(port);
        const std::string sse_req = "GET /sse HTTP/1.1\r\nHost: localhost\r\n\r\n";
        assert(send_all(sse_fd, sse_req.data(), sse_req.size()));
        std::string data = recv_until(sse_fd, "data: hello-sse\n\n");
        assert(data.find("Content-Type: text/event-stream") != std::string::npos);
        assert(data.find("Cache-Control: no-cache") != std::string::npos);
        assert(data.find(": keep-alive\n\n") != std::string::npos);
        assert(data.find("event: ping\nid: 7\ndata: hello-sse\n\n") != std::string::npos);
        client_got_sse.store(true, std::memory_order_release);
        close(sse_fd);

        // 2) Backpressured streamed response client
        int bp_fd = connect_tcp(port);
        int rcvbuf = 4096;
        setsockopt(bp_fd, SOL_SOCKET, SO_RCVBUF, &rcvbuf, sizeof(rcvbuf));
        const std::string bp_req = "GET /flood HTTP/1.1\r\nHost: localhost\r\n\r\n";
        assert(send_all(bp_fd, bp_req.data(), bp_req.size()));
        // Wait until server signals it hit WOULD_BLOCK.
        while (client_pause_reading.load(std::memory_order_acquire))
            std::this_thread::sleep_for(std::chrono::milliseconds(5));

        // With the small buffer Linux may send the megabytes it holds by now one window probe,
        // 200 ms, at a time.
        rcvbuf = 1024 * 1024;
        setsockopt(bp_fd, SOL_SOCKET, SO_RCVBUF, &rcvbuf, sizeof(rcvbuf));

        std::string all;
        char tmp[8192];
        for (;;) {
            ssize_t n = recv(bp_fd, tmp, sizeof(tmp), 0);
            if (n <= 0)
                break;
            all.append(tmp, static_cast<size_t>(n));
            if (all.find("0\r\n\r\n") != std::string::npos)
                break;
        }
        assert(all.find("HTTP/1.1 200 OK") == 0);
        assert(all.find("0\r\n\r\n") != std::string::npos);
        close(bp_fd);
        done.store(true, std::memory_order_release);
    });

    nk_http_server_request sse_req = NK_INVALID_HANDLE;
    nk_http_server_request flood_req = NK_INVALID_HANDLE;
    bool hit_would_block = false;
    bool got_drain = false;
    auto sse_start_time = std::chrono::steady_clock::now();
    bool sse_event_sent = false;
    std::vector<char> big_chunk(4096, 'Z');

    pump_until_tick(
        done,
        [&](const nk_event &ev) {
            if (ev.kind == NK_EVENT_HTTP_SERVER_REQUEST) {
                nk_http_server_request_info req{};
                req.struct_size = sizeof(req);
                assert(nk_http_server_event_request(&ev, &req) == NK_OK);
                std::string_view path(req.path, req.path_size);
                if (path == "/sse") {
                    nk_http_server_stream_options sopts{};
                    sopts.struct_size = sizeof(sopts);
                    sopts.status_code = 200;
                    sopts.flags = NK_HTTP_SERVER_STREAM_SSE;
                    sopts.content_length = NK_HTTP_CONTENT_LENGTH_UNKNOWN;
                    assert(nk_http_server_stream_begin(req.request, &sopts) == NK_OK);
                    sse_req = req.request;
                    sse_start_time = std::chrono::steady_clock::now();
                } else if (path == "/flood") {
                    nk_http_server_stream_options sopts{};
                    sopts.struct_size = sizeof(sopts);
                    sopts.status_code = 200;
                    sopts.flags = NK_HTTP_SERVER_STREAM_CHUNKED | NK_HTTP_SERVER_STREAM_CLOSE;
                    sopts.content_length = NK_HTTP_CONTENT_LENGTH_UNKNOWN;
                    assert(nk_http_server_stream_begin(req.request, &sopts) == NK_OK);
                    flood_req = req.request;
                    // Push chunks until backpressure triggers WOULD_BLOCK!
                    for (int i = 0; i < 4096; ++i) {
                        nk_result wr = nk_http_server_stream_write(flood_req, big_chunk.data(),
                                                                   big_chunk.size());
                        if (wr == NK_HTTP_ERROR_WOULD_BLOCK) {
                            hit_would_block = true;
                            client_pause_reading.store(false, std::memory_order_release);
                            break;
                        }
                        assert(wr == NK_OK);
                    }
                    if (!hit_would_block)
                        client_pause_reading.store(false, std::memory_order_release);
                }
            } else if (ev.kind == NK_EVENT_HTTP_SERVER_WRITE_DRAIN && ev.source == flood_req) {
                got_drain = true;
                assert(nk_http_server_stream_write(flood_req, "TAIL", 4) == NK_OK);
                assert(nk_http_server_stream_end(flood_req) == NK_OK);
                flood_req = NK_INVALID_HANDLE;
            }
        },
        [&]() {
            if (sse_req != NK_INVALID_HANDLE && !sse_event_sent) {
                auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                                   std::chrono::steady_clock::now() - sse_start_time)
                                   .count();
                if (elapsed >= 120) {
                    assert(nk_http_server_sse_send(sse_req, "ping", "7", "hello-sse") == NK_OK);
                    sse_event_sent = true;
                }
            }
        });

    client.join();
    assert(client_got_sse.load());
    assert(hit_would_block);
    assert(got_drain);
    assert(nk_http_server_destroy(server) == NK_OK);
    std::printf("  [PASS] SSE keep-alive + events + WRITE_DRAIN high-water backpressure\n");
}

void test_file_response_and_range() {
    // Create a deterministic 4 MiB file in /tmp.
    const std::string file_path =
        "/tmp/nk_http_server_range_test_" + std::to_string(getpid()) + ".bin";
    constexpr size_t k_file_size = 4u * 1024u * 1024u;
    std::vector<uint8_t> content(k_file_size);
    for (size_t i = 0; i < k_file_size; ++i)
        content[i] = static_cast<uint8_t>((i * 29u + (i >> 8)) & 0xffu);
    {
        std::ofstream ofs(file_path, std::ios::binary);
        ofs.write(reinterpret_cast<const char *>(content.data()),
                  static_cast<std::streamsize>(content.size()));
    }

    nk_http_server_options opts{};
    opts.struct_size = sizeof(opts);
    opts.bind_host = "127.0.0.1";
    opts.port = 0;
    nk_http_server server = NK_INVALID_HANDLE;
    assert(nk_http_server_create(&opts, &server) == NK_OK);
    nk_http_server_info info{};
    info.struct_size = sizeof(info);
    assert(nk_http_server_info_get(server, &info) == NK_OK);

    std::atomic<bool> done{false};
    std::thread client([port = info.bound_port, &content, &done] {
        int fd = connect_tcp(port);
        std::string carry;

        // 1) Full GET (4 MiB via uv_fs_sendfile)
        std::string r1_req = "GET /file HTTP/1.1\r\nHost: localhost\r\n\r\n";
        assert(send_all(fd, r1_req.data(), r1_req.size()));
        std::string r1 = recv_http_response(fd, carry);
        assert(r1.find("HTTP/1.1 200 OK") == 0);
        assert(r1.find("Accept-Ranges: bytes\r\n") != std::string::npos);
        size_t body_off = r1.find("\r\n\r\n") + 4;
        assert(r1.size() - body_off == content.size());
        assert(std::memcmp(r1.data() + body_off, content.data(), content.size()) == 0);

        // 2) Range GET (middle slice)
        std::string r2_req =
            "GET /file HTTP/1.1\r\nHost: localhost\r\nRange: bytes=1000000-2048575\r\n\r\n";
        assert(send_all(fd, r2_req.data(), r2_req.size()));
        std::string r2 = recv_http_response(fd, carry);
        assert(r2.find("HTTP/1.1 206 Partial Content") == 0);
        assert(r2.find("Content-Range: bytes 1000000-2048575/4194304\r\n") != std::string::npos);
        body_off = r2.find("\r\n\r\n") + 4;
        assert(r2.size() - body_off == 1048576u);
        assert(std::memcmp(r2.data() + body_off, content.data() + 1000000, 1048576u) == 0);

        // 3) Suffix range GET (last 64 KiB)
        std::string r3_req = "GET /file HTTP/1.1\r\nHost: localhost\r\nRange: bytes=-65536\r\n\r\n";
        assert(send_all(fd, r3_req.data(), r3_req.size()));
        std::string r3 = recv_http_response(fd, carry);
        assert(r3.find("HTTP/1.1 206 Partial Content") == 0);
        body_off = r3.find("\r\n\r\n") + 4;
        assert(r3.size() - body_off == 65536u);
        assert(std::memcmp(r3.data() + body_off, content.data() + content.size() - 65536, 65536u) ==
               0);

        // 4) Unsatisfiable Range -> 416
        std::string r4_req =
            "GET /file HTTP/1.1\r\nHost: localhost\r\nRange: bytes=99999999-\r\n\r\n";
        assert(send_all(fd, r4_req.data(), r4_req.size()));
        std::string r4 = recv_http_response(fd, carry);
        assert(r4.find("HTTP/1.1 416 Range Not Satisfiable") == 0);
        assert(r4.find("Content-Range: bytes */4194304\r\n") != std::string::npos);

        // 5) HEAD -> Content-Length without body
        std::string r5_req = "HEAD /file HTTP/1.1\r\nHost: localhost\r\n\r\n";
        assert(send_all(fd, r5_req.data(), r5_req.size()));
        std::string r5 = recv_http_response(fd, carry, true);
        assert(r5.find("HTTP/1.1 200 OK") == 0);
        assert(r5.find("Content-Length: 4194304\r\n") != std::string::npos);

        // 6) Missing file -> 404
        std::string r6_req = "GET /missing HTTP/1.1\r\nHost: localhost\r\n\r\n";
        assert(send_all(fd, r6_req.data(), r6_req.size()));
        std::string r6 = recv_http_response(fd, carry);
        assert(r6.find("HTTP/1.1 404 Not Found") == 0);

        close(fd);
        done.store(true, std::memory_order_release);
    });

    pump_until(done, [&](const nk_event &ev) {
        if (ev.kind != NK_EVENT_HTTP_SERVER_REQUEST)
            return;
        nk_http_server_request_info req{};
        req.struct_size = sizeof(req);
        assert(nk_http_server_event_request(&ev, &req) == NK_OK);
        std::string_view path(req.path, req.path_size);

        nk_http_server_file_options fopts{};
        fopts.struct_size = sizeof(fopts);
        fopts.flags = NK_HTTP_SERVER_FILE_HONOR_RANGE;
        fopts.content_type = "application/octet-stream";
        fopts.length = NK_HTTP_CONTENT_LENGTH_UNKNOWN;
        std::string missing_path = file_path + ".does_not_exist";
        fopts.file_path = (path == "/missing") ? missing_path.c_str() : file_path.c_str();
        assert(nk_http_server_respond_file(req.request, &fopts) == NK_OK);
    });

    client.join();
    std::remove(file_path.c_str());
    assert(nk_http_server_destroy(server) == NK_OK);
    std::printf(
        "  [PASS] zero-copy sendfile full, Range 206, suffix Range, 416, HEAD, 404\n");
}

#if defined(__linux__)
int count_open_fds() {
    DIR *dir = opendir("/proc/self/fd");
    if (!dir)
        return -1;
    int count = 0;
    while (readdir(dir) != nullptr)
        ++count;
    closedir(dir);
    return count;
}
#endif

void test_file_sendfile_edge_cases() {
    const std::string base = "/tmp/nk_http_sendfile_edge_" + std::to_string(getpid());
    const std::string large_path = base + "_large.bin";
    const std::string small_path = base + "_small.bin";
    const std::string empty_path = base + "_empty.bin";

    std::vector<uint8_t> large_content(4u * 1024u * 1024u);
    for (size_t i = 0; i < large_content.size(); ++i)
        large_content[i] = static_cast<uint8_t>((i * 29u + (i >> 9) + 17u) & 0xffu);
    const std::string small_content = "tiny-cork-check";

    {
        std::ofstream ofs(large_path, std::ios::binary);
        ofs.write(reinterpret_cast<const char *>(large_content.data()),
                  static_cast<std::streamsize>(large_content.size()));
    }
    {
        std::ofstream ofs(small_path, std::ios::binary);
        ofs.write(small_content.data(), static_cast<std::streamsize>(small_content.size()));
    }
    {
        std::ofstream ofs(empty_path, std::ios::binary);
    }

    nk_http_server_options opts{};
    opts.struct_size = sizeof(opts);
    opts.bind_host = "127.0.0.1";
    opts.port = 0;
    nk_http_server server = NK_INVALID_HANDLE;
    assert(nk_http_server_create(&opts, &server) == NK_OK);
    nk_http_server_info info{};
    info.struct_size = sizeof(info);
    assert(nk_http_server_info_get(server, &info) == NK_OK);

#if defined(__linux__)
    const int fds_before = count_open_fds();
#endif

    std::atomic<bool> done{false};
    std::thread clients([port = info.bound_port, &large_content, &small_content, &done] {
        // 1) Concurrent slow readers (forcing EAGAIN + UV_WRITABLE polling across many connections)
        //    alongside a fast /plaintext client verifying zero starvation or epoll EEXIST.
        std::vector<std::thread> workers;
        for (int w = 0; w < 6; ++w) {
            workers.emplace_back([port, &large_content, w] {
                int fd = connect_tcp(port);
                int rcvbuf = 16384;
                setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &rcvbuf, sizeof(rcvbuf));
                std::string req =
                    "GET /large HTTP/1.1\r\nHost: localhost\r\n\r\n";
                if (w % 2 == 1) {
                    req = "GET /large HTTP/1.1\r\nHost: localhost\r\n"
                          "Range: bytes=524288-3670015\r\n\r\n";
                }
                assert(send_all(fd, req.data(), req.size()));
                std::string carry;
                char tmp[4096];
                size_t hdr_end = std::string::npos;
                while (hdr_end == std::string::npos) {
                    ssize_t n = recv(fd, tmp, sizeof(tmp), 0);
                    assert(n > 0);
                    carry.append(tmp, static_cast<size_t>(n));
                    hdr_end = carry.find("\r\n\r\n");
                }
                const std::string headers = carry.substr(0, hdr_end + 4);
                const size_t expected_off = (w % 2 == 1) ? 524288u : 0u;
                const size_t expected_len =
                    (w % 2 == 1) ? (3670015u - 524288u + 1u) : large_content.size();
                assert(headers.find(w % 2 == 1 ? "HTTP/1.1 206 Partial Content"
                                               : "HTTP/1.1 200 OK") == 0);
                std::string body = carry.substr(hdr_end + 4);
                body.reserve(expected_len);
                int reads = 0;
                while (body.size() < expected_len) {
                    ssize_t n = recv(fd, tmp, sizeof(tmp), 0);
                    assert(n > 0);
                    body.append(tmp, static_cast<size_t>(n));
                    if ((++reads & 63) == 0)
                        std::this_thread::sleep_for(std::chrono::milliseconds(1));
                }
                assert(body.size() == expected_len);
                assert(std::memcmp(body.data(), large_content.data() + expected_off,
                                   expected_len) == 0);
                close(fd);
            });
        }
        workers.emplace_back([port] {
            int fd = connect_tcp(port);
            std::string carry;
            for (int i = 0; i < 40; ++i) {
                const std::string req = "GET /ping HTTP/1.1\r\nHost: localhost\r\n\r\n";
                assert(send_all(fd, req.data(), req.size()));
                const std::string resp = recv_http_response(fd, carry);
                assert(resp.find("HTTP/1.1 200 OK") == 0);
                assert(resp.size() >= 4 && resp.compare(resp.size() - 4, 4, "pong") == 0);
            }
            close(fd);
        });
        for (auto &t : workers)
            t.join();

        // 2) Pipelining + keep-alive: large file -> small file -> empty file -> plaintext ->
        //    explicit slice -> NK_HTTP_SERVER_FILE_CLOSE.
        {
            int fd = connect_tcp(port);
            std::string carry;
            const std::string pipe =
                "GET /large HTTP/1.1\r\nHost: localhost\r\nRange: bytes=0-1048575\r\n\r\n"
                "GET /small HTTP/1.1\r\nHost: localhost\r\n\r\n"
                "GET /empty HTTP/1.1\r\nHost: localhost\r\n\r\n"
                "GET /ping HTTP/1.1\r\nHost: localhost\r\n\r\n";
            assert(send_all(fd, pipe.data(), pipe.size()));

            const auto t0 = std::chrono::steady_clock::now();
            std::string r1 = recv_http_response(fd, carry);
            std::string r2 = recv_http_response(fd, carry);
            std::string r3 = recv_http_response(fd, carry);
            std::string r4 = recv_http_response(fd, carry);
            const auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                        std::chrono::steady_clock::now() - t0)
                                        .count();
            // Must not stall for TCP_CORK's 200ms timer on small/pipelined keep-alive responses.
            assert(elapsed_ms < 500);

            assert(r1.find("HTTP/1.1 206 Partial Content") == 0);
            size_t off1 = r1.find("\r\n\r\n") + 4;
            assert(r1.size() - off1 == 1048576u);
            assert(std::memcmp(r1.data() + off1, large_content.data(), 1048576u) == 0);

            assert(r2.find("HTTP/1.1 200 OK") == 0);
            assert(r2.substr(r2.find("\r\n\r\n") + 4) == small_content);

            assert(r3.find("HTTP/1.1 200 OK") == 0);
            assert(r3.find("Content-Length: 0\r\n") != std::string::npos);
            assert(r3.substr(r3.find("\r\n\r\n") + 4).empty());

            assert(r4.find("HTTP/1.1 200 OK") == 0);
            assert(r4.substr(r4.find("\r\n\r\n") + 4) == "pong");

            // Explicit offset/length slice + FILE_CLOSE closes socket after body.
            const std::string r5_req = "GET /slice-close HTTP/1.1\r\nHost: localhost\r\n\r\n";
            assert(send_all(fd, r5_req.data(), r5_req.size()));
            std::string r5 = recv_http_response(fd, carry);
            assert(r5.find("HTTP/1.1 200 OK") == 0);
            assert(r5.find("Connection: close\r\n") != std::string::npos);
            size_t off5 = r5.find("\r\n\r\n") + 4;
            assert(r5.size() - off5 == 65536u);
            assert(std::memcmp(r5.data() + off5, large_content.data() + 123456, 65536u) == 0);
            char eof_probe = 0;
            assert(recv(fd, &eof_probe, 1, 0) == 0);
            close(fd);
        }

        // 3) Abrupt disconnects (FIN and RST) mid-sendfile while backpressured.
        for (int i = 0; i < 12; ++i) {
            int fd = connect_tcp(port);
            int rcvbuf = 8192;
            setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &rcvbuf, sizeof(rcvbuf));
            const std::string req = "GET /large HTTP/1.1\r\nHost: localhost\r\n\r\n";
            assert(send_all(fd, req.data(), req.size()));
            char hdr_buf[512];
            ssize_t n = recv(fd, hdr_buf, sizeof(hdr_buf), 0);
            assert(n > 0);
            if (i % 2 == 1) {
                linger lg{1, 0}; // RST
                setsockopt(fd, SOL_SOCKET, SO_LINGER, &lg, sizeof(lg));
            }
            close(fd);
        }

        done.store(true, std::memory_order_release);
    });

    pump_until(done, [&](const nk_event &ev) {
        if (ev.kind != NK_EVENT_HTTP_SERVER_REQUEST)
            return;
        nk_http_server_request_info req{};
        req.struct_size = sizeof(req);
        assert(nk_http_server_event_request(&ev, &req) == NK_OK);
        const std::string_view path(req.path, req.path_size);

        if (path == "/ping") {
            nk_http_server_response resp{};
            resp.struct_size = sizeof(resp);
            resp.status_code = 200;
            resp.body = "pong";
            resp.body_size = 4;
            assert(nk_http_server_respond(req.request, &resp) == NK_OK);
            return;
        }

        nk_http_server_file_options fopts{};
        fopts.struct_size = sizeof(fopts);
        fopts.content_type = "application/octet-stream";
        fopts.length = NK_HTTP_CONTENT_LENGTH_UNKNOWN;
        if (path == "/large") {
            fopts.flags = NK_HTTP_SERVER_FILE_HONOR_RANGE;
            fopts.file_path = large_path.c_str();
        } else if (path == "/small") {
            fopts.file_path = small_path.c_str();
        } else if (path == "/empty") {
            fopts.file_path = empty_path.c_str();
        } else if (path == "/slice-close") {
            fopts.flags = NK_HTTP_SERVER_FILE_CLOSE;
            fopts.file_path = large_path.c_str();
            fopts.offset = 123456;
            fopts.length = 65536;
        }
        assert(nk_http_server_respond_file(req.request, &fopts) == NK_OK);
    });

    clients.join();

    // Wait briefly for abrupt disconnects to finish closing on the I/O thread.
    for (int i = 0; i < 100; ++i) {
        assert(nk_http_server_info_get(server, &info) == NK_OK);
        if (info.active_connections == 0)
            break;
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    assert(info.active_connections == 0);

#if defined(__linux__)
    const int fds_after = count_open_fds();
    assert(fds_before > 0 && fds_after <= fds_before);
#endif

    // 4) Destroy server while a stalled client has a 4 MiB sendfile blocked on UV_WRITABLE.
    {
        int stalled_fd = connect_tcp(info.bound_port);
        int rcvbuf = 8192;
        setsockopt(stalled_fd, SOL_SOCKET, SO_RCVBUF, &rcvbuf, sizeof(rcvbuf));
        const std::string req = "GET /large HTTP/1.1\r\nHost: localhost\r\n\r\n";
        assert(send_all(stalled_fd, req.data(), req.size()));
        std::atomic<bool> started{false};
        pump_until(started, [&](const nk_event &ev) {
            if (ev.kind != NK_EVENT_HTTP_SERVER_REQUEST)
                return;
            nk_http_server_request_info r{};
            r.struct_size = sizeof(r);
            assert(nk_http_server_event_request(&ev, &r) == NK_OK);
            nk_http_server_file_options fopts{};
            fopts.struct_size = sizeof(fopts);
            fopts.file_path = large_path.c_str();
            fopts.length = NK_HTTP_CONTENT_LENGTH_UNKNOWN;
            assert(nk_http_server_respond_file(r.request, &fopts) == NK_OK);
            started.store(true, std::memory_order_release);
        });
        // Give the I/O thread time to fill the socket buffer and arm UV_WRITABLE.
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        assert(nk_http_server_destroy(server) == NK_OK);
        close(stalled_fd);
    }

    std::remove(large_path.c_str());
    std::remove(small_path.c_str());
    std::remove(empty_path.c_str());
    std::printf("  [PASS] sendfile concurrency, pipelining, TCP_CORK, disconnects, FD leaks, and "
                "stalled destroy\n");
}

void test_sendfile_releases_dup_fd_on_idle_keepalive() {
    const std::string file_path =
        "/tmp/nk_http_sendfile_idle_fd_" + std::to_string(getpid()) + ".bin";
    constexpr size_t k_file_size = 4u * 1024u * 1024u;
    std::vector<uint8_t> content(k_file_size);
    for (size_t i = 0; i < k_file_size; ++i)
        content[i] = static_cast<uint8_t>((i * 53u + (i >> 7) + 11u) & 0xffu);
    {
        std::ofstream ofs(file_path, std::ios::binary);
        ofs.write(reinterpret_cast<const char *>(content.data()),
                  static_cast<std::streamsize>(content.size()));
    }

    nk_http_server_options opts{};
    opts.struct_size = sizeof(opts);
    opts.bind_host = "127.0.0.1";
    opts.port = 0;
    nk_http_server server = NK_INVALID_HANDLE;
    assert(nk_http_server_create(&opts, &server) == NK_OK);
    nk_http_server_info info{};
    info.struct_size = sizeof(info);
    assert(nk_http_server_info_get(server, &info) == NK_OK);

    constexpr int k_conns = 8;
    std::atomic<bool> done{false};
    std::thread client([port = info.bound_port, server, &content, &done] {
        std::vector<int> fds(k_conns, -1);
        std::vector<std::string> carries(k_conns);

        // 1) Open k_conns keep-alive connections and prime them with /ping so all server-side
        //    Connection objects are live and idle before measuring the baseline FD count.
        //    Use a 128 KiB SO_RCVBUF (>= 2x Linux loopback MSS so TCP does not stall in 200ms
        //    zero-window probes, yet far smaller than the 4 MiB file so direct sendfile(2)
        //    must hit EAGAIN and arm SendfilePoll with a dup()'d socket fd).
        const std::string ping_req = "GET /ping HTTP/1.1\r\nHost: localhost\r\n\r\n";
        for (int i = 0; i < k_conns; ++i) {
            fds[i] = connect_tcp(port);
            int rcvbuf = 131072;
            setsockopt(fds[i], SOL_SOCKET, SO_RCVBUF, &rcvbuf, sizeof(rcvbuf));
            assert(send_all(fds[i], ping_req.data(), ping_req.size()));
            const std::string resp = recv_http_response(fds[i], carries[i]);
            assert(resp.find("HTTP/1.1 200 OK") == 0);
            assert(resp.substr(resp.find("\r\n\r\n") + 4) == "pong");
        }

        nk_http_server_info sinfo{};
        sinfo.struct_size = sizeof(sinfo);
        assert(nk_http_server_info_get(server, &sinfo) == NK_OK);
        assert(sinfo.active_connections == static_cast<uint32_t>(k_conns));

#if defined(__linux__)
        const int fds_idle_baseline = count_open_fds();
        assert(fds_idle_baseline > 0);
#endif

        auto verify_file_response = [&](int fd, std::string &carry) {
            const std::string resp = recv_http_response(fd, carry);
            assert(resp.find("HTTP/1.1 200 OK") == 0);
            assert(resp.find("Connection: keep-alive\r\n") != std::string::npos);
            const size_t body_off = resp.find("\r\n\r\n") + 4;
            assert(resp.size() - body_off == content.size());
            assert(std::memcmp(resp.data() + body_off, content.data(), content.size()) == 0);
        };

        // 2) Start a 4 MiB file transfer on every keep-alive connection before draining, forcing
        //    EAGAIN + SendfilePoll (file_fd + dup_fd) on all connections, then drain all of them
        //    while keeping every keep-alive socket open.
        const std::string file_req = "GET /file HTTP/1.1\r\nHost: localhost\r\n\r\n";
        for (int i = 0; i < k_conns; ++i)
            assert(send_all(fds[i], file_req.data(), file_req.size()));

#if defined(__linux__)
        // Verify the test actually drove sendfile into EAGAIN + poll (opening file_fd + dup_fd).
        int fds_in_flight = fds_idle_baseline;
        for (int i = 0; i < 100; ++i) {
            fds_in_flight = count_open_fds();
            if (fds_in_flight >= fds_idle_baseline + 2 * k_conns)
                break;
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        assert(fds_in_flight >= fds_idle_baseline + 2 * k_conns);
#endif

        for (int i = 0; i < k_conns; ++i)
            verify_file_response(fds[i], carries[i]);

        // Wait for async uv_close() callbacks on the I/O thread to release all dup'd FDs while
        // every keep-alive connection stays open and idle.
#if defined(__linux__)
        int fds_after_first = -1;
        for (int i = 0; i < 100; ++i) {
            fds_after_first = count_open_fds();
            if (fds_after_first <= fds_idle_baseline)
                break;
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        assert(nk_http_server_info_get(server, &sinfo) == NK_OK);
        assert(sinfo.active_connections == static_cast<uint32_t>(k_conns));
        assert(fds_after_first <= fds_idle_baseline);
#endif

        // 3) Serve two back-to-back pipelined 4 MiB files on each open keep-alive connection
        //    (exercising fresh SendfilePoll creation while the previous poll may still be closing)
        //    followed by one more sequential file request.
        const std::string pipelined_two = file_req + file_req;
        for (int i = 0; i < k_conns; ++i)
            assert(send_all(fds[i], pipelined_two.data(), pipelined_two.size()));
        for (int i = 0; i < k_conns; ++i) {
            verify_file_response(fds[i], carries[i]);
            verify_file_response(fds[i], carries[i]);
        }
        for (int i = 0; i < k_conns; ++i) {
            assert(send_all(fds[i], file_req.data(), file_req.size()));
            verify_file_response(fds[i], carries[i]);
        }

#if defined(__linux__)
        int fds_after_repeat = -1;
        for (int i = 0; i < 100; ++i) {
            fds_after_repeat = count_open_fds();
            if (fds_after_repeat <= fds_idle_baseline)
                break;
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        assert(nk_http_server_info_get(server, &sinfo) == NK_OK);
        assert(sinfo.active_connections == static_cast<uint32_t>(k_conns));
        assert(fds_after_repeat <= fds_idle_baseline);
#endif

        for (int fd : fds)
            close(fd);
        done.store(true, std::memory_order_release);
    });

    pump_until(done, [&](const nk_event &ev) {
        if (ev.kind != NK_EVENT_HTTP_SERVER_REQUEST)
            return;
        nk_http_server_request_info req{};
        req.struct_size = sizeof(req);
        assert(nk_http_server_event_request(&ev, &req) == NK_OK);
        const std::string_view path(req.path, req.path_size);
        if (path == "/ping") {
            nk_http_server_response resp{};
            resp.struct_size = sizeof(resp);
            resp.status_code = 200;
            resp.body = "pong";
            resp.body_size = 4;
            assert(nk_http_server_respond(req.request, &resp) == NK_OK);
            return;
        }
        nk_http_server_file_options fopts{};
        fopts.struct_size = sizeof(fopts);
        fopts.content_type = "application/octet-stream";
        fopts.file_path = file_path.c_str();
        fopts.length = NK_HTTP_CONTENT_LENGTH_UNKNOWN;
        assert(nk_http_server_respond_file(req.request, &fopts) == NK_OK);
    });

    client.join();
    std::remove(file_path.c_str());
    assert(nk_http_server_destroy(server) == NK_OK);
    std::printf(
        "  [PASS] sendfile releases dup'd fd on idle keep-alive and serves back-to-back files\n");
}

void test_limits_and_malformed_isolation() {
    nk_http_server_options opts{};
    opts.struct_size = sizeof(opts);
    opts.bind_host = "127.0.0.1";
    opts.port = 0;
    opts.max_connections = 8;
    opts.max_request_line_bytes = 128;
    opts.max_header_bytes = 512;
    opts.max_header_count = 6;
    opts.max_body_bytes = 1024;
    opts.header_timeout_ms = 150;

    nk_http_server server = NK_INVALID_HANDLE;
    assert(nk_http_server_create(&opts, &server) == NK_OK);
    nk_http_server_info info{};
    info.struct_size = sizeof(info);
    assert(nk_http_server_info_get(server, &info) == NK_OK);

    std::atomic<bool> done{false};
    std::thread client([port = info.bound_port, &done] {
        // Keep a healthy client alive throughout every single malformed/oversized attack.
        int healthy = connect_tcp(port);
        std::string hcarry;
        auto check_healthy = [&] {
            const std::string ok_req = "GET /ok HTTP/1.1\r\nHost: localhost\r\n\r\n";
            assert(send_all(healthy, ok_req.data(), ok_req.size()));
            std::string r = recv_http_response(healthy, hcarry);
            assert(r.find("HTTP/1.1 200 OK") == 0);
            assert(r.find("alive") != std::string::npos);
        };
        check_healthy();

        auto send_bad = [&](const std::string &raw, std::string_view expected_prefix) {
            int fd = connect_tcp(port);
            assert(send_all(fd, raw.data(), raw.size()));
            std::string resp = recv_until(fd, "\r\n\r\n");
            assert(resp.find(expected_prefix) == 0);
            close(fd);
            check_healthy();
        };

        // 1) Malformed HTTP
        send_bad("NOT_HTTP_AT_ALL /foo\r\n\r\n", "HTTP/1.1 400");

        // 2) Oversized request line (> 128 bytes) -> 414
        send_bad("GET /" + std::string(200, 'a') + " HTTP/1.1\r\nHost: x\r\n\r\n", "HTTP/1.1 414");

        // 3) Too many headers (> 6) -> 431
        std::string many_hdrs = "GET /ok HTTP/1.1\r\n";
        for (int i = 0; i < 10; ++i)
            many_hdrs += "X-H" + std::to_string(i) + ": v\r\n";
        many_hdrs += "\r\n";
        send_bad(many_hdrs, "HTTP/1.1 431");

        // 4) Oversized header bytes (> 512 bytes) -> 431
        send_bad("GET /ok HTTP/1.1\r\nX-Big: " + std::string(600, 'b') + "\r\n\r\n",
                 "HTTP/1.1 431");

        // 5) Oversized Content-Length (> 1024 bytes) -> 413
        send_bad("POST /ok HTTP/1.1\r\nHost: x\r\nContent-Length: 4096\r\n\r\n", "HTTP/1.1 413");

        // 6) Oversized chunked body (> 1024 bytes) -> 413
        send_bad("POST /ok HTTP/1.1\r\nHost: x\r\nTransfer-Encoding: chunked\r\n\r\n800\r\n" +
                     std::string(2048, 'c') + "\r\n0\r\n\r\n",
                 "HTTP/1.1 413");

        // 7) Header timeout (slowloris) -> 408
        {
            int slow = connect_tcp(port);
            const char *partial = "GET /slow HTTP/1.1\r\nHost: loca";
            assert(send_all(slow, partial, std::strlen(partial)));
            std::string resp = recv_until(slow, "\r\n\r\n");
            assert(resp.find("HTTP/1.1 408") == 0);
            close(slow);
            check_healthy();
        }

        // 8) Max connections cap (healthy + 7 fillers = 8; 9th is rejected cleanly)
        std::vector<int> fillers;
        for (int i = 0; i < 7; ++i)
            fillers.push_back(connect_tcp(port));
        std::this_thread::sleep_for(std::chrono::milliseconds(30));
        int overflow = connect_tcp(port);
        const char *probe = "GET /over HTTP/1.1\r\nHost: x\r\n\r\n";
        (void)send_all(overflow, probe, std::strlen(probe));
        char tmp[64];
        ssize_t n = recv(overflow, tmp, sizeof(tmp), 0);
        assert(n <= 0); // Rejected and closed immediately.
        close(overflow);
        for (int f : fillers)
            close(f);
        check_healthy();

        close(healthy);
        done.store(true, std::memory_order_release);
    });

    pump_until(done, [&](const nk_event &ev) {
        if (ev.kind != NK_EVENT_HTTP_SERVER_REQUEST)
            return;
        nk_http_server_request_info req{};
        req.struct_size = sizeof(req);
        assert(nk_http_server_event_request(&ev, &req) == NK_OK);
        if (req.flags & NK_HTTP_SERVER_REQ_HAS_BODY)
            return; // Chunked oversized body test will abort before app responds.
        nk_http_server_response resp{};
        resp.struct_size = sizeof(resp);
        resp.status_code = 200;
        resp.body = "alive";
        resp.body_size = 5;
        assert(nk_http_server_respond(req.request, &resp) == NK_OK);
    });

    client.join();
    assert(nk_http_server_info_get(server, &info) == NK_OK);
    assert(info.rejected_requests >= 8);
    assert(nk_http_server_destroy(server) == NK_OK);
    std::printf("  [PASS] all limit/malformed/timeout rejections (rejected=%llu) without impacting "
                "live client\n",
                static_cast<unsigned long long>(info.rejected_requests));
}

nk_http_server start_server(const nk_http_server_options &opts, uint16_t &port) {
    nk_http_server server = NK_INVALID_HANDLE;
    assert(nk_http_server_create(&opts, &server) == NK_OK);
    nk_http_server_info info{};
    info.struct_size = sizeof(info);
    assert(nk_http_server_info_get(server, &info) == NK_OK);
    port = info.bound_port;
    return server;
}

void respond_text(nk_http_server_request request, std::string_view body) {
    nk_http_server_response resp{};
    resp.struct_size = sizeof(resp);
    resp.status_code = 200;
    resp.body = body.data();
    resp.body_size = body.size();
    assert(nk_http_server_respond(request, &resp) == NK_OK);
}

// Each request takes a handle. A server must neither run out of them nor slow down looking for one:
// the handle table stays as small as the requests in flight, and a finished request's handle fails.
void test_request_handles_are_recycled() {
    nk_http_server_options opts{};
    opts.struct_size = sizeof(opts);
    uint16_t port = 0;
    const nk_http_server server = start_server(opts, port);

    constexpr uint32_t k_requests = 60000; // About 15 slots' worth of 4,095 generations.
    constexpr uint32_t k_batch = 100;
    constexpr uint32_t k_slot_mask = (1u << 20) - 1u;
    std::atomic<bool> done{false};
    std::thread client([port, &done] {
        const int fd = connect_tcp(port);
        std::string carry;
        std::string batch;
        for (uint32_t i = 0; i < k_batch; ++i)
            batch += "GET /n HTTP/1.1\r\nHost: x\r\n\r\n";
        for (uint32_t sent = 0; sent < k_requests; sent += k_batch) {
            assert(send_all(fd, batch.data(), batch.size()));
            for (uint32_t i = 0; i < k_batch; ++i) {
                const std::string r = recv_http_response(fd, carry);
                assert(r.find("HTTP/1.1 200 OK") == 0 && r.substr(r.size() - 2) == "ok");
            }
        }
        close(fd);
        done.store(true, std::memory_order_release);
    });

    uint32_t handled = 0;
    uint32_t highest_slot = 0;
    nk_http_server_request first = NK_INVALID_HANDLE;
    pump_until(done, [&](const nk_event &ev) {
        if (ev.kind != NK_EVENT_HTTP_SERVER_REQUEST)
            return;
        nk_http_server_request_info req{};
        req.struct_size = sizeof(req);
        assert(nk_http_server_event_request(&ev, &req) == NK_OK);
        highest_slot = std::max(highest_slot, req.request & k_slot_mask);
        if (first == NK_INVALID_HANDLE)
            first = req.request;
        else
            assert(req.request != first);
        respond_text(req.request, "ok");
        ++handled;
    });
    client.join();
    assert(handled == k_requests);
    assert(highest_slot < 100);
    nk_http_server_body_info body{};
    body.struct_size = sizeof(body);
    assert(nk_http_server_body_info_get(first, &body) == NK_ERROR_INVALID_HANDLE);
    assert(nk_http_server_destroy(server) == NK_OK);
    std::printf("  [PASS] %u requests on recycled handles (highest slot %u)\n", handled,
                highest_slot);
}

void test_headers_partial_writes_and_early_answers() {
    nk_http_server_options opts{};
    opts.struct_size = sizeof(opts);
    uint16_t port = 0;
    const nk_http_server server = start_server(opts, port);
    std::string big(8u * 1024u * 1024u, '\0');
    for (size_t i = 0; i < big.size(); ++i)
        big[i] = static_cast<char>('a' + (i * 7u + (i >> 12)) % 26u);

    std::atomic<bool> done{false};
    std::thread client([port, &big, &done] {
        const int fd = connect_tcp(port);
        std::string carry;
        // 1) A header without a value, and every byte in a packet of its own.
        const std::string split = "GET /headers?q HTTP/1.1\r\nHost: x\r\nX-Empty:\r\n"
                                  "X-Last:  last value \r\n\r\n";
        for (const char c : split)
            assert(send_all(fd, &c, 1));
        const std::string r1 = recv_http_response(fd, carry);
        assert(r1.find("Host=x;X-Empty=;X-Last=last value") != std::string::npos);

        // 2) More than the socket takes at once, read slowly; then the connection goes on.
        const std::string get_big = "GET /big HTTP/1.1\r\nHost: x\r\n\r\n";
        assert(send_all(fd, get_big.data(), get_big.size()));
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        const std::string r2 = recv_http_response(fd, carry);
        const size_t body_at = r2.find("\r\n\r\n") + 4;
        assert(r2.find("Connection: keep-alive\r\n") < body_at);
        assert(r2.compare(body_at, std::string::npos, big) == 0);

        // 3) An answer before the body arrived: the connection can't be used again.
        const std::string early =
            "POST /early HTTP/1.1\r\nHost: x\r\nContent-Length: 100\r\n\r\npart";
        assert(send_all(fd, early.data(), early.size()));
        const std::string r3 = recv_http_response(fd, carry);
        assert(r3.find("Connection: close\r\n\r\nearly") != std::string::npos);
        char byte = 0;
        assert(recv(fd, &byte, 1, 0) <= 0);
        close(fd);
        done.store(true, std::memory_order_release);
    });

    pump_until(done, [&](const nk_event &ev) {
        if (ev.kind != NK_EVENT_HTTP_SERVER_REQUEST)
            return;
        nk_http_server_request_info req{};
        req.struct_size = sizeof(req);
        assert(nk_http_server_event_request(&ev, &req) == NK_OK);
        const std::string_view path(req.path, req.path_size);
        if (path == "/big") {
            respond_text(req.request, big);
        } else if (path == "/early") {
            respond_text(req.request, "early");
        } else {
            std::string text;
            for (uint32_t i = 0; i < req.header_count; ++i) {
                nk_http_header h{};
                assert(nk_http_server_request_header(&req, i, &h) == NK_OK);
                text += std::string(i ? ";" : "") + std::string(h.name, h.name_size) + "=" +
                        std::string(h.value, h.value_size);
            }
            respond_text(req.request, text);
        }
    });
    client.join();
    assert(nk_http_server_destroy(server) == NK_OK);
    std::printf("  [PASS] split and empty headers, partial writes, answers before the body\n");
}

// The idle deadline moves with each request: an active connection outlives it, an idle one ends.
void test_idle_deadline() {
    nk_http_server_options opts{};
    opts.struct_size = sizeof(opts);
    opts.idle_timeout_ms = 300;
    uint16_t port = 0;
    const nk_http_server server = start_server(opts, port);
    std::atomic<bool> done{false};
    std::thread client([port, &done] {
        const int fd = connect_tcp(port);
        std::string carry;
        const std::string get = "GET / HTTP/1.1\r\nHost: x\r\n\r\n";
        for (int i = 0; i < 8; ++i) {
            assert(send_all(fd, get.data(), get.size()));
            assert(recv_http_response(fd, carry).find("HTTP/1.1 200 OK") == 0);
            if (i + 1 < 8)
                std::this_thread::sleep_for(std::chrono::milliseconds(75));
        }
        const auto idle_since = std::chrono::steady_clock::now();
        char byte = 0;
        assert(recv(fd, &byte, 1, 0) == 0);
        const auto idle = std::chrono::steady_clock::now() - idle_since;
        assert(idle > std::chrono::milliseconds(150) && idle < std::chrono::seconds(4));
        close(fd);
        done.store(true, std::memory_order_release);
    });
    pump_until(done, [&](const nk_event &ev) {
        if (ev.kind != NK_EVENT_HTTP_SERVER_REQUEST)
            return;
        nk_http_server_request_info req{};
        req.struct_size = sizeof(req);
        assert(nk_http_server_event_request(&ev, &req) == NK_OK);
        respond_text(req.request, "ok");
    });
    client.join();
    assert(nk_http_server_destroy(server) == NK_OK);
    std::printf("  [PASS] idle deadline moves with activity\n");
}

} // namespace

nk_result create_server(uint16_t port, nk_http_server_flags flags, nk_http_server &server) {
    nk_http_server_options opts{};
    opts.struct_size = sizeof(opts);
    opts.port = port;
    opts.flags = flags;
    return nk_http_server_create(&opts, &server);
}

uint16_t bound_port(nk_http_server server) {
    nk_http_server_info info{};
    info.struct_size = sizeof(info);
    assert(nk_http_server_info_get(server, &info) == NK_OK);
    return info.bound_port;
}

/* Servers that all ask for it share a port; one that didn't keeps it. */
void test_reuse_port() {
    nk_http_server alone = NK_INVALID_HANDLE, refused = NK_INVALID_HANDLE;
    assert(create_server(0, 0, alone) == NK_OK);
    assert(create_server(bound_port(alone), 0, refused) == NK_HTTP_SERVER_ERROR_ADDRESS_IN_USE);
    assert(create_server(bound_port(alone), NK_HTTP_SERVER_REUSE_PORT, refused) ==
           NK_HTTP_SERVER_ERROR_ADDRESS_IN_USE);
    assert(refused == NK_INVALID_HANDLE);
    assert(nk_http_server_destroy(alone) == NK_OK);

    nk_http_server first = NK_INVALID_HANDLE, second = NK_INVALID_HANDLE;
    assert(create_server(0, NK_HTTP_SERVER_REUSE_PORT, first) == NK_OK);
    const uint16_t port = bound_port(first);
    assert(port != 0);
    assert(create_server(port, 0, refused) == NK_HTTP_SERVER_ERROR_ADDRESS_IN_USE);
    const nk_result shared = create_server(port, NK_HTTP_SERVER_REUSE_PORT, second);
#if defined(__linux__)
    assert(shared == NK_OK);
    assert(bound_port(second) == port);
#else
    if (shared != NK_OK) {
        assert(shared == NK_HTTP_SERVER_ERROR_ADDRESS_IN_USE);
        assert(nk_http_server_destroy(first) == NK_OK);
        return;
    }
#endif

    constexpr int k_clients = 64;
    int served_first = 0, served_second = 0;
    const auto exchange_all = [&] {
        std::atomic<bool> done{false};
        std::thread client([&] {
            for (int i = 0; i < k_clients; ++i) {
                const int fd = connect_tcp(port);
                const std::string_view request = "GET / HTTP/1.1\r\nHost: h\r\n\r\n";
                assert(send_all(fd, request.data(), request.size()));
                std::string carry;
                assert(recv_http_response(fd, carry).find("shared") != std::string::npos);
                close(fd);
            }
            done = true;
            nk_wake_events();
        });
        pump_until_tick(
            done,
            [&](const nk_event &event) {
                if (event.kind != NK_EVENT_HTTP_SERVER_REQUEST)
                    return;
                nk_http_server_request_info info{};
                info.struct_size = sizeof(info);
                assert(nk_http_server_event_request(&event, &info) == NK_OK);
                ++(event.source == first ? served_first : served_second);
                respond_text(info.request, "shared");
            },
            [] {});
        client.join();
    };
    // The kernel picks by a hash of the client's address: one server getting all 64 is 2^-63.
    exchange_all();
    assert(served_first > 0 && served_second > 0);
    assert(served_first + served_second == k_clients);

    // The port outlives one of its servers.
    assert(nk_http_server_destroy(first) == NK_OK);
    served_first = served_second = 0;
    exchange_all();
    assert(served_first == 0 && served_second == k_clients);
    assert(nk_http_server_destroy(second) == NK_OK);
}

/* Bindings read a copy of the header table by the layout nativekit_http_server.h gives. */
void test_header_table_layout() {
    nk_http_server server = NK_INVALID_HANDLE;
    assert(create_server(0, 0, server) == NK_OK);
    const uint16_t port = bound_port(server);
    std::atomic<bool> done{false};
    std::thread client([&] {
        const int fd = connect_tcp(port);
        const std::string_view request =
            "GET /?q HTTP/1.1\r\nHost: h\r\nX-Empty:\r\nX-Long-Name: some value\r\n\r\n";
        assert(send_all(fd, request.data(), request.size()));
        std::string carry;
        assert(recv_http_response(fd, carry).find("read") != std::string::npos);
        close(fd);
        done = true;
        nk_wake_events();
    });
    int requests = 0;
    pump_until_tick(
        done,
        [&](const nk_event &event) {
            if (event.kind != NK_EVENT_HTTP_SERVER_REQUEST)
                return;
            nk_http_server_request_info info{};
            info.struct_size = sizeof(info);
            assert(nk_http_server_event_request(&event, &info) == NK_OK);
            assert(info.header_count == 3);
            const auto *bytes = static_cast<const char *>(info.headers);
            const std::vector<char> table(bytes, bytes + info.headers_size);
            for (uint32_t i = 0; i < info.header_count; ++i) {
                uint64_t entry[4];
                std::memcpy(entry, table.data() + i * sizeof(entry), sizeof(entry));
                assert(entry[0] + entry[1] <= table.size() && entry[2] + entry[3] <= table.size());
                nk_http_header header{};
                assert(nk_http_server_request_header(&info, i, &header) == NK_OK);
                assert(std::string_view(table.data() + entry[0], entry[1]) ==
                       std::string_view(header.name, header.name_size));
                assert(std::string_view(table.data() + entry[2], entry[3]) ==
                       std::string_view(header.value, header.value_size));
            }
            ++requests;
            respond_text(info.request, "read");
        },
        [] {});
    client.join();
    assert(requests == 1);
    assert(nk_http_server_destroy(server) == NK_OK);
}

// ---------------------------------------------------------------------------
// WebSocket upgrade (RFC 6455)
// ---------------------------------------------------------------------------

constexpr std::string_view k_ws_test_key = "dGhlIHNhbXBsZSBub25jZQ==";
constexpr std::string_view k_ws_test_accept = "s3pPLMBiTxaQ9kYGzzhZRbK+xOo=";

std::string ws_upgrade_request(std::string_view path, std::string_view more = {}) {
    return "GET " + std::string(path) +
           " HTTP/1.1\r\nHost: h\r\nUpgrade: WebSocket\r\nConnection: keep-alive, Upgrade\r\n"
           "Sec-WebSocket-Key: " +
           std::string(k_ws_test_key) + "\r\nSec-WebSocket-Version: 13\r\n" + std::string(more) +
           "\r\n";
}

std::string ws_frame(uint8_t first, std::string_view payload, bool masked = true) {
    std::string out(1, static_cast<char>(first));
    const char mask_bit = masked ? static_cast<char>(0x80) : '\0';
    if (payload.size() < 126) {
        out += static_cast<char>(mask_bit | static_cast<char>(payload.size()));
    } else {
        const int bytes = payload.size() <= 0xffff ? 2 : 8;
        out += static_cast<char>(mask_bit | static_cast<char>(bytes == 2 ? 126 : 127));
        for (int shift = (bytes - 1) * 8; shift >= 0; shift -= 8)
            out += static_cast<char>((static_cast<uint64_t>(payload.size()) >> shift) & 0xff);
    }
    if (!masked)
        return out += payload;
    const char mask[4] = {0x37, static_cast<char>(0xfa), 0x21, 0x3d};
    out.append(mask, sizeof(mask));
    for (size_t i = 0; i < payload.size(); ++i)
        out += static_cast<char>(payload[i] ^ mask[i % 4]);
    return out;
}

std::string ws_close_body(uint32_t status, std::string_view reason = {}) {
    return std::string{static_cast<char>(status >> 8), static_cast<char>(status & 0xff)} +
           std::string(reason);
}

struct WsClient {
    int fd = -1;
    std::string carry;

    explicit WsClient(uint16_t port) : fd(connect_tcp(port)) {}
    WsClient(const WsClient &) = delete;
    WsClient &operator=(const WsClient &) = delete;
    ~WsClient() { close(fd); }

    void send(std::string_view bytes) { assert(send_all(fd, bytes.data(), bytes.size())); }

    std::string upgrade(std::string_view path, std::string_view more = {}) {
        send(ws_upgrade_request(path, more));
        return recv_http_response(fd, carry, true);
    }

    /* False once the server closed the connection. */
    bool fill(size_t size) {
        char tmp[16384];
        while (carry.size() < size) {
            const ssize_t n = recv(fd, tmp, sizeof(tmp), 0);
            if (n <= 0)
                return false;
            carry.append(tmp, static_cast<size_t>(n));
        }
        return true;
    }

    /* Reads one frame, which must be whole and unmasked, and answers its payload. */
    std::string expect(uint8_t first) {
        assert(fill(2));
        assert(static_cast<uint8_t>(carry[0]) == first);
        uint64_t size = static_cast<uint8_t>(carry[1]);
        assert(size < 128);
        size_t header = 2;
        if (size >= 126) {
            const size_t bytes = size == 126 ? 2 : 8;
            header += bytes;
            assert(fill(header));
            size = 0;
            for (size_t i = 0; i < bytes; ++i)
                size = (size << 8) | static_cast<uint8_t>(carry[2 + i]);
            assert(size >= (bytes == 2 ? 126u : 65536u));
        }
        assert(fill(header + static_cast<size_t>(size)));
        std::string payload = carry.substr(header, static_cast<size_t>(size));
        carry.erase(0, header + static_cast<size_t>(size));
        return payload;
    }

    void expect_end() { assert(!fill(carry.size() + 1) && carry.empty()); }
};

struct WsClosed {
    uint32_t status = 0;
    std::string reason;
    nk_result result = NK_OK;
};

/* An application that echoes, and does what a connection's path asks for. */
struct WsApp {
    nk_http_server server = NK_INVALID_HANDLE;
    uint16_t port = 0;
    nk_http_server_ws_options options{};
    std::unordered_map<nk_http_server_request, std::string> open;
    std::vector<WsClosed> closed;
    std::atomic<int> closed_count{0};
    int messages = 0;
    int drains = 0;
    int refused = 0;
    std::atomic<bool> stop_flood{false};
    std::atomic<int> flood_sends{0};
    std::atomic<bool> hold{false};
    std::vector<nk_event> held;
    std::deque<std::pair<nk_http_server_ws_opcode, std::string>> unsent;
    std::atomic<size_t> held_count{0};

    WsApp() {
        nk_http_server_options opts{};
        opts.struct_size = sizeof(opts);
        assert(nk_http_server_create(&opts, &server) == NK_OK);
        port = bound_port(server);
        options.struct_size = sizeof(options);
    }
    ~WsApp() {
        for (auto &event : held)
            nk_event_release(&event);
        if (server != NK_INVALID_HANDLE)
            assert(nk_http_server_destroy(server) == NK_OK);
    }

    /* A call fails as expected, or because the client has ended the connection by now. */
    static bool refuses(nk_result result, nk_result expected) {
        return result == expected || result == NK_ERROR_INVALID_HANDLE;
    }

    void on_request(const nk_event &event) {
        nk_http_server_request_info info{};
        info.struct_size = sizeof(info);
        assert(nk_http_server_event_request(&event, &info) == NK_OK);
        const std::string path(info.path, info.path_size);
        const nk_http_server_request request = info.request;
        const bool valid = (info.flags & NK_HTTP_SERVER_REQ_WEBSOCKET) != 0;
        if (path == "/plain") {
            respond_text(request, "plain");
            return;
        }
        nk_http_header extra[2]{};
        extra[0] = {"X-Extra", 7, "yes", 3};
        extra[1] = {"Sec-WebSocket-Accept", 20, "forged", 6};
        auto opts = options;
        opts.headers = extra;
        opts.header_count = 2;
        if (path == "/chat") {
            opts.protocol = "not.offered";
            assert(nk_http_server_upgrade_websocket(request, &opts) == NK_ERROR_NOT_FOUND);
            opts.protocol = "chat.v2";
        }
        assert(nk_http_server_ws_send(request, NK_HTTP_SERVER_WS_TEXT, "x", 1) ==
               NK_ERROR_INVALID_REQUEST);
        const nk_result upgraded = nk_http_server_upgrade_websocket(request, &opts);
        assert((upgraded == NK_OK) == valid);
        if (!valid) {
            assert(upgraded == NK_ERROR_INVALID_DATA);
            ++refused;
            respond_text(request, "refused");
            return;
        }
        // It is answered: neither a response nor another upgrade is possible.
        assert(refuses(nk_http_server_upgrade_websocket(request, &opts), NK_ERROR_INVALID_REQUEST));
        assert(refuses(nk_http_server_stream_write(request, "x", 1), NK_ERROR_INVALID_REQUEST));
        open.emplace(request, path);
        if (path == "/bye") {
            assert(nk_http_server_ws_close(request, 1005, nullptr, 0) == NK_ERROR_INVALID_ARGUMENT);
            assert(nk_http_server_ws_close(request, 0, "why", 3) == NK_ERROR_INVALID_ARGUMENT);
            assert(nk_http_server_ws_send(request, NK_HTTP_SERVER_WS_TEXT, "\xff", 1) ==
                   NK_ERROR_INVALID_ARGUMENT);
            assert(nk_http_server_ws_send(request, 8, "x", 1) == NK_ERROR_INVALID_ARGUMENT);
            assert(nk_http_server_ws_send(request, NK_HTTP_SERVER_WS_TEXT, "last", 4) == NK_OK);
            assert(nk_http_server_ws_ping(request, "p", 1) == NK_OK);
            assert(nk_http_server_ws_close(request, 4001, "bye", 3) == NK_OK);
            assert(refuses(nk_http_server_ws_send(request, NK_HTTP_SERVER_WS_TEXT, "x", 1),
                           NK_HTTP_SERVER_ERROR_CLOSED));
            assert(refuses(nk_http_server_ws_close(request, 1000, nullptr, 0),
                           NK_HTTP_SERVER_ERROR_CLOSED));
        } else if (path == "/flood") {
            flood(request);
        } else if (path == "/abort") {
            assert(nk_http_server_request_abort(request) == NK_OK);
        }
    }

    void flood(nk_http_server_request request) {
        const std::string block(32768, 'f');
        nk_result result = NK_OK;
        while (result == NK_OK) {
            result = nk_http_server_ws_send(request, NK_HTTP_SERVER_WS_BINARY, block.data(),
                                            block.size());
            ++flood_sends;
            if (stop_flood && result == NK_OK) {
                assert(nk_http_server_ws_close(request, 1000, nullptr, 0) == NK_OK);
                return;
            }
        }
        assert(result == NK_HTTP_ERROR_WOULD_BLOCK);
    }

    void on_message(const nk_event &event) {
        nk_http_server_ws_message message{};
        message.struct_size = sizeof(message);
        assert(nk_http_server_ws_event_message(&event, &message) == NK_OK);
        assert(nk_http_server_ws_event_message(&event, &message) == NK_OK);
        assert(message.request == event.source && open.count(event.source) == 1);
        ++messages;
        unsent.emplace_back(message.opcode, std::string(static_cast<const char *>(message.data),
                                                        static_cast<size_t>(message.data_size)));
        send_unsent(event.source);
    }

    /* Only one connection at a time has echoes that wait for a drain. */
    void send_unsent(nk_http_server_request request) {
        for (; !unsent.empty(); unsent.pop_front()) {
            const auto &[opcode, data] = unsent.front();
            const nk_result sent =
                nk_http_server_ws_send(request, opcode, data.data(), data.size());
            if (sent == NK_HTTP_ERROR_WOULD_BLOCK)
                return;
            // Closing, or closed with the event for that still queued.
            assert(sent == NK_OK || sent == NK_HTTP_SERVER_ERROR_CLOSED ||
                   sent == NK_ERROR_INVALID_HANDLE);
        }
    }

    /* Answers whether it kept the event. */
    bool on_event(nk_event &event) {
        nk_http_server_ws_close_info info{};
        info.struct_size = sizeof(info);
        switch (event.kind) {
        case NK_EVENT_HTTP_SERVER_REQUEST:
            on_request(event);
            break;
        case NK_EVENT_HTTP_SERVER_WS_MESSAGE:
            if (hold) {
                held.push_back(event);
                held_count = held.size();
                return true;
            }
            on_message(event);
            break;
        case NK_EVENT_HTTP_SERVER_WRITE_DRAIN:
            ++drains;
            if (open.at(event.source) == "/flood")
                flood(event.source);
            else
                send_unsent(event.source);
            break;
        case NK_EVENT_HTTP_SERVER_REQUEST_CLOSED:
            if (open.erase(event.source) == 0) {
                assert(nk_http_server_ws_event_close(&event, &info) == NK_ERROR_INVALID_DATA);
                break;
            }
            assert(nk_http_server_ws_event_close(&event, &info) == NK_OK);
            closed.push_back(
                {info.status_code, std::string(info.reason, info.reason_size), event.result});
            closed_count = static_cast<int>(closed.size());
            break;
        default:
            break;
        }
        return false;
    }

    /* Runs `client` on a thread and the application on this one, until the client is done and
     * `closes` connections have ended. */
    template <typename Client> void run(size_t closes, Client &&client) {
        std::atomic<bool> done{false};
        std::thread thread([&] {
            client();
            done = true;
            nk_wake_events();
        });
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
        while (!done || closed.size() < closes) {
            assert(std::chrono::steady_clock::now() < deadline);
            (void)nk_wait_events_timeout(0.01);
            if (!hold && !held.empty()) {
                for (auto &event : held) {
                    on_message(event);
                    nk_event_release(&event);
                }
                held.clear();
            }
            for (;;) {
                nk_event event{};
                event.struct_size = sizeof(event);
                assert(nk_poll_event(&event) == NK_OK);
                if (event.kind == NK_EVENT_NONE)
                    break;
                if (!on_event(event))
                    nk_event_release(&event);
            }
        }
        thread.join();
        assert(closed.size() == closes && open.empty());
    }
};

void test_ws_handshake_and_echo() {
    WsApp app;
    app.options.max_message_bytes = 4u << 20;
    app.run(2, [&] {
        WsClient ws(app.port);
        const std::string head = ws.upgrade(
            "/chat", "Sec-WebSocket-Protocol: chat.v1, chat.v2\r\nSec-WebSocket-Protocol: x\r\n");
        assert(head.find("HTTP/1.1 101 Switching Protocols\r\n") == 0);
        assert(head.find("\r\nUpgrade: websocket\r\n") != std::string::npos);
        assert(head.find("\r\nConnection: Upgrade\r\n") != std::string::npos);
        assert(head.find("\r\nSec-WebSocket-Accept: " + std::string(k_ws_test_accept) + "\r\n") !=
               std::string::npos);
        assert(head.find("\r\nSec-WebSocket-Protocol: chat.v2\r\n") != std::string::npos);
        assert(head.find("\r\nX-Extra: yes\r\n") != std::string::npos);
        assert(head.find("forged") == std::string::npos);

        // Each length encoding, whole and in one byte per write.
        for (const size_t size : {0u, 1u, 7u, 125u, 126u, 65535u, 65536u, 3000000u}) {
            std::string payload(size, '\0');
            for (size_t i = 0; i < size; ++i)
                payload[i] = static_cast<char>(i * 31 + (i >> 8));
            ws.send(ws_frame(0x82, payload));
            assert(ws.expect(0x82) == payload);
        }
        for (const char byte : ws_frame(0x81, "h\xc3\xa9llo"))
            ws.send({&byte, 1});
        assert(ws.expect(0x81) == "h\xc3\xa9llo");
        ws.send(ws_frame(0x88, ws_close_body(1000, "done")));
        assert(ws.expect(0x88) == ws_close_body(1000));
        ws.expect_end();

        // Frames in the same segment as the request, and a Close without a status.
        WsClient early(app.port);
        early.send(ws_upgrade_request("/echo") + ws_frame(0x81, "one") + ws_frame(0x81, "two") +
                   ws_frame(0x88, {}));
        const std::string early_head = recv_http_response(early.fd, early.carry, true);
        assert(early_head.find(" 101 ") != std::string::npos);
        assert(early_head.find("Sec-WebSocket-Protocol") == std::string::npos);
        // The echoes may come too late: the client closed.
        assert(early.fill(2));
        while (static_cast<uint8_t>(early.carry[0]) == 0x81)
            (void)early.expect(0x81);
        assert(early.expect(0x88).empty());
        early.expect_end();
    });
    assert(app.messages == 11);
    assert(app.closed[0].status == 1000 && app.closed[0].reason == "done");
    assert(app.closed[1].status == 1005 && app.closed[1].reason.empty());
    assert(app.closed[0].result == NK_OK && app.closed[1].result == NK_OK);
    std::printf("  [PASS] WebSocket handshake, subprotocol, echo and early frames\n");
}

void test_ws_refused_upgrades() {
    WsApp app;
    app.run(0, [&] {
        const std::string good = ws_upgrade_request("/echo");
        const auto with = [&](std::string_view from, std::string_view to) {
            std::string request = good;
            const size_t at = request.find(from);
            assert(at != std::string::npos);
            return request.replace(at, from.size(), to);
        };
        const std::string bad[] = {
            with("GET", "POST"),
            with("HTTP/1.1", "HTTP/1.0"),
            with("WebSocket\r\n", "h2c\r\n"),
            with("keep-alive, Upgrade", "keep-alive"),
            with("Version: 13", "Version: 8"),
            with("Sec-WebSocket-Version: 13\r\n", ""),
            with("dGhl", "dGh"),
            with("ZQ==", "ZR=="),
            with("dGhl", "dG*l"),
            with("Host: h\r\n", "Host: h\r\nSec-WebSocket-Key: AAAAAAAAAAAAAAAAAAAAAA==\r\n"),
        };
        WsClient ws(app.port);
        for (const std::string &request : bad) {
            // A refused upgrade leaves an HTTP connection that still works, but for HTTP/1.0's.
            if (request.find("HTTP/1.0") != std::string::npos) {
                WsClient old(app.port);
                old.send(request);
                assert(recv_http_response(old.fd, old.carry).find("refused") != std::string::npos);
                continue;
            }
            ws.send(request + "GET /plain HTTP/1.1\r\nHost: h\r\n\r\n");
            assert(recv_http_response(ws.fd, ws.carry).find("refused") != std::string::npos);
            assert(recv_http_response(ws.fd, ws.carry).find("plain") != std::string::npos);
        }
    });
    assert(app.refused == 10);
    std::printf("  [PASS] invalid WebSocket upgrades are refused and HTTP goes on\n");
}

void test_ws_fragments_and_control_frames() {
    WsApp app;
    app.run(1, [&] {
        WsClient ws(app.port);
        (void)ws.upgrade("/echo");
        // UTF-8 may be split anywhere between fragments, and Pings come in between.
        ws.send(ws_frame(0x01, "caf\xc3"));
        ws.send(ws_frame(0x89, "beat"));
        assert(ws.expect(0x8a) == "beat");
        ws.send(ws_frame(0x00, "\xa9 "));
        ws.send(ws_frame(0x8a, "unasked"));
        ws.send(ws_frame(0x00, ""));
        ws.send(ws_frame(0x80, "au lait"));
        assert(ws.expect(0x81) == "caf\xc3\xa9 au lait");

        const std::string part(70000, 'b');
        ws.send(ws_frame(0x02, part));
        ws.send(ws_frame(0x80, part));
        assert(ws.expect(0x82) == part + part);
        // An empty message in two fragments, and the largest Ping.
        ws.send(ws_frame(0x02, "") + ws_frame(0x80, "") + ws_frame(0x89, std::string(125, 'p')));
        bool message = false;
        for (int i = 0; i < 2; ++i) {
            assert(ws.fill(2));
            if (static_cast<uint8_t>(ws.carry[0]) == 0x82) {
                assert(ws.expect(0x82).empty());
                message = true;
            } else {
                assert(ws.expect(0x8a) == std::string(125, 'p'));
            }
        }
        assert(message);
        ws.send(ws_frame(0x88, ws_close_body(3000)));
        assert(ws.expect(0x88) == ws_close_body(3000));
    });
    assert(app.messages == 3 && app.closed[0].status == 3000);

    // The I/O thread answers Pings while the application does nothing.
    std::atomic<bool> upgraded{false};
    std::atomic<bool> answered{false};
    std::thread client([&] {
        WsClient ws(app.port);
        (void)ws.upgrade("/echo");
        upgraded = true;
        nk_wake_events();
        ws.send(ws_frame(0x89, "idle"));
        assert(ws.expect(0x8a) == "idle");
        answered = true;
        ws.send(ws_frame(0x88, ws_close_body(1000)));
        (void)ws.expect(0x88);
    });
    pump_until(upgraded, [&](const nk_event &event) {
        nk_event copy = event;
        (void)app.on_event(copy);
    });
    while (!answered)
        std::this_thread::yield();
    client.join();
    app.run(2, [] {});
    std::printf("  [PASS] WebSocket fragments, interleaved Pings, Pong without the application\n");
}

void test_ws_protocol_errors() {
    struct Case {
        std::string bytes;
        uint32_t status;
        nk_result result;
    };
    std::vector<Case> cases = {
        {ws_frame(0x81, "bare", false), 1002, NK_HTTP_ERROR_PROTOCOL},
        {ws_frame(0xc1, "rsv1"), 1002, NK_HTTP_ERROR_PROTOCOL},
        {ws_frame(0x83, "opcode"), 1002, NK_HTTP_ERROR_PROTOCOL},
        {ws_frame(0x8b, "opcode"), 1002, NK_HTTP_ERROR_PROTOCOL},
        {ws_frame(0x80, "nothing to continue"), 1002, NK_HTTP_ERROR_PROTOCOL},
        {ws_frame(0x01, "a") + ws_frame(0x81, "b"), 1002, NK_HTTP_ERROR_PROTOCOL},
        {ws_frame(0x09, "fragmented"), 1002, NK_HTTP_ERROR_PROTOCOL},
        {ws_frame(0x89, std::string(126, 'p')), 1002, NK_HTTP_ERROR_PROTOCOL},
        {ws_frame(0x88, "x"), 1002, NK_HTTP_ERROR_PROTOCOL},
        {ws_frame(0x88, ws_close_body(1005)), 1002, NK_HTTP_ERROR_PROTOCOL},
        {ws_frame(0x88, ws_close_body(1000, "\xff")), 1007, NK_HTTP_ERROR_PROTOCOL},
        {ws_frame(0x81, "\xc3\x28"), 1007, NK_HTTP_ERROR_PROTOCOL},
        {ws_frame(0x01, "\xed\xa0") + ws_frame(0x80, "\x80"), 1007, NK_HTTP_ERROR_PROTOCOL},
        // One whose header says enough, one whose fragments add up, and one the client goes on
        // sending: it must still read why.
        {ws_frame(0x82, std::string(1001, 'x')).substr(0, 8), 1009, NK_ERROR_PAYLOAD_TOO_LARGE},
        {ws_frame(0x02, std::string(600, 'x')) + ws_frame(0x80, std::string(600, 'x')), 1009,
         NK_ERROR_PAYLOAD_TOO_LARGE},
        {ws_frame(0x82, std::string(500000, 'x')), 1009, NK_ERROR_PAYLOAD_TOO_LARGE},
    };
    // A 64-bit length whose highest bit is set.
    cases.push_back(
        {std::string("\x82\xff\x80\0\0\0\0\0\0\0mask", 14), 1002, NK_HTTP_ERROR_PROTOCOL});
    WsApp app;
    app.options.max_message_bytes = 1000;
    app.run(cases.size(), [&] {
        int done = 0;
        for (const Case &c : cases) {
            WsClient ws(app.port);
            (void)ws.upgrade("/echo");
            ws.send(c.bytes);
            assert(ws.expect(0x88) == ws_close_body(c.status));
            ws.expect_end();
            close(ws.fd);
            ws.fd = -1;
            ++done;
            // The end of the client's stream ends the connection, not the timeout.
            while (app.closed_count < done)
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    });
    for (size_t i = 0; i < cases.size(); ++i)
        assert(app.closed[i].status == cases[i].status && app.closed[i].result == cases[i].result);
    assert(app.messages == 0);
    nk_http_server_info info{};
    info.struct_size = sizeof(info);
    assert(nk_http_server_info_get(app.server, &info) == NK_OK);
    assert(info.rejected_requests == cases.size() && info.active_connections == 0);
    std::printf("  [PASS] WebSocket protocol errors: 1002, 1007 and 1009\n");
}

void test_ws_closing() {
    WsApp app;
    app.run(4, [&] {
        // The application closes. What the client sends before it answers is dropped.
        WsClient ws(app.port);
        (void)ws.upgrade("/bye");
        assert(ws.expect(0x81) == "last");
        assert(ws.expect(0x89) == "p");
        assert(ws.expect(0x88) == ws_close_body(4001, "bye"));
        ws.send(ws_frame(0x81, "too late") + ws_frame(0x88, ws_close_body(4001)));
        ws.expect_end();

        // The client is gone without a Close, in the middle of a message.
        {
            WsClient lost(app.port);
            (void)lost.upgrade("/echo");
            lost.send(ws_frame(0x01, "half"));
            lost.send(std::string_view("\x80\xfe", 2));
            linger hard{1, 0};
            setsockopt(lost.fd, SOL_SOCKET, SO_LINGER, &hard, sizeof(hard));
        }
        // The application aborts. The 101 response is not sure to arrive.
        WsClient aborted(app.port);
        aborted.send(ws_upgrade_request("/abort"));
        while (aborted.fill(aborted.carry.size() + 1)) {
        }
        while (app.closed_count < 3)
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        // A client that never answers the Close.
        WsClient silent(app.port);
        (void)silent.upgrade("/bye");
        const auto start = std::chrono::steady_clock::now();
        timeval wait{8, 0};
        setsockopt(silent.fd, SOL_SOCKET, SO_RCVTIMEO, &wait, sizeof(wait));
        while (silent.fill(silent.carry.size() + 1)) {
        }
        const auto waited = std::chrono::steady_clock::now() - start;
        assert(waited > std::chrono::seconds(4) && waited < std::chrono::seconds(7));
    });
    assert(app.messages == 0);
    assert(app.closed[0].status == 4001 && app.closed[0].result == NK_OK);
    for (size_t i = 1; i < 4; ++i)
        assert(app.closed[i].status == 1006 && app.closed[i].reason.empty());
    std::vector<nk_result> results = {app.closed[1].result, app.closed[2].result};
    std::sort(results.begin(), results.end());
    std::vector<nk_result> expected = {NK_HTTP_ERROR_CONNECTION, NK_HTTP_ERROR_CANCELED};
    std::sort(expected.begin(), expected.end());
    assert(results == expected && app.closed[3].result == NK_HTTP_ERROR_TIMEOUT);

    // A server that is destroyed tells its clients.
    std::atomic<bool> upgraded{false};
    std::thread client([&] {
        WsClient ws(app.port);
        (void)ws.upgrade("/echo");
        upgraded = true;
        assert(ws.expect(0x88) == ws_close_body(1001));
        ws.expect_end();
    });
    pump_until(upgraded, [&](const nk_event &event) {
        nk_event copy = event;
        (void)app.on_event(copy);
    });
    assert(nk_http_server_destroy(app.server) == NK_OK);
    app.server = NK_INVALID_HANDLE;
    client.join();
    app.run(5, [] {});
    assert(app.closed[4].result == NK_HTTP_ERROR_CANCELED);
    std::printf(
        "  [PASS] WebSocket closing: by server, by loss, by abort, by timeout, going away\n");
}

void test_ws_backpressure() {
    WsApp app;
    app.options.write_high_water_bytes = 65536;
    app.options.receive_high_water_bytes = 65536;
    app.run(1, [&] {
        // The application sends faster than the client reads.
        WsClient ws(app.port);
        (void)ws.upgrade("/flood");
        // The kernel's buffers fill up, and then the application gets no further.
        for (int before = -1; before != app.flood_sends;) {
            before = app.flood_sends;
            std::this_thread::sleep_for(std::chrono::milliseconds(200));
        }
        // Pings meanwhile are answered once, for the latest.
        for (int i = 0; i < 100; ++i)
            ws.send(ws_frame(0x89, std::to_string(i)));
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        app.stop_flood = true;
        int blocks = 0;
        std::string last_pong;
        int pongs = 0;
        while (ws.fill(2) && static_cast<uint8_t>(ws.carry[0]) != 0x88) {
            if (static_cast<uint8_t>(ws.carry[0]) == 0x8a) {
                last_pong = ws.expect(0x8a);
                ++pongs;
                continue;
            }
            assert(ws.expect(0x82) == std::string(32768, 'f'));
            ++blocks;
        }
        assert(blocks > 2 && last_pong == "99" && pongs < 100);
        assert(ws.expect(0x88) == ws_close_body(1000));
        ws.send(ws_frame(0x88, ws_close_body(1000)));
        ws.expect_end();
    });
    assert(app.drains > 0);

    // The client sends faster than the application takes: the server stops reading its socket.
    app.hold = true;
    app.messages = 0;
    constexpr int k_messages = 3000;
    app.run(2, [&] {
        WsClient ws(app.port);
        (void)ws.upgrade("/echo");
        const std::string frame = ws_frame(0x82, std::string(10000, 'i'));
        std::thread sender([&] {
            for (int i = 0; i < k_messages; ++i)
                ws.send(frame);
        });
        std::this_thread::sleep_for(std::chrono::milliseconds(300));
        app.hold = false;
        nk_wake_events();
        for (int i = 0; i < k_messages; ++i)
            assert(ws.expect(0x82).size() == 10000);
        sender.join();
        ws.send(ws_frame(0x88, ws_close_body(1000)));
        (void)ws.expect(0x88);
    });
    assert(app.messages == k_messages);
    std::printf("  [PASS] WebSocket backpressure in both directions\n");
}

/* What the held application above can have been given at most. */
void test_ws_receive_limit() {
    WsApp app;
    app.options.receive_high_water_bytes = 65536;
    app.hold = true;
    app.run(1, [&] {
        WsClient ws(app.port);
        (void)ws.upgrade("/echo");
        // Empty messages count too. The kernel's buffers take the rest.
        std::string frames;
        for (int i = 0; i < 10000; ++i)
            frames += ws_frame(0x82, {});
        ws.send(frames);
        while (app.held_count < 1024)
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        const size_t held = app.held_count.load();
        assert(held <= 1024 + 32768 / 6 + 1);
        // The client closes unseen, behind messages that are not read yet.
        ws.send(ws_frame(0x88, ws_close_body(1000)));
        app.hold = false;
        nk_wake_events();
        for (int i = 0; i < 10000 && ws.fill(2) && static_cast<uint8_t>(ws.carry[0]) == 0x82; ++i)
            assert(ws.expect(0x82).empty());
        (void)ws.expect(0x88);
    });
    assert(app.messages == 10000);
    std::printf("  [PASS] WebSocket receive limit counts empty messages\n");
}

void test_ws_keepalive_pings() {
    WsApp app;
    app.options.ping_interval_ms = 100;
    app.run(1, [&] {
        WsClient ws(app.port);
        (void)ws.upgrade("/echo");
        for (int i = 0; i < 3; ++i) {
            assert(ws.expect(0x89).empty());
            ws.send(ws_frame(0x8a, {}));
        }
        // Without an answer the connection ends.
        assert(ws.expect(0x89).empty());
        ws.expect_end();
    });
    assert(app.closed[0].status == 1006 && app.closed[0].result == NK_HTTP_ERROR_TIMEOUT);
    std::printf("  [PASS] WebSocket keep-alive Pings find a silent client\n");
}

/* A full event queue refuses events, but none that carry messages. */
void test_ws_small_event_queue() {
    WsApp app;
    app.run(1, [&] {
        WsClient ws(app.port);
        (void)ws.upgrade("/echo");
        std::string frames;
        for (int i = 0; i < 1000; ++i)
            frames += ws_frame(0x81, std::to_string(i));
        ws.send(frames);
        for (int i = 0; i < 1000; ++i)
            assert(ws.expect(0x81) == std::to_string(i));
        ws.send(ws_frame(0x88, ws_close_body(1000)));
        (void)ws.expect(0x88);
    });
    assert(app.messages == 1000);
    std::printf("  [PASS] WebSocket messages survive a small event queue, in order\n");
}

int main() {
    nk_init_options init{};
    init.struct_size = sizeof(init);
    init.api_version = NK_API_VERSION;
    init.event_queue_capacity = 4096;
    assert(nk_init(&init) == NK_OK);
    assert((nk_get_capabilities() & NK_CAP_HTTP_SERVER) != 0);

    std::printf("Running nk_http_server contract tests...\n");
    test_basic_keepalive_and_pipelining();
    test_streamed_upload_backpressure();
    test_sse_and_write_backpressure();
    test_file_response_and_range();
    test_file_sendfile_edge_cases();
    test_sendfile_releases_dup_fd_on_idle_keepalive();
    test_limits_and_malformed_isolation();
    test_request_handles_are_recycled();
    test_headers_partial_writes_and_early_answers();
    test_idle_deadline();
    test_reuse_port();
    test_header_table_layout();
    test_ws_handshake_and_echo();
    test_ws_refused_upgrades();
    test_ws_fragments_and_control_frames();
    test_ws_protocol_errors();
    test_ws_closing();
    test_ws_backpressure();
    test_ws_receive_limit();
    test_ws_keepalive_pings();

    nk_shutdown();

    init.event_queue_capacity = 8;
    assert(nk_init(&init) == NK_OK);
    test_ws_small_event_queue();
    nk_shutdown();

    // Verify clean re-initialization across generations.
    init.event_queue_capacity = 4096;
    assert(nk_init(&init) == NK_OK);
    nk_http_server_options opts{};
    opts.struct_size = sizeof(opts);
    opts.port = 0;
    nk_http_server s = NK_INVALID_HANDLE;
    assert(nk_http_server_create(&opts, &s) == NK_OK);
    // Let nk_shutdown() cleanly tear down an active server without explicit destroy.
    nk_shutdown();

    std::printf("All nk_http_server contract tests passed!\n");
    return 0;
}
