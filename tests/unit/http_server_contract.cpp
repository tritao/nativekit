#include "nativekit.h"
#include "nativekit_http_server.h"
#include "nativekit_time.h"
#include "nativekit_window.h"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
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
        "  [PASS] zero-copy uv_fs_sendfile full, Range 206, suffix Range, 416, HEAD, 404\n");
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
    test_limits_and_malformed_isolation();
    test_request_handles_are_recycled();
    test_headers_partial_writes_and_early_answers();
    test_idle_deadline();
    test_reuse_port();
    test_header_table_layout();

    nk_shutdown();

    // Verify clean re-initialization across generations.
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
