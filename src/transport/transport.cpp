#if defined(_WIN32) && !defined(NOMINMAX)
#define NOMINMAX
#endif

#include "nativekit_transport.h"

#include "core/boundary.hpp"
#include "core/event_queue.hpp"
#include "core/error.hpp"
#include "core/handle_registry.hpp"
#include "core/runtime.hpp"
#include "core/resource_events.hpp"
#include "core/thread_name.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdlib>
#include <cstdint>
#include <cctype>
#include <cstring>
#include <deque>
#include <limits>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#if defined(__EMSCRIPTEN__)
#include "transport_web.cpp"

#else

#include "transport/secure_websocket.hpp"

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <bcrypt.h>
#else
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/un.h>
#include <netinet/tcp.h>
#if defined(__linux__) && !defined(__ANDROID__)
#include <sys/syscall.h>
#endif
#include <unistd.h>
#endif

namespace {

using clock_type = std::chrono::steady_clock;

#if defined(_WIN32)
using socket_type = SOCKET;
using socket_length_type = int;
using pipe_type = HANDLE;
constexpr socket_type invalid_socket = INVALID_SOCKET;
const pipe_type invalid_pipe = INVALID_HANDLE_VALUE;
constexpr int send_flags = 0;
#else
using socket_type = int;
using socket_length_type = socklen_t;
constexpr socket_type invalid_socket = -1;
#if defined(MSG_NOSIGNAL)
constexpr int send_flags = MSG_NOSIGNAL;
#else
constexpr int send_flags = 0;
#endif
#endif

constexpr std::size_t max_option_string = 4096;
constexpr std::size_t max_http_header = 64u * 1024u;
constexpr std::size_t max_message = 16u * 1024u * 1024u;
constexpr std::size_t read_chunk = 16u * 1024u;
#if defined(_WIN32)
/** Largest single write to a local pipe: well under its 64 KiB buffer (see write_socket). */
constexpr std::size_t local_pipe_write_chunk = 16u * 1024u;
#endif
constexpr std::size_t max_udp_datagram = 64u * 1024u;
constexpr uint64_t default_buffer_size = 4u * 1024u * 1024u;
constexpr uint32_t default_timeout_ms = 5000;
constexpr uint32_t default_backlog = 16;
constexpr char websocket_guid[] = "258EAFA5-E914-47DA-95CA-C5AB0DC85B11";
constexpr auto ws_keepalive_idle = std::chrono::seconds(45);
constexpr auto ws_keepalive_pong_timeout = std::chrono::seconds(15);

struct ActiveTransportWorkers {
    std::mutex mutex;
    std::condition_variable cv;
    std::size_t count = 0;
};

ActiveTransportWorkers &active_workers() noexcept {
    // Intentionally immortal: a detached worker that outlives shutdown()'s bounded wait may
    // still decrement the counter during process exit after namespace-scope statics are gone.
    static auto &workers = *new ActiveTransportWorkers();
    return workers;
}

#if defined(NK_SECURE_WEBSOCKET_MESSAGES)
int64_t steady_now_ms() noexcept {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               clock_type::now().time_since_epoch())
        .count();
}
#endif

/** Fills `out` with cryptographically strong random bytes from the OS CSPRNG. */
bool fill_random_bytes(uint8_t *out, std::size_t size) noexcept {
    if (size == 0)
        return true;
#if defined(_WIN32)
    return BCryptGenRandom(nullptr, out, static_cast<ULONG>(size),
                           BCRYPT_USE_SYSTEM_PREFERRED_RNG) == 0;
#elif defined(__APPLE__) || defined(__ANDROID__) || defined(__FreeBSD__) || \
      defined(__OpenBSD__) || defined(__NetBSD__)
    arc4random_buf(out, size);
    return true;
#else
    std::size_t offset = 0;
#if defined(__linux__) && defined(SYS_getrandom)
    while (offset < size) {
        const long got = ::syscall(SYS_getrandom, out + offset, size - offset, 0);
        if (got > 0) {
            offset += static_cast<std::size_t>(got);
            continue;
        }
        if (got < 0 && errno == EINTR)
            continue;
        break;
    }
    if (offset == size)
        return true;
#endif
    const int fd = ::open("/dev/urandom", O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        return false;
    while (offset < size) {
        const ssize_t got = ::read(fd, out + offset, size - offset);
        if (got > 0) {
            offset += static_cast<std::size_t>(got);
            continue;
        }
        if (got < 0 && errno == EINTR)
            continue;
        ::close(fd);
        return false;
    }
    ::close(fd);
    return true;
#endif
}

struct TransportOptions {
    nk_transport_kind kind = NK_TRANSPORT_TCP;
    nk_transport_flags flags = 0;
    std::string host;
    uint16_t port = 0;
    std::string path;
    uint32_t timeout_ms = default_timeout_ms;
    uint32_t backlog = default_backlog;
    uint64_t receive_buffer_size = default_buffer_size;
    uint64_t send_buffer_size = default_buffer_size;
    std::string subprotocols;
};

/** Names a transport worker's thread "<prefix>.<kind> <endpoint>", with a local endpoint's last
 * path component. */
void name_transport_thread(const char *prefix, const TransportOptions &options) noexcept {
    const char *kind = options.kind == NK_TRANSPORT_UDP         ? "udp"
                       : options.kind == NK_TRANSPORT_WEBSOCKET ? "ws"
                       : options.kind == NK_TRANSPORT_LOCAL     ? "local"
                                                                : "tcp";
    if (!options.path.empty()) {
        const auto slash = options.path.find_last_of("/\\");
        const char *path = options.path.c_str() + (slash == std::string::npos ? 0 : slash + 1);
        nk::core::name_current_thread_format("%s.%s %s", prefix, kind, path);
    } else {
        nk::core::name_current_thread_format("%s.%s %s:%u", prefix, kind, options.host.c_str(),
                                             static_cast<unsigned>(options.port));
    }
}

nk_result fail(nk_result result, const char *message) noexcept {
    nk::core::set_error(message);
    return result;
}

bool copy_string(const char *value, std::string &out, bool nullable = true) {
    if (!value) {
        if (nullable) {
            out.clear();
            return true;
        }
        return false;
    }
    std::size_t length = 0;
    while (length < max_option_string && value[length] != '\0')
        ++length;
    if (length == max_option_string)
        return false;
    out.assign(value, length);
    return true;
}

bool valid_kind(nk_transport_kind kind) {
    return kind == NK_TRANSPORT_TCP || kind == NK_TRANSPORT_UDP || kind == NK_TRANSPORT_WEBSOCKET ||
           kind == NK_TRANSPORT_LOCAL;
}

bool valid_subprotocols(std::string_view value) {
    if (value.empty())
        return true;
    bool token_has_character = false;
    for (const unsigned char character : value) {
        if (character == ',') {
            if (!token_has_character)
                return false;
            token_has_character = false;
            continue;
        }
        if (character <= 0x20 || character >= 0x7f || character == '(' || character == ')' ||
            character == '<' || character == '>' || character == '@' || character == ',' ||
            character == ';' || character == ':' || character == '\\' || character == '"' ||
            character == '/' || character == '[' || character == ']' || character == '?' ||
            character == '=' || character == '{' || character == '}')
            return false;
        token_has_character = true;
    }
    return token_has_character;
}

bool copy_options(const nk_transport_options *input, TransportOptions &output, bool listening) {
    if (!input || input->struct_size < NK_TRANSPORT_OPTIONS_V1_SIZE || !valid_kind(input->kind) ||
        (input->struct_size != NK_TRANSPORT_OPTIONS_V1_SIZE &&
         input->struct_size < sizeof(*input)) ||
        (input->flags & ~(NK_TRANSPORT_REUSE_ADDRESS | NK_TRANSPORT_NO_DELAY | NK_TRANSPORT_SECURE |
                          NK_TRANSPORT_MESSAGES | NK_TRANSPORT_TEXT)) != 0 ||
        input->reserved0 != 0 || input->reserved[0] != 0 || input->reserved[1] != 0)
        return false;
    if (!copy_string(input->host, output.host) || !copy_string(input->path, output.path))
        return false;
    if (input->struct_size >= sizeof(*input)) {
        if (input->reserved2[0] != 0 || input->reserved2[1] != 0 ||
            !copy_string(input->subprotocols, output.subprotocols) ||
            !valid_subprotocols(output.subprotocols))
            return false;
    }
    if ((input->flags & NK_TRANSPORT_SECURE) != 0 && input->kind != NK_TRANSPORT_WEBSOCKET)
        return false;
    if ((input->flags & (NK_TRANSPORT_MESSAGES | NK_TRANSPORT_TEXT)) &&
        input->kind != NK_TRANSPORT_WEBSOCKET)
        return false;
    if ((input->flags & NK_TRANSPORT_TEXT) && !(input->flags & NK_TRANSPORT_MESSAGES))
        return false;
    if (!output.subprotocols.empty() && input->kind != NK_TRANSPORT_WEBSOCKET)
        return false;
    if (input->kind == NK_TRANSPORT_LOCAL) {
#if defined(_WIN32)
        constexpr std::string_view prefix = R"(\\.\pipe\)";
        if (output.path.size() <= prefix.size() || output.path.size() > 240 ||
            output.path.compare(0, prefix.size(), prefix) != 0)
            return false;
        for (std::size_t index = prefix.size(); index < output.path.size(); ++index) {
            const unsigned char character = static_cast<unsigned char>(output.path[index]);
            if (!((character >= 'a' && character <= 'z') ||
                  (character >= 'A' && character <= 'Z') ||
                  (character >= '0' && character <= '9') || character == '-' || character == '_' ||
                  character == '.'))
                return false;
        }
#else
        if (output.path.empty() || output.path.size() >= sizeof(sockaddr_un::sun_path))
            return false;
#endif
    } else if (listening && !output.host.empty() && output.host.size() >= max_option_string) {
        return false;
    }
    if (input->kind == NK_TRANSPORT_WEBSOCKET) {
        if (output.path.empty())
            output.path = "/";
        if (output.path.front() != '/')
            output.path.insert(output.path.begin(), '/');
    } else if (input->kind != NK_TRANSPORT_LOCAL && !output.path.empty()) {
        return false;
    }
    output.kind = input->kind;
    output.flags = input->flags;
    output.port = input->port;
    output.timeout_ms = input->timeout_ms == 0 ? default_timeout_ms : input->timeout_ms;
    output.backlog = input->backlog == 0 ? default_backlog : input->backlog;
    output.receive_buffer_size =
        input->receive_buffer_size == 0 ? default_buffer_size : input->receive_buffer_size;
    output.send_buffer_size =
        input->send_buffer_size == 0 ? default_buffer_size : input->send_buffer_size;
    if (output.receive_buffer_size > max_message * 64u ||
        output.send_buffer_size > max_message * 64u)
        return false;
    if (!listening && output.kind != NK_TRANSPORT_LOCAL && output.host.empty())
        return false;
    if (!listening && (output.flags & NK_TRANSPORT_SECURE) != 0 && output.port == 0)
        output.port = 443;
    return true;
}

nk::transport::SecureEndpoint secure_endpoint(const TransportOptions &options) {
    nk::transport::SecureEndpoint endpoint;
    endpoint.host = options.host;
    endpoint.port = options.port;
    endpoint.path = options.path;
    endpoint.subprotocols = options.subprotocols;
    endpoint.timeout_ms = options.timeout_ms;
    return endpoint;
}

#if defined(_WIN32)
std::once_flag socket_start_once;
int socket_start_result = 0;
void initialize_sockets() {
    std::call_once(socket_start_once, [] {
        WSADATA data{};
        socket_start_result = WSAStartup(MAKEWORD(2, 2), &data);
    });
}
#else
void initialize_sockets() {}
#endif

int socket_error() noexcept {
#if defined(_WIN32)
    return WSAGetLastError();
#else
    return errno;
#endif
}

bool socket_would_block(int error) noexcept {
#if defined(_WIN32)
    return error == WSAEWOULDBLOCK || error == WSAEINPROGRESS || error == WSAEALREADY;
#else
    return error == EAGAIN || error == EWOULDBLOCK || error == EINPROGRESS || error == EALREADY;
#endif
}

bool socket_interrupted(int error) noexcept {
#if defined(_WIN32)
    return error == WSAEINTR;
#else
    return error == EINTR;
#endif
}

void close_socket(socket_type socket) noexcept {
    if (socket == invalid_socket)
        return;
#if defined(_WIN32)
    closesocket(socket);
#else
    close(socket);
#endif
}

#if defined(_WIN32)
void close_pipe(pipe_type pipe) noexcept {
    if (pipe != invalid_pipe)
        CloseHandle(pipe);
}

bool utf8_to_wide(std::string_view value, std::wstring &out) {
    if (value.empty()) {
        out.clear();
        return true;
    }
    const int count = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, value.data(),
                                          static_cast<int>(value.size()), nullptr, 0);
    if (count <= 0)
        return false;
    out.resize(static_cast<std::size_t>(count));
    return MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, value.data(),
                               static_cast<int>(value.size()), out.data(), count) == count;
}

struct CurrentUserPipeSecurity {
    std::vector<uint8_t> token_user;
    std::vector<uint8_t> acl_storage;
    SECURITY_DESCRIPTOR descriptor{};
    SECURITY_ATTRIBUTES attributes{};

    bool initialize() {
        HANDLE token = nullptr;
        if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token))
            return false;
        DWORD needed = 0;
        GetTokenInformation(token, TokenUser, nullptr, 0, &needed);
        if (needed == 0) {
            CloseHandle(token);
            return false;
        }
        token_user.resize(needed);
        const bool read_user =
            GetTokenInformation(token, TokenUser, token_user.data(), needed, &needed) != 0;
        CloseHandle(token);
        if (!read_user)
            return false;
        const auto *user = reinterpret_cast<const TOKEN_USER *>(token_user.data());
        const DWORD acl_size =
            sizeof(ACL) + GetLengthSid(user->User.Sid) + sizeof(ACCESS_ALLOWED_ACE);
        acl_storage.resize(acl_size);
        auto *acl = reinterpret_cast<ACL *>(acl_storage.data());
        if (!InitializeAcl(acl, acl_size, ACL_REVISION) ||
            !AddAccessAllowedAce(acl, ACL_REVISION, GENERIC_ALL, user->User.Sid) ||
            !InitializeSecurityDescriptor(&descriptor, SECURITY_DESCRIPTOR_REVISION) ||
            !SetSecurityDescriptorDacl(&descriptor, TRUE, acl, FALSE))
            return false;
        attributes.nLength = sizeof(attributes);
        attributes.lpSecurityDescriptor = &descriptor;
        attributes.bInheritHandle = FALSE;
        return true;
    }
};

/**
 * The listener's first instance is created with FILE_FLAG_FIRST_PIPE_INSTANCE, so listening
 * fails when another process already holds the name instead of sharing it with a squatter.
 */
pipe_type create_local_pipe(const std::string &path, bool first = false) {
    std::wstring wide_path;
    if (!utf8_to_wide(path, wide_path))
        return invalid_pipe;
    CurrentUserPipeSecurity security;
    if (!security.initialize())
        return invalid_pipe;
    // Overlapped: the transport's worker sleeps on its reads, writes and wake event instead of
    // polling the pipe (TransportResource::pump_local_pipe).
    return CreateNamedPipeW(
        wide_path.c_str(),
        PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED | (first ? FILE_FLAG_FIRST_PIPE_INSTANCE : 0),
        PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS,
        PIPE_UNLIMITED_INSTANCES, 65536, 65536, 0, &security.attributes);
}

/** True when the process runs as the same user as this process. */
bool process_is_current_user(DWORD process_id) noexcept {
    HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, process_id);
    if (!process)
        return false;
    HANDLE token = nullptr;
    const bool opened = OpenProcessToken(process, TOKEN_QUERY, &token) != 0;
    CloseHandle(process);
    if (!opened)
        return false;
    HANDLE own = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &own)) {
        CloseHandle(token);
        return false;
    }
    auto read_user = [](HANDLE source, std::vector<uint8_t> &storage) -> PSID {
        DWORD needed = 0;
        GetTokenInformation(source, TokenUser, nullptr, 0, &needed);
        if (needed == 0)
            return nullptr;
        storage.resize(needed);
        if (!GetTokenInformation(source, TokenUser, storage.data(), needed, &needed))
            return nullptr;
        return reinterpret_cast<const TOKEN_USER *>(storage.data())->User.Sid;
    };
    std::vector<uint8_t> peer_storage, own_storage;
    const PSID peer = read_user(token, peer_storage);
    const PSID self = read_user(own, own_storage);
    CloseHandle(token);
    CloseHandle(own);
    return peer && self && EqualSid(peer, self);
}

nk_result connect_local_pipe(const TransportOptions &options, pipe_type &out_pipe,
                             uint64_t &out_peer_process, const std::atomic<bool> &stopping) {
    std::wstring path;
    if (!utf8_to_wide(options.path, path))
        return NK_ERROR_INVALID_ARGUMENT;
    const auto deadline = clock_type::now() + std::chrono::milliseconds(options.timeout_ms);
    for (;;) {
        if (stopping.load(std::memory_order_acquire))
            return NK_TRANSPORT_ERROR_CANCELED;
        const auto remaining =
            std::chrono::duration_cast<std::chrono::milliseconds>(deadline - clock_type::now())
                .count();
        if (remaining < 0)
            return NK_TRANSPORT_ERROR_TIMEOUT;
        const DWORD wait_ms = static_cast<DWORD>(std::min<int64_t>(remaining, 100));
        if (!WaitNamedPipeW(path.c_str(), wait_ms)) {
            const DWORD error = GetLastError();
            if (error == ERROR_FILE_NOT_FOUND || error == ERROR_PIPE_BUSY ||
                error == ERROR_SEM_TIMEOUT) {
                if (clock_type::now() >= deadline)
                    return NK_TRANSPORT_ERROR_TIMEOUT;
                continue;
            }
            return NK_TRANSPORT_ERROR_CONNECTION;
        }
        HANDLE pipe = CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr,
                                  OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OVERLAPPED,
                                  nullptr);
        if (pipe == INVALID_HANDLE_VALUE) {
            const DWORD error = GetLastError();
            if (error == ERROR_PIPE_BUSY || error == ERROR_FILE_NOT_FOUND)
                continue;
            return error == ERROR_ACCESS_DENIED ? NK_ERROR_PERMISSION_DENIED
                                                : NK_TRANSPORT_ERROR_CONNECTION;
        }
        // A pipe name is predictable; only a server running as this user is trusted.
        ULONG server_process = 0;
        if (!GetNamedPipeServerProcessId(pipe, &server_process) ||
            !process_is_current_user(server_process)) {
            CloseHandle(pipe);
            return NK_ERROR_PERMISSION_DENIED;
        }
        out_peer_process = server_process;
        DWORD mode = PIPE_READMODE_BYTE | PIPE_WAIT;
        if (!SetNamedPipeHandleState(pipe, &mode, nullptr, nullptr)) {
            CloseHandle(pipe);
            return NK_TRANSPORT_ERROR_CONNECTION;
        }
        SetHandleInformation(pipe, HANDLE_FLAG_INHERIT, 0);
        out_pipe = pipe;
        return NK_OK;
    }
}

#endif

void shutdown_socket(socket_type socket) noexcept {
    if (socket == invalid_socket)
        return;
#if defined(_WIN32)
    shutdown(socket, SD_BOTH);
#else
    shutdown(socket, SHUT_RDWR);
#endif
}

bool set_nonblocking(socket_type socket) noexcept {
#if defined(_WIN32)
    u_long value = 1;
    return ioctlsocket(socket, FIONBIO, &value) == 0;
#else
    const int flags = fcntl(socket, F_GETFL, 0);
    return flags >= 0 && fcntl(socket, F_SETFL, flags | O_NONBLOCK) == 0;
#endif
}

bool set_no_delay(socket_type socket) noexcept {
    int value = 1;
    return setsockopt(socket, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char *>(&value),
                      sizeof(value)) == 0;
}

// A private readable endpoint lets producers interrupt the same wait as socket IO.
// Full wake buffers already represent a pending wake; notifications need no allocation.
class SocketWakeup {
  public:
    ~SocketWakeup() {
        close_socket(endpoints_[0]);
        close_socket(endpoints_[1]);
    }
    SocketWakeup() = default;
    SocketWakeup(const SocketWakeup &) = delete;
    SocketWakeup &operator=(const SocketWakeup &) = delete;

    bool initialize() noexcept {
#if defined(_WIN32)
        initialize_sockets();
        if (socket_start_result != 0)
            return false;
        sockaddr_in addresses[2]{};
        for (int index = 0; index != 2; ++index) {
            endpoints_[index] = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
            addresses[index].sin_family = AF_INET;
            addresses[index].sin_addr.s_addr = htonl(INADDR_LOOPBACK);
            int length = sizeof(addresses[index]);
            if (endpoints_[index] == invalid_socket ||
                ::bind(endpoints_[index], reinterpret_cast<sockaddr *>(&addresses[index]),
                       length) != 0 ||
                getsockname(endpoints_[index], reinterpret_cast<sockaddr *>(&addresses[index]),
                            &length) != 0 ||
                !SetHandleInformation(reinterpret_cast<HANDLE>(endpoints_[index]),
                                      HANDLE_FLAG_INHERIT, 0))
                return false;
        }
        for (int index = 0; index != 2; ++index)
            if (::connect(endpoints_[index], reinterpret_cast<sockaddr *>(&addresses[1 - index]),
                          sizeof(addresses[0])) != 0)
                return false;
#else
        int flags = SOCK_STREAM;
#if defined(SOCK_CLOEXEC)
        flags |= SOCK_CLOEXEC;
#endif
        if (::socketpair(AF_UNIX, flags, 0, endpoints_) != 0)
            return false;
        for (auto endpoint : endpoints_)
            if (fcntl(endpoint, F_SETFD, FD_CLOEXEC) != 0)
                return false;
#endif
        return set_nonblocking(endpoints_[0]) && set_nonblocking(endpoints_[1]);
    }
    socket_type reader() const noexcept { return endpoints_[0]; }
    void notify() noexcept {
        if (endpoints_[1] == invalid_socket || pending_.exchange(true))
            return;
        const char byte = 1;
        decltype(::send(endpoints_[1], &byte, 1, send_flags)) sent;
        do {
            sent = ::send(endpoints_[1], &byte, 1, send_flags);
        } while (sent < 0 && socket_interrupted(socket_error()));
        if (sent < 0 && !socket_would_block(socket_error()))
            pending_.store(false);
    }
    void drain() noexcept {
        char bytes[4096];
        while (::recv(endpoints_[0], bytes, sizeof(bytes), 0) < 0 &&
               socket_interrupted(socket_error())) {
        }
        // The worker rechecks the output queue after draining. A producer that
        // coalesced its notification before this reset is observed there.
        pending_.store(false);
    }

  private:
    socket_type endpoints_[2]{invalid_socket, invalid_socket};
    std::atomic<bool> pending_{false};
};

int wait_socket(socket_type socket, bool readable, bool writable, uint32_t timeout_ms,
                socket_type wakeup = invalid_socket) noexcept {
    if (socket == invalid_socket)
        return -1;
    const bool poll_socket = readable || writable;
#if defined(_WIN32)
    if (!poll_socket && wakeup == invalid_socket) {
        Sleep(timeout_ms);
        return 0;
    }
    fd_set read_set{};
    fd_set write_set{};
    fd_set error_set{};
    FD_ZERO(&read_set);
    if (readable) {
        FD_SET(socket, &read_set);
    }
    if (wakeup != invalid_socket)
        FD_SET(wakeup, &read_set);
    if (writable) {
        FD_ZERO(&write_set);
        FD_SET(socket, &write_set);
    }
    if (poll_socket) {
        FD_ZERO(&error_set);
        FD_SET(socket, &error_set);
    }
    timeval timeout{};
    timeout.tv_sec = static_cast<long>(timeout_ms / 1000u);
    timeout.tv_usec = static_cast<long>((timeout_ms % 1000u) * 1000u);
    const int result = ::select(0, readable || wakeup != invalid_socket ? &read_set : nullptr,
                                writable ? &write_set : nullptr,
                                poll_socket ? &error_set : nullptr, &timeout);
    if (result <= 0)
        return result;
    int ready = 0;
    if (poll_socket && ((readable && FD_ISSET(socket, &read_set)) || FD_ISSET(socket, &error_set)))
        ready |= 1;
    if (poll_socket && ((writable && FD_ISSET(socket, &write_set)) || FD_ISSET(socket, &error_set)))
        ready |= 2;
    if (wakeup != invalid_socket && FD_ISSET(wakeup, &read_set))
        ready |= 4;
    return ready;
#else
    pollfd descriptors[2]{};
    nfds_t count = 0;
    int socket_index = -1;
    int wakeup_index = -1;
    if (poll_socket) {
        socket_index = static_cast<int>(count);
        descriptors[count].fd = socket;
        descriptors[count].events =
            static_cast<short>((readable ? POLLIN : 0) | (writable ? POLLOUT : 0));
        ++count;
    }
    if (wakeup != invalid_socket) {
        wakeup_index = static_cast<int>(count);
        descriptors[count].fd = wakeup;
        descriptors[count].events = POLLIN;
        ++count;
    }
    const auto timeout = timeout_ms > static_cast<uint32_t>(std::numeric_limits<int>::max())
                             ? std::numeric_limits<int>::max()
                             : static_cast<int>(timeout_ms);
    if (count == 0)
        return poll(nullptr, 0, timeout);
    const int result = poll(descriptors, count, timeout);
    if (result <= 0)
        return result;
    int ready = 0;
    if (socket_index >= 0) {
        if ((descriptors[socket_index].revents & (POLLIN | POLLERR | POLLHUP)) != 0)
            ready |= 1;
        if ((descriptors[socket_index].revents & (POLLOUT | POLLERR)) != 0)
            ready |= 2;
    }
    if (wakeup_index >= 0 && (descriptors[wakeup_index].revents & POLLIN) != 0)
        ready |= 4;
    return ready;
#endif
}

nk_result map_connect_error(int error) noexcept {
#if defined(_WIN32)
    if (error == WSAETIMEDOUT)
#else
    if (error == ETIMEDOUT)
#endif
        return NK_TRANSPORT_ERROR_TIMEOUT;
    return NK_TRANSPORT_ERROR_CONNECTION;
}

nk_result map_bind_error(int error) noexcept {
#if defined(_WIN32)
    if (error == WSAEADDRINUSE)
#else
    if (error == EADDRINUSE)
#endif
        return NK_TRANSPORT_ERROR_ADDRESS_IN_USE;
    return NK_TRANSPORT_ERROR_CONNECTION;
}

bool checked_add(std::size_t first, std::size_t second, std::size_t &result) {
    if (second > std::numeric_limits<std::size_t>::max() - first)
        return false;
    result = first + second;
    return true;
}

/* Small self-contained SHA-1 implementation used only for RFC 6455's
 * Sec-WebSocket-Accept value. */
class Sha1 {
  public:
    void update(const uint8_t *data, std::size_t size) {
        while (size != 0) {
            const auto amount = std::min(size, block_.size() - used_);
            std::memcpy(block_.data() + used_, data, amount);
            used_ += amount;
            data += amount;
            size -= amount;
            total_ += amount;
            if (used_ == block_.size()) {
                transform(block_.data());
                used_ = 0;
            }
        }
    }

    std::array<uint8_t, 20> finish() {
        const uint64_t bits = total_ * 8u;
        block_[used_++] = 0x80;
        if (used_ > 56) {
            std::fill(block_.begin() + static_cast<std::ptrdiff_t>(used_), block_.end(), 0);
            transform(block_.data());
            used_ = 0;
        }
        std::fill(block_.begin() + static_cast<std::ptrdiff_t>(used_), block_.begin() + 56, 0);
        for (unsigned index = 0; index != 8; ++index)
            block_[56 + index] = static_cast<uint8_t>(bits >> (56u - index * 8u));
        transform(block_.data());
        std::array<uint8_t, 20> result{};
        for (unsigned index = 0; index != 5; ++index) {
            result[index * 4] = static_cast<uint8_t>(state_[index] >> 24);
            result[index * 4 + 1] = static_cast<uint8_t>(state_[index] >> 16);
            result[index * 4 + 2] = static_cast<uint8_t>(state_[index] >> 8);
            result[index * 4 + 3] = static_cast<uint8_t>(state_[index]);
        }
        return result;
    }

  private:
    static uint32_t rotate(uint32_t value, unsigned amount) {
        return (value << amount) | (value >> (32u - amount));
    }

    void transform(const uint8_t *block) {
        uint32_t words[80]{};
        for (unsigned index = 0; index != 16; ++index) {
            words[index] = (static_cast<uint32_t>(block[index * 4]) << 24) |
                           (static_cast<uint32_t>(block[index * 4 + 1]) << 16) |
                           (static_cast<uint32_t>(block[index * 4 + 2]) << 8) |
                           static_cast<uint32_t>(block[index * 4 + 3]);
        }
        for (unsigned index = 16; index != 80; ++index)
            words[index] = rotate(
                words[index - 3] ^ words[index - 8] ^ words[index - 14] ^ words[index - 16], 1);
        uint32_t a = state_[0];
        uint32_t b = state_[1];
        uint32_t c = state_[2];
        uint32_t d = state_[3];
        uint32_t e = state_[4];
        for (unsigned index = 0; index != 80; ++index) {
            uint32_t function = 0;
            uint32_t constant = 0;
            if (index < 20) {
                function = (b & c) | ((~b) & d);
                constant = 0x5a827999;
            } else if (index < 40) {
                function = b ^ c ^ d;
                constant = 0x6ed9eba1;
            } else if (index < 60) {
                function = (b & c) | (b & d) | (c & d);
                constant = 0x8f1bbcdc;
            } else {
                function = b ^ c ^ d;
                constant = 0xca62c1d6;
            }
            const uint32_t next = rotate(a, 5) + function + e + constant + words[index];
            e = d;
            d = c;
            c = rotate(b, 30);
            b = a;
            a = next;
        }
        state_[0] += a;
        state_[1] += b;
        state_[2] += c;
        state_[3] += d;
        state_[4] += e;
    }

    std::array<uint8_t, 64> block_{};
    std::size_t used_ = 0;
    uint64_t total_ = 0;
    std::array<uint32_t, 5> state_ = {0x67452301, 0xefcdab89, 0x98badcfe, 0x10325476, 0xc3d2e1f0};
};

std::string base64(const uint8_t *data, std::size_t size) {
    static constexpr char alphabet[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string result;
    result.reserve((size + 2) / 3 * 4);
    for (std::size_t index = 0; index < size; index += 3) {
        const uint32_t first = data[index];
        const uint32_t second = index + 1 < size ? data[index + 1] : 0;
        const uint32_t third = index + 2 < size ? data[index + 2] : 0;
        const uint32_t value = (first << 16) | (second << 8) | third;
        result.push_back(alphabet[(value >> 18) & 63]);
        result.push_back(alphabet[(value >> 12) & 63]);
        result.push_back(index + 1 < size ? alphabet[(value >> 6) & 63] : '=');
        result.push_back(index + 2 < size ? alphabet[value & 63] : '=');
    }
    return result;
}

std::string websocket_accept(std::string_view key) {
    std::string value(key);
    value += websocket_guid;
    Sha1 sha;
    sha.update(reinterpret_cast<const uint8_t *>(value.data()), value.size());
    const auto digest = sha.finish();
    return base64(digest.data(), digest.size());
}

std::string lower_copy(std::string_view value) {
    std::string result(value);
    std::transform(result.begin(), result.end(), result.begin(), [](unsigned char character) {
        return static_cast<char>(std::tolower(character));
    });
    return result;
}

std::string header_value(std::string_view headers, std::string_view name) {
    const std::string wanted = lower_copy(name);
    std::size_t position = 0;
    while (position < headers.size()) {
        const auto end = headers.find("\r\n", position);
        const auto line_end = end == std::string_view::npos ? headers.size() : end;
        const auto colon = headers.find(':', position);
        if (colon != std::string_view::npos && colon < line_end &&
            lower_copy(headers.substr(position, colon - position)) == wanted) {
            std::size_t value_start = colon + 1;
            while (value_start < line_end &&
                   (headers[value_start] == ' ' || headers[value_start] == '\t'))
                ++value_start;
            std::size_t value_end = line_end;
            while (value_end > value_start &&
                   (headers[value_end - 1] == ' ' || headers[value_end - 1] == '\t'))
                --value_end;
            return std::string(headers.substr(value_start, value_end - value_start));
        }
        if (end == std::string_view::npos)
            break;
        position = end + 2;
    }
    return {};
}

bool header_has_token(std::string_view value, std::string_view token) {
    const std::string wanted = lower_copy(token);
    std::size_t position = 0;
    while (position < value.size()) {
        const auto end = value.find(',', position);
        const auto part_end = end == std::string_view::npos ? value.size() : end;
        std::size_t first = position;
        while (first < part_end && (value[first] == ' ' || value[first] == '\t'))
            ++first;
        std::size_t last = part_end;
        while (last > first && (value[last - 1] == ' ' || value[last - 1] == '\t'))
            --last;
        if (lower_copy(value.substr(first, last - first)) == wanted)
            return true;
        if (end == std::string_view::npos)
            break;
        position = end + 1;
    }
    return false;
}

struct SocketAddress {
    sockaddr_storage storage{};
    socket_length_type size = 0;
};

#if !defined(_WIN32)
/** The process at the other end of a connected local socket, or 0 when unknown. */
uint64_t local_peer_process(socket_type socket) noexcept {
#if defined(__linux__)
    struct ucred credentials {};
    socklen_t length = sizeof(credentials);
    if (::getsockopt(socket, SOL_SOCKET, SO_PEERCRED, &credentials, &length) == 0 &&
        length == sizeof(credentials) && credentials.pid > 0)
        return static_cast<uint64_t>(credentials.pid);
#elif defined(__APPLE__) && defined(LOCAL_PEERPID)
    pid_t pid = 0;
    socklen_t length = sizeof(pid);
    if (::getsockopt(socket, SOL_LOCAL, LOCAL_PEERPID, &pid, &length) == 0 && pid > 0)
        return static_cast<uint64_t>(pid);
#else
    (void)socket;
#endif
    return 0;
}

bool local_peer_is_current_user(socket_type socket) noexcept {
#if defined(__linux__)
    struct ucred credentials {};
    socklen_t length = sizeof(credentials);
    return ::getsockopt(socket, SOL_SOCKET, SO_PEERCRED, &credentials, &length) == 0 &&
           length == sizeof(credentials) && credentials.uid == ::geteuid();
#elif defined(__APPLE__) || defined(__FreeBSD__)
    uid_t uid = static_cast<uid_t>(-1);
    gid_t gid = static_cast<gid_t>(-1);
    return ::getpeereid(socket, &uid, &gid) == 0 && uid == ::geteuid();
#else
    (void)socket;
    return false;
#endif
}
#endif

nk_result connect_socket(const TransportOptions &options, socket_type &out_socket,
                         const std::atomic<bool> &stopping, SocketWakeup &wakeup) {
    initialize_sockets();
#if defined(_WIN32)
    if (socket_start_result != 0)
        return NK_ERROR_UNSUPPORTED;
#endif
    if (stopping.load(std::memory_order_acquire))
        return NK_TRANSPORT_ERROR_CANCELED;
    if (options.kind == NK_TRANSPORT_LOCAL) {
#if defined(_WIN32)
        return NK_ERROR_UNSUPPORTED;
#else
        socket_type socket = ::socket(AF_UNIX, SOCK_STREAM, 0);
        if (socket == invalid_socket)
            return NK_TRANSPORT_ERROR_CONNECTION;
        sockaddr_un address{};
        address.sun_family = AF_UNIX;
        std::memcpy(address.sun_path, options.path.data(), options.path.size());
        if (::connect(socket, reinterpret_cast<const sockaddr *>(&address), sizeof(address)) != 0) {
            const auto error = socket_error();
            close_socket(socket);
            return map_connect_error(error);
        }
        if (!local_peer_is_current_user(socket)) {
            close_socket(socket);
            return NK_ERROR_PERMISSION_DENIED;
        }
        if (!set_nonblocking(socket)) {
            close_socket(socket);
            return NK_TRANSPORT_ERROR_CONNECTION;
        }
        out_socket = socket;
        return NK_OK;
#endif
    }

    addrinfo hints{};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = options.kind == NK_TRANSPORT_UDP ? SOCK_DGRAM : SOCK_STREAM;
    hints.ai_protocol = options.kind == NK_TRANSPORT_UDP ? IPPROTO_UDP : IPPROTO_TCP;
    const std::string service = std::to_string(options.port);
    addrinfo *addresses = nullptr;
    if (getaddrinfo(options.host.c_str(), service.c_str(), &hints, &addresses) != 0)
        return stopping.load(std::memory_order_acquire) ? NK_TRANSPORT_ERROR_CANCELED
                                                        : NK_TRANSPORT_ERROR_DNS;

    nk_result result = NK_TRANSPORT_ERROR_CONNECTION;
    for (addrinfo *address = addresses; address; address = address->ai_next) {
        if (stopping.load(std::memory_order_acquire)) {
            result = NK_TRANSPORT_ERROR_CANCELED;
            break;
        }
        const auto socket =
            ::socket(address->ai_family, address->ai_socktype, address->ai_protocol);
        if (socket == invalid_socket)
            continue;
        if (!set_nonblocking(socket)) {
            close_socket(socket);
            continue;
        }
        if ((options.flags & NK_TRANSPORT_NO_DELAY) != 0 && options.kind != NK_TRANSPORT_UDP)
            (void)set_no_delay(socket);
        const int connected = ::connect(socket, address->ai_addr,
                                        static_cast<socket_length_type>(address->ai_addrlen));
        if (connected == 0) {
            out_socket = socket;
            result = NK_OK;
            break;
        }
        const auto error = socket_error();
        if (socket_would_block(error)) {
            const auto deadline =
                clock_type::now() + std::chrono::milliseconds(options.timeout_ms);
            int ready = 0;
            bool canceled = false;
            for (;;) {
                if (stopping.load(std::memory_order_acquire)) {
                    canceled = true;
                    break;
                }
                const auto now = clock_type::now();
                if (now >= deadline) {
                    ready = 0;
                    break;
                }
                const auto remaining =
                    std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count();
                const uint32_t wait_ms =
                    remaining <= 0
                        ? 1u
                        : static_cast<uint32_t>(std::min<int64_t>(
                              remaining, std::numeric_limits<uint32_t>::max()));
                ready = wait_socket(socket, false, true, wait_ms, wakeup.reader());
                if (ready < 0) {
                    if (socket_interrupted(socket_error()))
                        continue;
                    break;
                }
                if (ready == 0) {
                    if (clock_type::now() >= deadline)
                        break;
                    continue;
                }
                if ((ready & 4) != 0) {
                    wakeup.drain();
                    if (stopping.load(std::memory_order_acquire)) {
                        canceled = true;
                        break;
                    }
                    if ((ready & 3) == 0)
                        continue;
                }
                break;
            }
            if (canceled || stopping.load(std::memory_order_acquire)) {
                result = NK_TRANSPORT_ERROR_CANCELED;
                close_socket(socket);
                break;
            }
            if (ready < 0) {
                result = map_connect_error(socket_error());
            } else if (ready == 0) {
                result = NK_TRANSPORT_ERROR_TIMEOUT;
            } else {
                int socket_result = 0;
                socket_length_type length = sizeof(socket_result);
                if (getsockopt(socket, SOL_SOCKET, SO_ERROR,
                               reinterpret_cast<char *>(&socket_result), &length) == 0 &&
                    socket_result == 0) {
                    out_socket = socket;
                    result = NK_OK;
                    break;
                }
                result = map_connect_error(socket_result);
            }
        } else {
            result = map_connect_error(error);
        }
        close_socket(socket);
    }
    freeaddrinfo(addresses);
    return result;
}

nk_result create_listener_socket(const TransportOptions &options, socket_type &out_socket,
                                 std::string &local_path) {
    initialize_sockets();
#if defined(_WIN32)
    if (socket_start_result != 0)
        return NK_ERROR_UNSUPPORTED;
#endif
    if (options.kind == NK_TRANSPORT_LOCAL) {
#if defined(_WIN32)
        return NK_ERROR_UNSUPPORTED;
#else
        const auto slash = options.path.find_last_of('/');
        if (slash == std::string::npos || slash + 1 == options.path.size())
            return fail(NK_ERROR_INVALID_ARGUMENT,
                        "local socket needs a parent directory and name");
        const std::string parent = slash == 0 ? "/" : options.path.substr(0, slash);
        struct stat parent_info {};
        if (::lstat(parent.c_str(), &parent_info) != 0 || !S_ISDIR(parent_info.st_mode) ||
            parent_info.st_uid != ::geteuid() || (parent_info.st_mode & 077) != 0)
            return fail(NK_ERROR_PERMISSION_DENIED,
                        "local socket parent must be a user-owned private directory");
        sockaddr_un address{};
        address.sun_family = AF_UNIX;
        std::memcpy(address.sun_path, options.path.data(), options.path.size());
        struct stat existing {};
        if (::lstat(options.path.c_str(), &existing) == 0) {
            if (!S_ISSOCK(existing.st_mode) || existing.st_uid != ::geteuid())
                return fail(NK_ERROR_PERMISSION_DENIED,
                            "local socket path is not a user-owned socket");
            const socket_type probe = ::socket(AF_UNIX, SOCK_STREAM, 0);
            if (probe == invalid_socket)
                return NK_TRANSPORT_ERROR_CONNECTION;
            if (!set_nonblocking(probe)) {
                close_socket(probe);
                return NK_TRANSPORT_ERROR_CONNECTION;
            }
            const int connected =
                ::connect(probe, reinterpret_cast<const sockaddr *>(&address), sizeof(address));
            const int probe_error = connected == 0 ? 0 : socket_error();
            close_socket(probe);
            if (connected == 0 || probe_error != ECONNREFUSED)
                return NK_TRANSPORT_ERROR_ADDRESS_IN_USE;
            if (::unlink(options.path.c_str()) != 0)
                return fail(NK_ERROR_PERMISSION_DENIED, "could not remove stale local socket");
        } else if (errno != ENOENT) {
            return fail(NK_ERROR_PERMISSION_DENIED, "could not inspect local socket path");
        }
        socket_type socket = ::socket(AF_UNIX, SOCK_STREAM, 0);
        if (socket == invalid_socket)
            return NK_TRANSPORT_ERROR_CONNECTION;
        if (::bind(socket, reinterpret_cast<const sockaddr *>(&address), sizeof(address)) != 0) {
            const auto error = socket_error();
            close_socket(socket);
            return map_bind_error(error);
        }
        if (::chmod(options.path.c_str(), 0600) != 0 ||
            ::listen(socket, static_cast<int>(options.backlog)) != 0 || !set_nonblocking(socket)) {
            const auto error = socket_error();
            close_socket(socket);
            ::unlink(options.path.c_str());
            return map_bind_error(error);
        }
        local_path = options.path;
        out_socket = socket;
        return NK_OK;
#endif
    }

    addrinfo hints{};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = options.kind == NK_TRANSPORT_UDP ? SOCK_DGRAM : SOCK_STREAM;
    hints.ai_protocol = options.kind == NK_TRANSPORT_UDP ? IPPROTO_UDP : IPPROTO_TCP;
    hints.ai_flags = AI_PASSIVE;
    const std::string service = std::to_string(options.port);
    addrinfo *addresses = nullptr;
    const char *host = options.host.empty() ? nullptr : options.host.c_str();
    if (getaddrinfo(host, service.c_str(), &hints, &addresses) != 0)
        return NK_TRANSPORT_ERROR_DNS;

    nk_result result = NK_TRANSPORT_ERROR_CONNECTION;
    for (addrinfo *address = addresses; address; address = address->ai_next) {
        const auto socket =
            ::socket(address->ai_family, address->ai_socktype, address->ai_protocol);
        if (socket == invalid_socket)
            continue;
        if ((options.flags & NK_TRANSPORT_REUSE_ADDRESS) != 0) {
            int value = 1;
            (void)setsockopt(socket, SOL_SOCKET, SO_REUSEADDR,
                             reinterpret_cast<const char *>(&value), sizeof(value));
        }
        if (::bind(socket, address->ai_addr,
                   static_cast<socket_length_type>(address->ai_addrlen)) != 0) {
            result = map_bind_error(socket_error());
            close_socket(socket);
            continue;
        }
        if (options.kind != NK_TRANSPORT_UDP &&
            ::listen(socket, static_cast<int>(options.backlog)) != 0) {
            result = map_bind_error(socket_error());
            close_socket(socket);
            continue;
        }
        if (!set_nonblocking(socket)) {
            close_socket(socket);
            continue;
        }
        out_socket = socket;
        result = NK_OK;
        break;
    }
    freeaddrinfo(addresses);
    return result;
}

bool send_all(socket_type socket, const void *data, std::size_t size, uint32_t timeout_ms,
              const std::atomic<bool> &stopping) {
    const auto *bytes = static_cast<const uint8_t *>(data);
    std::size_t position = 0;
    while (position < size && !stopping.load(std::memory_order_acquire)) {
#if defined(_WIN32)
        const int sent = ::send(socket, reinterpret_cast<const char *>(bytes + position),
                                static_cast<int>(size - position), 0);
#else
        const ssize_t sent = ::send(socket, bytes + position, size - position, send_flags);
#endif
        if (sent > 0) {
            position += static_cast<std::size_t>(sent);
            continue;
        }
        if (sent < 0 && socket_would_block(socket_error())) {
            const auto ready = wait_socket(socket, false, true, timeout_ms);
            if (ready <= 0)
                return false;
            continue;
        }
        if (sent < 0 && socket_interrupted(socket_error()))
            continue;
        return false;
    }
    return position == size;
}

class ListenerResource;

class TransportResource final : public nk::core::Resource,
                                public std::enable_shared_from_this<TransportResource> {
  public:
    TransportOptions options;
    uint64_t generation = 0;
    nk_transport handle = NK_INVALID_HANDLE;
    bool server_side = false;
    bool udp_server = false;
    std::weak_ptr<ListenerResource> listener;
    nk_listener listener_handle = NK_INVALID_HANDLE;
    socket_type socket = invalid_socket;
#if defined(_WIN32)
    pipe_type pipe = invalid_pipe;
    /**
     * A local transport's worker waits on these instead of polling the pipe: `pipe_wake`
     * (auto-reset, set by wake_service for a send or a stop) and the events of its one posted
     * read and its one write in flight. Idle, it wakes only for its 100 ms stop check.
     */
    HANDLE pipe_wake = nullptr;
    HANDLE pipe_read_event = nullptr;
    HANDLE pipe_write_event = nullptr;
    OVERLAPPED read_overlapped{};
    OVERLAPPED write_overlapped{};
    bool read_pending = false;
    bool write_pending = false;
    std::array<uint8_t, read_chunk> pipe_read_buffer{};
    std::array<uint8_t, local_pipe_write_chunk> pipe_write_buffer{};
#endif
    /** For a local transport, the peer's process id once connected (0 when unknown). */
    std::atomic<uint64_t> peer_process{0};
    SocketAddress udp_peer{};
    bool udp_peer_valid = false;

    std::atomic<bool> stopping{false};
    std::atomic<bool> closed_by_owner{false};
    std::atomic<bool> receive_overflow{false};
    std::mutex socket_mutex;
    std::mutex worker_mutex;
    std::mutex mutex;
    std::condition_variable condition;
    SocketWakeup wakeup;
    std::thread worker;

    enum class State { connecting, open, closed };
    State state = State::connecting;
    nk_result terminal_result = NK_OK;
    std::deque<std::vector<uint8_t>> incoming;
    std::deque<std::vector<uint8_t>> outgoing;
    uint64_t incoming_bytes = 0;
    uint64_t outgoing_bytes = 0;
    std::size_t outgoing_offset = 0;
    bool data_event_pending = false;
    bool writable_event_pending = false;
    /** Protected by `mutex`: true when the reader paused socket reads for backpressure. */
    bool read_paused = false;
    /** Worker-owned single overflow message held until `incoming` drains enough space. */
    bool has_pending_incoming = false;
    std::vector<uint8_t> pending_incoming;
    /** Worker-owned WebSocket client keepalive timestamps. */
    clock_type::time_point ws_last_rx{};
    bool ws_ping_in_flight = false;
    clock_type::time_point ws_ping_sent_at{};
    std::vector<uint8_t> wire_input;
    std::vector<uint8_t> ws_fragment;
    uint8_t ws_fragment_opcode = 0;
#if defined(NK_SECURE_WEBSOCKET_STREAM)
    /** For a secure client, the TLS session behind `socket`; used by the worker only. */
    std::unique_ptr<nk::transport::TlsStream> tls_stream;
    std::mutex tls_cancel_mutex;
    std::shared_ptr<nk::transport::TlsDialCancel> tls_dial_cancel;
#endif
#if defined(NK_SECURE_WEBSOCKET_MESSAGES)
    /** For a secure client, the platform WebSocket; cancelled by signal_stop. */
    std::mutex secure_mutex;
    std::shared_ptr<nk::transport::SecureWebSocket> secure_socket;
    /** Guarded by `mutex`: tells the sender thread to finish. */
    bool secure_sender_stop = false;
    /** Guarded by `mutex`: wakes a backpressured receiver when the sender fails or times out. */
    bool secure_failed = false;
    std::atomic<int64_t> secure_last_rx_ms{0};
    std::atomic<bool> secure_read_paused{false};
#endif

    ~TransportResource() override {
        stop_and_join();
        std::lock_guard lock(socket_mutex);
        close_socket(socket);
        socket = invalid_socket;
#if defined(_WIN32)
        close_pipe(pipe);
        pipe = invalid_pipe;
        for (HANDLE event : {pipe_wake, pipe_read_event, pipe_write_event})
            if (event)
                CloseHandle(event);
#endif
    }

    bool prepare() noexcept {
        bool socket_worker = true;
#if defined(_WIN32)
        socket_worker = options.kind != NK_TRANSPORT_LOCAL;
#endif
        if (platform_websocket())
            socket_worker = false;
        if (socket_worker && wakeup.reader() == invalid_socket && !wakeup.initialize())
            return false;
#if defined(_WIN32)
        if (options.kind == NK_TRANSPORT_LOCAL) {
            if (!pipe_wake)
                pipe_wake = CreateEventW(nullptr, FALSE, FALSE, nullptr);
            if (!pipe_read_event)
                pipe_read_event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
            if (!pipe_write_event)
                pipe_write_event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
            if (!pipe_wake || !pipe_read_event || !pipe_write_event)
                return false;
        }
#endif
        return true;
    }

    bool start() noexcept {
        if (!prepare())
            return false;
        auto &workers = active_workers();
        {
            std::lock_guard lock(workers.mutex);
            ++workers.count;
        }
        auto launch = [self = shared_from_this()]() mutable {
            struct ActiveWorkerRelease {
                ~ActiveWorkerRelease() {
                    auto &w = active_workers();
                    {
                        std::lock_guard lock(w.mutex);
                        if (w.count > 0)
                            --w.count;
                    }
                    w.cv.notify_all();
                }
            } release_guard;
            name_transport_thread("nk", self->options);
            self->run_safely();
            self.reset();
        };
#if NK_ENABLE_NO_EXCEPTIONS
        {
            std::lock_guard lock(worker_mutex);
            worker = std::thread(std::move(launch));
        }
        return true;
#else
        try {
            std::lock_guard lock(worker_mutex);
            worker = std::thread(std::move(launch));
            return true;
        } catch (...) {
            {
                std::lock_guard lock(workers.mutex);
                if (workers.count > 0)
                    --workers.count;
            }
            workers.cv.notify_all();
            return false;
        }
#endif
    }

    void wake_service() noexcept {
        wakeup.notify();
#if defined(_WIN32)
        if (pipe_wake)
            SetEvent(pipe_wake);
#endif
    }

    /** A secure WebSocket client whose protocol the platform runs; see secure_websocket.hpp. */
    bool platform_websocket() const noexcept {
#if defined(NK_SECURE_WEBSOCKET_MESSAGES)
        return secure_client();
#else
        return false;
#endif
    }

    bool secure_client() const noexcept {
        return !server_side && options.kind == NK_TRANSPORT_WEBSOCKET &&
               (options.flags & NK_TRANSPORT_SECURE) != 0;
    }

    void signal_stop(bool closing) noexcept {
        if (closing)
            closed_by_owner.store(true, std::memory_order_release);
        {
            std::lock_guard lock(mutex);
            stopping.store(true, std::memory_order_release);
        }
        condition.notify_all();
        wake_service();
#if defined(NK_SECURE_WEBSOCKET_STREAM)
        {
            std::shared_ptr<nk::transport::TlsDialCancel> canceller;
            {
                std::lock_guard lock(tls_cancel_mutex);
                canceller = tls_dial_cancel;
            }
            if (canceller)
                canceller->cancel();
        }
#endif
#if defined(NK_SECURE_WEBSOCKET_MESSAGES)
        {
            std::shared_ptr<nk::transport::SecureWebSocket> secure;
            {
                std::lock_guard lock(secure_mutex);
                secure = secure_socket;
            }
            if (secure)
                secure->cancel();
        }
#endif
        {
            std::lock_guard lock(socket_mutex);
            shutdown_socket(socket);
        }
    }

    /** Signals shutdown and detaches the worker so nk_transport_close() never blocks the UI thread. */
    void close_async() noexcept {
        signal_stop(true);
        std::lock_guard lock(worker_mutex);
        if (worker.joinable())
            worker.detach();
    }

    void stop_and_join() noexcept {
        signal_stop(false);
        std::thread to_join;
        {
            std::lock_guard lock(worker_mutex);
            if (worker.joinable()) {
                if (worker.get_id() == std::this_thread::get_id())
                    worker.detach();
                else
                    to_join = std::move(worker);
            }
        }
        if (to_join.joinable())
            to_join.join();
#if defined(_WIN32)
        std::lock_guard lock(socket_mutex);
        close_pipe(pipe);
        pipe = invalid_pipe;
#endif
    }

    bool can_accept_locked(std::size_t size) const noexcept {
        if ((options.flags & NK_TRANSPORT_MESSAGES) && incoming.size() >= 1024)
            return false;
        if (incoming_bytes >= options.receive_buffer_size)
            return false;
        return size <= options.receive_buffer_size - incoming_bytes;
    }

    bool receive_paused_locked() const noexcept {
        if ((options.flags & NK_TRANSPORT_MESSAGES) && incoming.size() >= 1024)
            return true;
        return incoming_bytes >= options.receive_buffer_size;
    }

    void run_safely() noexcept {
#if NK_ENABLE_NO_EXCEPTIONS
        run();
#else
        try {
            run();
        } catch (...) {
            finish(NK_ERROR_UNKNOWN);
        }
#endif
    }

    void emit_data() noexcept;
    void emit_writable() noexcept;
    void emit_connected() noexcept;
    bool flush_pending_incoming() noexcept;
    bool receive_application(const uint8_t *data, std::size_t size) noexcept;
#if defined(NK_SECURE_WEBSOCKET_MESSAGES)
    bool receive_application_blocking(const uint8_t *data, std::size_t size) noexcept;
#endif
    bool parse_websocket_frames() noexcept;
    bool read_socket() noexcept;
    bool write_socket() noexcept;
    nk_result websocket_handshake() noexcept;
    nk_result open_client_socket() noexcept;
    void finish(nk_result result) noexcept;
    void run() noexcept;
#if defined(_WIN32)
    nk_result pump_local_pipe() noexcept;
    nk_result finish_local_read(DWORD count) noexcept;
    void finish_local_write(DWORD sent) noexcept;
    void cancel_local_pipe_io() noexcept;
#endif
#if defined(NK_SECURE_WEBSOCKET_MESSAGES)
    void run_secure_websocket() noexcept;
    void send_secure_messages(nk::transport::SecureWebSocket &socket,
                              std::atomic<bool> &failed, std::atomic<bool> &timed_out) noexcept;
#endif

    bool read_http_headers(std::string &headers) noexcept {
        const auto deadline = clock_type::now() + std::chrono::milliseconds(options.timeout_ms);
        for (;;) {
            if (stopping.load(std::memory_order_acquire))
                return false;
            const auto position =
                std::search(wire_input.begin(), wire_input.end(), "\r\n\r\n", "\r\n\r\n" + 4);
            if (position != wire_input.end()) {
                const auto end = static_cast<std::size_t>(position - wire_input.begin()) + 4;
                headers.assign(reinterpret_cast<const char *>(wire_input.data()), end);
                wire_input.erase(wire_input.begin(),
                                 wire_input.begin() + static_cast<std::ptrdiff_t>(end));
                return true;
            }
            if (wire_input.size() > max_http_header)
                return false;
            if (clock_type::now() >= deadline)
                return false;
            const int ready = wait_socket(socket, true, false, 50, wakeup.reader());
            if (ready <= 0)
                continue;
            if ((ready & 4) != 0) {
                wakeup.drain();
                if (stopping.load(std::memory_order_acquire))
                    return false;
            }
            if ((ready & 1) == 0)
                continue;
            std::array<uint8_t, read_chunk> bytes{};
#if defined(_WIN32)
            const int count = ::recv(socket, reinterpret_cast<char *>(bytes.data()),
                                     static_cast<int>(bytes.size()), 0);
#else
            const ssize_t count = ::recv(socket, bytes.data(), bytes.size(), 0);
#endif
            if (count <= 0)
                return false;
            wire_input.insert(wire_input.end(), bytes.begin(),
                              bytes.begin() + static_cast<std::ptrdiff_t>(count));
        }
    }
};

class ListenerResource final : public nk::core::Resource,
                               public std::enable_shared_from_this<ListenerResource> {
  public:
    TransportOptions options;
    uint64_t generation = 0;
    nk_listener handle = NK_INVALID_HANDLE;
    socket_type socket = invalid_socket;
#if defined(_WIN32)
    pipe_type pipe = invalid_pipe;
    /** Signalled when the pending overlapped ConnectNamedPipe completes; owned by the worker. */
    HANDLE connect_event = nullptr;
    /** Manual-reset event signalled by stop_and_join() so the worker wakes immediately on close. */
    HANDLE stop_event = nullptr;
#endif
    std::string local_path;
    std::atomic<bool> stopping{false};
    std::mutex socket_mutex;
    std::thread worker;

    ~ListenerResource() override {
        stop_and_join();
#if defined(_WIN32)
        if (connect_event)
            CloseHandle(connect_event);
        if (stop_event)
            CloseHandle(stop_event);
#endif
    }

    bool prepare() noexcept {
#if defined(_WIN32)
        if (options.kind == NK_TRANSPORT_LOCAL) {
            if (!connect_event)
                connect_event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
            if (!stop_event)
                stop_event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
            if (!connect_event || !stop_event)
                return false;
        }
#endif
        return true;
    }

    bool start() noexcept {
        if (!prepare())
            return false;
#if NK_ENABLE_NO_EXCEPTIONS
        worker = std::thread([self = shared_from_this()] {
            name_transport_thread("nk.listen", self->options);
            self->run();
        });
        return true;
#else
        try {
            worker = std::thread([self = shared_from_this()] {
                name_transport_thread("nk.listen", self->options);
                self->run_safely();
            });
            return true;
        } catch (...) {
            return false;
        }
#endif
    }

    void stop_and_join() noexcept {
        stopping.store(true, std::memory_order_release);
#if defined(_WIN32)
        if (stop_event)
            SetEvent(stop_event);
#endif
        {
            std::lock_guard lock(socket_mutex);
            shutdown_socket(socket);
        }
        if (worker.joinable() && worker.get_id() != std::this_thread::get_id())
            worker.join();
        /* The endpoint goes with the close, not with the last reference: an accepted transport's
         * thread may still hold the listener briefly, and the socket file must be gone when
         * nk_listener_close returns. */
        std::lock_guard lock(socket_mutex);
        close_socket(socket);
        socket = invalid_socket;
#if defined(_WIN32)
        close_pipe(pipe);
        pipe = invalid_pipe;
#else
        if (!local_path.empty()) {
            ::unlink(local_path.c_str());
            local_path.clear();
        }
#endif
    }

    void run_safely() noexcept {
#if NK_ENABLE_NO_EXCEPTIONS
        run();
#else
        try {
            run();
        } catch (...) {
            emit_failure(NK_ERROR_UNKNOWN);
        }
#endif
    }

    void emit_failure(nk_result result) noexcept;
    void run() noexcept;
};

bool emit_simple(nk_event_kind kind, nk_handle source, nk_result result = NK_OK) noexcept {
    nk::core::QueuedEvent event;
    event.kind = kind;
    event.source = source;
    event.result = result;
    return nk::core::push_event(std::move(event)) == NK_OK;
}

template <typename Payload>
bool emit_payload(nk_event_kind kind, nk_handle source, nk_result result,
                  const Payload &payload) noexcept {
#if NK_ENABLE_NO_EXCEPTIONS
    nk::core::QueuedEvent event;
    event.kind = kind;
    event.source = source;
    event.result = result;
    event.data.resize(sizeof(payload));
    std::memcpy(event.data.data(), &payload, sizeof(payload));
    return nk::core::push_event(std::move(event)) == NK_OK;
#else
    try {
        nk::core::QueuedEvent event;
        event.kind = kind;
        event.source = source;
        event.result = result;
        event.data.resize(sizeof(payload));
        std::memcpy(event.data.data(), &payload, sizeof(payload));
        return nk::core::push_event(std::move(event)) == NK_OK;
    } catch (...) {
        return false;
    }
#endif
}

std::shared_ptr<TransportResource> get_transport(nk_transport handle) {
    return std::static_pointer_cast<TransportResource>(
        nk::core::handles().get(static_cast<nk_handle>(handle), nk::core::ResourceType::transport));
}

std::shared_ptr<ListenerResource> get_listener(nk_listener handle) {
    return std::static_pointer_cast<ListenerResource>(
        nk::core::handles().get(static_cast<nk_handle>(handle), nk::core::ResourceType::listener));
}

std::vector<uint8_t> websocket_frame(const void *data, std::size_t size, bool mask,
                                     uint8_t opcode) {
    std::vector<uint8_t> result;
    const std::size_t header_size = size < 126 ? 2 : size <= 0xffff ? 4 : 10;
    result.resize(header_size + (mask ? 4 : 0) + size);
    result[0] = static_cast<uint8_t>(0x80 | (opcode & 0x0f));
    std::size_t position = 2;
    if (size < 126) {
        result[1] = static_cast<uint8_t>(size | (mask ? 0x80 : 0));
    } else if (size <= 0xffff) {
        result[1] = static_cast<uint8_t>(126 | (mask ? 0x80 : 0));
        result[2] = static_cast<uint8_t>(size >> 8);
        result[3] = static_cast<uint8_t>(size);
        position = 4;
    } else {
        result[1] = static_cast<uint8_t>(127 | (mask ? 0x80 : 0));
        for (unsigned index = 0; index != 8; ++index)
            result[2 + index] =
                static_cast<uint8_t>(static_cast<uint64_t>(size) >> (56 - index * 8));
        position = 10;
    }
    std::array<uint8_t, 4> mask_key{};
    if (mask) {
        if (!fill_random_bytes(mask_key.data(), mask_key.size())) {
            static std::atomic<uint32_t> sequence{0x13579bdf};
            const uint32_t value = sequence.fetch_add(0x9e3779b9, std::memory_order_relaxed);
            mask_key = {static_cast<uint8_t>(value >> 24), static_cast<uint8_t>(value >> 16),
                        static_cast<uint8_t>(value >> 8), static_cast<uint8_t>(value)};
        }
        std::memcpy(result.data() + position, mask_key.data(), mask_key.size());
        position += mask_key.size();
    }
    if (size != 0)
        std::memcpy(result.data() + position, data, size);
    if (mask) {
        for (std::size_t index = 0; index != size; ++index)
            result[position + index] ^= mask_key[index % mask_key.size()];
    }
    return result;
}

void queue_control(TransportResource &transport, uint8_t opcode, const void *data,
                   std::size_t size) noexcept {
#if NK_ENABLE_NO_EXCEPTIONS
    if (size > 125)
        return;
    auto frame = websocket_frame(data, size, !transport.server_side, opcode);
    std::lock_guard lock(transport.mutex);
    if (transport.outgoing_bytes + frame.size() <= transport.options.send_buffer_size) {
        transport.outgoing_bytes += frame.size();
        transport.outgoing.push_back(std::move(frame));
        transport.condition.notify_all();
    }
#else
    try {
        if (size > 125)
            return;
        auto frame = websocket_frame(data, size, !transport.server_side, opcode);
        std::lock_guard lock(transport.mutex);
        if (transport.outgoing_bytes + frame.size() <= transport.options.send_buffer_size) {
            transport.outgoing_bytes += frame.size();
            transport.outgoing.push_back(std::move(frame));
            transport.condition.notify_all();
        }
    } catch (...) {
    }
#endif
}

void TransportResource::emit_data() noexcept {
    if (closed_by_owner.load(std::memory_order_acquire))
        return;
    nk_transport_data_event payload{};
    payload.struct_size = sizeof(payload);
    {
        std::lock_guard lock(mutex);
        if (closed_by_owner.load(std::memory_order_acquire) || data_event_pending ||
            incoming.empty() || state != State::open)
            return;
        payload.available = incoming_bytes;
        data_event_pending = true;
    }
    if (!emit_payload(NK_EVENT_TRANSPORT_DATA, handle, NK_OK, payload)) {
        std::lock_guard lock(mutex);
        data_event_pending = false;
    }
}

void TransportResource::emit_writable() noexcept {
    if (closed_by_owner.load(std::memory_order_acquire))
        return;
    bool should_emit = false;
    {
        std::lock_guard lock(mutex);
        if (!closed_by_owner.load(std::memory_order_acquire) && !writable_event_pending &&
            outgoing.empty() && state == State::open) {
            writable_event_pending = true;
            should_emit = true;
        }
    }
    if (should_emit && !emit_simple(NK_EVENT_TRANSPORT_WRITABLE, handle)) {
        std::lock_guard lock(mutex);
        writable_event_pending = false;
    }
}

void TransportResource::emit_connected() noexcept {
    if (closed_by_owner.load(std::memory_order_acquire))
        return;
    if (auto parent = listener.lock()) {
        nk_transport_accepted_event accepted{};
        accepted.struct_size = sizeof(accepted);
        accepted.transport = handle;
        accepted.kind = options.kind;
        (void)emit_payload(NK_EVENT_TRANSPORT_ACCEPTED, parent->handle, NK_OK, accepted);
    }
    (void)emit_simple(NK_EVENT_TRANSPORT_CONNECTED, handle);
}

bool TransportResource::flush_pending_incoming() noexcept {
    if (!has_pending_incoming)
        return true;
    bool flushed = false;
    {
        std::lock_guard lock(mutex);
        if (state != State::open)
            return false;
        if (can_accept_locked(pending_incoming.size())) {
            const auto size = pending_incoming.size();
            incoming.push_back(std::move(pending_incoming));
            pending_incoming.clear();
            has_pending_incoming = false;
            incoming_bytes += size;
            flushed = true;
        }
    }
    if (flushed)
        emit_data();
    return true;
}

bool TransportResource::receive_application(const uint8_t *data, std::size_t size) noexcept {
    if (size == 0 && !(options.flags & NK_TRANSPORT_MESSAGES))
        return true;
    /* A single frame larger than the entire configured receive buffer can never fit even after
       draining, so treat it as a hard receive overflow. */
    if (size > options.receive_buffer_size) {
        receive_overflow.store(true, std::memory_order_release);
        return false;
    }
    bool queued_now = false;
#if NK_ENABLE_NO_EXCEPTIONS
    {
        std::lock_guard lock(mutex);
        if (state != State::open)
            return false;
        if (can_accept_locked(size)) {
            incoming.emplace_back();
            if (size)
                incoming.back().assign(data, data + size);
            incoming_bytes += size;
            queued_now = true;
        } else {
            read_paused = true;
        }
    }
    if (!queued_now) {
        pending_incoming.assign(data, data + size);
        has_pending_incoming = true;
        return true;
    }
#else
    try {
        {
            std::lock_guard lock(mutex);
            if (state != State::open)
                return false;
            if (can_accept_locked(size)) {
                incoming.emplace_back();
                if (size)
                    incoming.back().assign(data, data + size);
                incoming_bytes += size;
                queued_now = true;
            } else {
                read_paused = true;
            }
        }
        if (!queued_now) {
            pending_incoming.assign(data, data + size);
            has_pending_incoming = true;
            return true;
        }
    } catch (...) {
        return false;
    }
#endif
    emit_data();
    return true;
}

#if defined(NK_SECURE_WEBSOCKET_MESSAGES)
bool TransportResource::receive_application_blocking(const uint8_t *data,
                                                     std::size_t size) noexcept {
    if (size == 0 && !(options.flags & NK_TRANSPORT_MESSAGES))
        return true;
    if (size > options.receive_buffer_size) {
        receive_overflow.store(true, std::memory_order_release);
        return false;
    }
#if NK_ENABLE_NO_EXCEPTIONS
    {
        std::unique_lock lock(mutex);
        if (!can_accept_locked(size)) {
            secure_read_paused.store(true, std::memory_order_release);
            condition.wait(lock, [&] {
                return stopping.load(std::memory_order_acquire) || secure_failed ||
                       state != State::open || can_accept_locked(size);
            });
            secure_read_paused.store(false, std::memory_order_release);
        }
        if (stopping.load(std::memory_order_acquire) || secure_failed || state != State::open)
            return false;
        incoming.emplace_back();
        if (size)
            incoming.back().assign(data, data + size);
        incoming_bytes += size;
    }
#else
    try {
        std::unique_lock lock(mutex);
        if (!can_accept_locked(size)) {
            secure_read_paused.store(true, std::memory_order_release);
            condition.wait(lock, [&] {
                return stopping.load(std::memory_order_acquire) || secure_failed ||
                       state != State::open || can_accept_locked(size);
            });
            secure_read_paused.store(false, std::memory_order_release);
        }
        if (stopping.load(std::memory_order_acquire) || secure_failed || state != State::open)
            return false;
        incoming.emplace_back();
        if (size)
            incoming.back().assign(data, data + size);
        incoming_bytes += size;
    } catch (...) {
        return false;
    }
#endif
    emit_data();
    return true;
}
#endif

bool TransportResource::parse_websocket_frames() noexcept {
    while (!has_pending_incoming && wire_input.size() >= 2) {
        const uint8_t first = wire_input[0];
        const uint8_t second = wire_input[1];
        const bool final = (first & 0x80) != 0;
        const uint8_t opcode = first & 0x0f;
        const bool masked = (second & 0x80) != 0;
        uint64_t size = second & 0x7f;
        std::size_t header_size = 2;
        if (size == 126) {
            if (wire_input.size() < 4)
                return true;
            size = (static_cast<uint64_t>(wire_input[2]) << 8) | wire_input[3];
            header_size = 4;
        } else if (size == 127) {
            if (wire_input.size() < 10)
                return true;
            size = 0;
            for (unsigned index = 0; index != 8; ++index)
                size = (size << 8) | wire_input[2 + index];
            header_size = 10;
        }
        if ((first & 0x70) || size > max_message || (opcode >= 8 && (!final || size > 125)))
            return false;
        const std::size_t mask_size = masked ? 4 : 0;
        std::size_t frame_size = 0;
        if (size > std::numeric_limits<std::size_t>::max() - header_size - mask_size ||
            !checked_add(header_size + mask_size, static_cast<std::size_t>(size), frame_size))
            return false;
        if (wire_input.size() < frame_size)
            return true;
        const bool expected_mask = server_side;
        if (masked != expected_mask)
            return false;
        std::array<uint8_t, 4> mask_key{};
        if (masked)
            std::memcpy(mask_key.data(), wire_input.data() + header_size, mask_key.size());
        const std::size_t payload_offset = header_size + mask_size;
        std::vector<uint8_t> payload(static_cast<std::size_t>(size));
        if (size != 0)
            std::memcpy(payload.data(), wire_input.data() + payload_offset,
                        static_cast<std::size_t>(size));
        if (masked) {
            for (std::size_t index = 0; index != payload.size(); ++index)
                payload[index] ^= mask_key[index % mask_key.size()];
        }
        wire_input.erase(wire_input.begin(),
                         wire_input.begin() + static_cast<std::ptrdiff_t>(frame_size));
        ws_last_rx = clock_type::now();
        ws_ping_in_flight = false;

        if (opcode == 8) {
            queue_control(*this, 8, payload.data(), payload.size());
            return false;
        }
        if (opcode == 9) {
            queue_control(*this, 10, payload.data(), payload.size());
            continue;
        }
        if (opcode == 10)
            continue;
        if (opcode == 0) {
            if (ws_fragment_opcode == 0)
                return false;
            if (payload.size() > max_message - ws_fragment.size())
                return false;
            ws_fragment.insert(ws_fragment.end(), payload.begin(), payload.end());
            if (final) {
                if (ws_fragment_opcode == 1 &&
                    !nk::platform::valid_utf8(std::string_view(
                        reinterpret_cast<const char *>(ws_fragment.data()), ws_fragment.size())))
                    return false;
                if (!receive_application(ws_fragment.data(), ws_fragment.size()))
                    return false;
                ws_fragment.clear();
                ws_fragment_opcode = 0;
            }
            continue;
        }
        if (opcode != 1 && opcode != 2)
            return false;
        if (ws_fragment_opcode != 0)
            return false;
        if (final) {
            if (opcode == 1 && !nk::platform::valid_utf8(std::string_view(
                                   reinterpret_cast<const char *>(payload.data()), payload.size())))
                return false;
            if (!receive_application(payload.data(), payload.size()))
                return false;
        } else {
            ws_fragment_opcode = opcode;
            ws_fragment = std::move(payload);
        }
    }
    return true;
}

bool TransportResource::read_socket() noexcept {
    // A local transport on Windows reads in pump_local_pipe.
    if (options.kind == NK_TRANSPORT_UDP && udp_server) {
        std::array<uint8_t, read_chunk> bytes{};
        sockaddr_storage peer{};
        socket_length_type peer_size = sizeof(peer);
#if defined(_WIN32)
        const int count = ::recvfrom(socket, reinterpret_cast<char *>(bytes.data()),
                                     static_cast<int>(bytes.size()), 0,
                                     reinterpret_cast<sockaddr *>(&peer), &peer_size);
#else
        const ssize_t count = ::recvfrom(socket, bytes.data(), bytes.size(), 0,
                                         reinterpret_cast<sockaddr *>(&peer), &peer_size);
#endif
        if (count > 0) {
            {
                std::lock_guard lock(mutex);
                std::memcpy(&udp_peer.storage, &peer, peer_size);
                udp_peer.size = peer_size;
                udp_peer_valid = true;
            }
            return receive_application(bytes.data(), static_cast<std::size_t>(count));
        }
        return count == 0 || socket_would_block(socket_error()) ||
               socket_interrupted(socket_error());
    }

    std::array<uint8_t, read_chunk> bytes{};
    std::size_t max_read = bytes.size();
    if (options.kind != NK_TRANSPORT_WEBSOCKET && options.kind != NK_TRANSPORT_UDP) {
        std::lock_guard lock(mutex);
        if (receive_paused_locked()) {
            read_paused = true;
            return true;
        }
        const uint64_t avail = options.receive_buffer_size - incoming_bytes;
        max_read = static_cast<std::size_t>(std::min<uint64_t>(max_read, avail));
    }
#if defined(_WIN32)
    const int count =
        ::recv(socket, reinterpret_cast<char *>(bytes.data()), static_cast<int>(max_read), 0);
#else
    const ssize_t count = ::recv(socket, bytes.data(), max_read, 0);
#endif
    if (count > 0) {
        if (options.kind == NK_TRANSPORT_WEBSOCKET) {
            ws_last_rx = clock_type::now();
            ws_ping_in_flight = false;
            wire_input.insert(wire_input.end(), bytes.begin(),
                              bytes.begin() + static_cast<std::ptrdiff_t>(count));
            return parse_websocket_frames();
        }
        return receive_application(bytes.data(), static_cast<std::size_t>(count));
    }
    if (count == 0)
        return false;
    if (socket_interrupted(socket_error()) || socket_would_block(socket_error()))
        return true;
    return false;
}

bool TransportResource::write_socket() noexcept {
    std::unique_lock lock(mutex);
    while (!outgoing.empty()) {
        auto &chunk = outgoing.front();
        const auto remaining = chunk.size() - outgoing_offset;
        // A local transport on Windows writes in pump_local_pipe.
        lock.unlock();
#if defined(_WIN32)
        int sent = 0;
        if (options.kind == NK_TRANSPORT_UDP && udp_server && udp_peer_valid) {
            sent = ::sendto(socket, reinterpret_cast<const char *>(chunk.data() + outgoing_offset),
                            static_cast<int>(remaining), 0,
                            reinterpret_cast<const sockaddr *>(&udp_peer.storage), udp_peer.size);
        } else {
            sent = ::send(socket, reinterpret_cast<const char *>(chunk.data() + outgoing_offset),
                          static_cast<int>(remaining), 0);
        }
#else
        const ssize_t sent =
            options.kind == NK_TRANSPORT_UDP && udp_server && udp_peer_valid
                ? ::sendto(socket, chunk.data() + outgoing_offset, remaining, 0,
                           reinterpret_cast<const sockaddr *>(&udp_peer.storage), udp_peer.size)
                : ::send(socket, chunk.data() + outgoing_offset, remaining, send_flags);
#endif
        const auto error = sent < 0 ? socket_error() : 0;
        lock.lock();
        if (sent > 0) {
            outgoing_offset += static_cast<std::size_t>(sent);
            if (outgoing_offset == chunk.size()) {
                outgoing_bytes -= chunk.size();
                outgoing.pop_front();
                outgoing_offset = 0;
            }
            continue;
        }
        if (sent < 0 && (socket_would_block(error) || socket_interrupted(error)))
            return true;
        return false;
    }
    const bool notify = !writable_event_pending;
    lock.unlock();
    if (notify)
        emit_writable();
    return true;
}

nk_result TransportResource::open_client_socket() noexcept {
    socket_type connected = invalid_socket;
#if defined(NK_SECURE_WEBSOCKET_STREAM)
    if (secure_client()) {
        std::unique_ptr<nk::transport::TlsStream> stream;
        int local = -1;
        const auto result = nk::transport::open_tls_stream(
            secure_endpoint(options), stopping, stream, local, &tls_cancel_mutex, &tls_dial_cancel);
        if (result != NK_OK)
            return result;
        tls_stream = std::move(stream);
        std::lock_guard lock(socket_mutex);
        socket = local;
        return NK_OK;
    }
#endif
    const auto result = connect_socket(options, connected, stopping, wakeup);
    if (result != NK_OK)
        return result;
    std::lock_guard lock(socket_mutex);
    socket = connected;
    return NK_OK;
}

nk_result TransportResource::websocket_handshake() noexcept {
    if (server_side) {
        std::string request;
        if (!read_http_headers(request))
            return NK_TRANSPORT_ERROR_PROTOCOL;
        const auto key = header_value(request, "sec-websocket-key");
        const auto upgrade = header_value(request, "upgrade");
        const auto connection = header_value(request, "connection");
        if (request.rfind("GET ", 0) != 0 || key.empty() ||
            !header_has_token(upgrade, "websocket") || !header_has_token(connection, "upgrade"))
            return NK_TRANSPORT_ERROR_PROTOCOL;
        const auto accept = websocket_accept(key);
        const auto offered = header_value(request, "sec-websocket-protocol");
        std::string selected;
        for (std::size_t start = 0; start < offered.size() && selected.empty();) {
            const auto end = offered.find(',', start);
            auto token = std::string_view(offered).substr(
                start, end == std::string::npos ? end : end - start);
            while (!token.empty() && token.front() == ' ')
                token.remove_prefix(1);
            while (!token.empty() && token.back() == ' ')
                token.remove_suffix(1);
            if (!token.empty() && header_has_token(options.subprotocols, token))
                selected.assign(token);
            if (end == std::string::npos)
                break;
            start = end + 1;
        }
        if (!offered.empty() && !options.subprotocols.empty() && selected.empty())
            return NK_TRANSPORT_ERROR_PROTOCOL;
        std::string response = "HTTP/1.1 101 Switching Protocols\r\n"
                               "Upgrade: websocket\r\n"
                               "Connection: Upgrade\r\n"
                               "Sec-WebSocket-Accept: " +
                               accept + "\r\n";
        if (!selected.empty())
            response += "Sec-WebSocket-Protocol: " + selected + "\r\n";
        response += "\r\n";
        if (!send_all(socket, response.data(), response.size(), options.timeout_ms, stopping))
            return NK_TRANSPORT_ERROR_CONNECTION;
        if (!parse_websocket_frames())
            return static_cast<nk_result>(NK_TRANSPORT_ERROR_PROTOCOL);
        return NK_OK;
    }

    std::array<uint8_t, 16> nonce{};
    if (!fill_random_bytes(nonce.data(), nonce.size()))
        return NK_ERROR_UNKNOWN;
    const std::string key = base64(nonce.data(), nonce.size());
    const std::string host = options.host + ":" + std::to_string(options.port);
    std::string request = "GET " + options.path +
                          " HTTP/1.1\r\n"
                          "Host: " +
                          host +
                          "\r\n"
                          "Upgrade: websocket\r\n"
                          "Connection: Upgrade\r\n"
                          "Sec-WebSocket-Key: " +
                          key +
                          "\r\n"
                          "Sec-WebSocket-Version: 13\r\n";
    if (!options.subprotocols.empty())
        request += "Sec-WebSocket-Protocol: " + options.subprotocols + "\r\n";
    request += "\r\n";
    if (!send_all(socket, request.data(), request.size(), options.timeout_ms, stopping))
        return NK_TRANSPORT_ERROR_CONNECTION;
    std::string response;
    if (!read_http_headers(response))
        return NK_TRANSPORT_ERROR_PROTOCOL;
    const auto selected = header_value(response, "sec-websocket-protocol");
    if (response.rfind("HTTP/1.1 101", 0) != 0 ||
        !header_has_token(header_value(response, "upgrade"), "websocket") ||
        !header_has_token(header_value(response, "connection"), "upgrade") ||
        header_value(response, "sec-websocket-accept") != websocket_accept(key) ||
        (!selected.empty() && !header_has_token(options.subprotocols, selected)))
        return NK_TRANSPORT_ERROR_PROTOCOL;
    if (!parse_websocket_frames())
        return static_cast<nk_result>(NK_TRANSPORT_ERROR_PROTOCOL);
    return NK_OK;
}

void TransportResource::finish(nk_result result) noexcept {
    {
        std::lock_guard lock(mutex);
        if (state == State::closed)
            return;
        state = State::closed;
        terminal_result = result;
    }
    {
        std::lock_guard lock(socket_mutex);
        shutdown_socket(socket);
        close_socket(socket);
        socket = invalid_socket;
#if defined(_WIN32)
        close_pipe(pipe);
        pipe = invalid_pipe;
#endif
    }
#if defined(NK_SECURE_WEBSOCKET_STREAM)
    /* Its end of the pair is closed: the stream's pump stops and the TLS session closes. */
    tls_stream.reset();
#endif
    if (!closed_by_owner.load(std::memory_order_acquire)) {
        if (result != NK_OK && result != NK_TRANSPORT_ERROR_CANCELED)
            (void)emit_simple(NK_EVENT_TRANSPORT_FAILED, handle, result);
        (void)emit_simple(NK_EVENT_TRANSPORT_CLOSED, handle,
                          result == NK_OK ? NK_TRANSPORT_ERROR_CLOSED : result);
    }
}

#if defined(NK_SECURE_WEBSOCKET_MESSAGES)
void TransportResource::send_secure_messages(nk::transport::SecureWebSocket &secure,
                                             std::atomic<bool> &failed,
                                             std::atomic<bool> &timed_out) noexcept {
    name_transport_thread("nk.send", options);
    const bool text = (options.flags & NK_TRANSPORT_TEXT) != 0;
    bool ping_supported = true;
    for (;;) {
        std::vector<uint8_t> payload;
        bool have_payload = false;
        bool drained = false;
        bool should_ping = false;
        {
            std::unique_lock lock(mutex);
            auto ready = [&] {
                return secure_sender_stop || stopping.load(std::memory_order_acquire) ||
                       !outgoing.empty();
            };
            if (ping_supported)
                condition.wait_for(lock, ws_keepalive_pong_timeout, ready);
            else
                condition.wait(lock, ready);
            if (secure_sender_stop || stopping.load(std::memory_order_acquire))
                return;
            if (ping_supported && !secure_read_paused.load(std::memory_order_acquire)) {
                const int64_t idle_ms =
                    steady_now_ms() - secure_last_rx_ms.load(std::memory_order_acquire);
                if (idle_ms >=
                    std::chrono::duration_cast<std::chrono::milliseconds>(ws_keepalive_idle)
                        .count())
                    should_ping = true;
            }
            if (!should_ping && !outgoing.empty()) {
                payload = std::move(outgoing.front());
                outgoing.pop_front();
                outgoing_bytes -= payload.size();
                drained = outgoing.empty();
                have_payload = true;
            }
        }
        if (should_ping) {
            const auto pong_ms = static_cast<uint32_t>(
                std::chrono::duration_cast<std::chrono::milliseconds>(ws_keepalive_pong_timeout)
                    .count());
            const auto ping_result = secure.ping(pong_ms);
            if (ping_result == NK_OK) {
                secure_last_rx_ms.store(steady_now_ms(), std::memory_order_release);
            } else if (ping_result == NK_ERROR_UNSUPPORTED) {
                ping_supported = false;
            } else if (!stopping.load(std::memory_order_acquire)) {
                if (ping_result == NK_TRANSPORT_ERROR_TIMEOUT)
                    timed_out.store(true, std::memory_order_release);
                else
                    failed.store(true, std::memory_order_release);
                {
                    std::lock_guard lock(mutex);
                    secure_failed = true;
                }
                condition.notify_all();
                secure.cancel();
                return;
            }
            continue;
        }
        if (!have_payload)
            continue;
        if (secure.send(payload.data(), payload.size(), text) != NK_OK) {
            failed.store(true, std::memory_order_release);
            {
                std::lock_guard lock(mutex);
                secure_failed = true;
            }
            condition.notify_all();
            secure.cancel();
            return;
        }
        if (drained)
            emit_writable();
    }
}

void TransportResource::run_secure_websocket() noexcept {
    std::shared_ptr<nk::transport::SecureWebSocket> secure(
        nk::transport::create_secure_websocket());
    if (!secure) {
        finish(NK_ERROR_UNSUPPORTED);
        return;
    }
    {
        std::lock_guard lock(secure_mutex);
        secure_socket = secure;
    }
    /* stop_and_join may have run before the socket was published. */
    if (stopping.load(std::memory_order_acquire))
        secure->cancel();
    auto result = secure->connect(secure_endpoint(options));
    if (result == NK_OK) {
        bool stopped = false;
        secure_last_rx_ms.store(steady_now_ms(), std::memory_order_release);
        {
            std::lock_guard lock(mutex);
            stopped = stopping.load(std::memory_order_acquire);
            if (!stopped) {
                secure_failed = false;
                state = State::open;
            }
        }
        if (stopped) {
            secure->cancel();
        } else {
            emit_connected();
            emit_writable();
            std::atomic<bool> send_failed{false};
            std::atomic<bool> send_timed_out{false};
            std::thread sender;
#if NK_ENABLE_NO_EXCEPTIONS
            sender =
                std::thread([&] { send_secure_messages(*secure, send_failed, send_timed_out); });
#else
            try {
                sender = std::thread(
                    [&] { send_secure_messages(*secure, send_failed, send_timed_out); });
            } catch (...) {
                result = NK_ERROR_OUT_OF_MEMORY;
            }
#endif
            std::vector<uint8_t> message;
            while (result == NK_OK) {
                result = secure->receive(message, max_message);
                if (result == NK_OK) {
                    secure_last_rx_ms.store(steady_now_ms(), std::memory_order_release);
                    if (!receive_application_blocking(message.data(), message.size()))
                        result = receive_overflow.load(std::memory_order_acquire)
                                     ? NK_TRANSPORT_ERROR_RECEIVE_OVERFLOW
                                     : NK_TRANSPORT_ERROR_CLOSED;
                    else
                        secure_last_rx_ms.store(steady_now_ms(), std::memory_order_release);
                }
            }
            secure->cancel();
            {
                std::lock_guard lock(mutex);
                secure_sender_stop = true;
            }
            condition.notify_all();
            if (sender.joinable())
                sender.join();
            if (send_timed_out.load(std::memory_order_acquire))
                result = NK_TRANSPORT_ERROR_TIMEOUT;
            else if (send_failed.load(std::memory_order_acquire))
                result = NK_TRANSPORT_ERROR_CONNECTION;
        }
    }
    {
        std::lock_guard lock(secure_mutex);
        secure_socket.reset();
    }
    finish(stopping.load(std::memory_order_acquire) ? NK_TRANSPORT_ERROR_CANCELED : result);
}
#endif

void TransportResource::run() noexcept {
#if defined(NK_SECURE_WEBSOCKET_MESSAGES)
    if (platform_websocket()) {
        run_secure_websocket();
        return;
    }
#endif
    nk_result result = NK_OK;
    if (!server_side && !udp_server) {
#if defined(_WIN32)
        if (options.kind == NK_TRANSPORT_LOCAL) {
            uint64_t server_process = 0;
            result = connect_local_pipe(options, pipe, server_process, stopping);
            peer_process.store(server_process, std::memory_order_release);
        } else
#endif
            result = open_client_socket();
#if !defined(_WIN32)
        if (result == NK_OK && options.kind == NK_TRANSPORT_LOCAL)
            peer_process.store(local_peer_process(socket), std::memory_order_release);
#endif
        if (result == NK_OK && options.kind == NK_TRANSPORT_WEBSOCKET)
            result = websocket_handshake();
    } else if (server_side && options.kind == NK_TRANSPORT_WEBSOCKET) {
        result = websocket_handshake();
    }
    if (result != NK_OK) {
        finish(result);
        return;
    }
    ws_last_rx = clock_type::now();
    ws_ping_in_flight = false;
    bool stopped = false;
    {
        std::lock_guard lock(mutex);
        stopped = stopping.load(std::memory_order_acquire);
        if (!stopped)
            state = State::open;
    }
    if (stopped) {
        finish(NK_TRANSPORT_ERROR_CANCELED);
        return;
    }
    emit_connected();
    emit_writable();

    while (!stopping.load(std::memory_order_acquire)) {
        if (!flush_pending_incoming()) {
            result = NK_TRANSPORT_ERROR_CLOSED;
            break;
        }
        if (!has_pending_incoming && options.kind == NK_TRANSPORT_WEBSOCKET &&
            !wire_input.empty()) {
            if (!parse_websocket_frames()) {
                result = receive_overflow.load(std::memory_order_acquire)
                             ? NK_TRANSPORT_ERROR_RECEIVE_OVERFLOW
                             : NK_TRANSPORT_ERROR_CLOSED;
                break;
            }
        }
        bool has_output = false;
        bool want_read = true;
        {
            std::lock_guard lock(mutex);
            has_output = !outgoing.empty();
            want_read = !has_pending_incoming && !receive_paused_locked();
            read_paused = !want_read;
        }
        if (!server_side && options.kind == NK_TRANSPORT_WEBSOCKET) {
            const auto now = clock_type::now();
            if (!want_read) {
                /* Do not time out while intentionally paused on local receive backpressure. */
                ws_last_rx = now;
                ws_ping_in_flight = false;
            } else if (!ws_ping_in_flight) {
                if (now - ws_last_rx >= ws_keepalive_idle) {
                    queue_control(*this, 9, nullptr, 0);
                    ws_ping_in_flight = true;
                    ws_ping_sent_at = now;
                    std::lock_guard lock(mutex);
                    has_output = !outgoing.empty();
                }
            } else if (now - ws_ping_sent_at >= ws_keepalive_pong_timeout) {
                result = NK_TRANSPORT_ERROR_TIMEOUT;
                break;
            }
        }
#if defined(_WIN32)
        if (options.kind == NK_TRANSPORT_LOCAL) {
            result = pump_local_pipe();
            if (result != NK_OK)
                break;
            continue;
        }
#endif
        const auto ready = wait_socket(socket, want_read, has_output, 100, wakeup.reader());
        if (stopping.load(std::memory_order_acquire))
            break;
        if (ready < 0) {
            result = NK_TRANSPORT_ERROR_CONNECTION;
            break;
        }
        if ((ready & 4) != 0)
            wakeup.drain();
        if (want_read && (ready & 1) != 0 && !read_socket()) {
            result = receive_overflow.load(std::memory_order_acquire)
                         ? NK_TRANSPORT_ERROR_RECEIVE_OVERFLOW
                         : NK_TRANSPORT_ERROR_CLOSED;
            break;
        }
        if (has_output && (ready & 2) != 0 && !write_socket()) {
            result = NK_TRANSPORT_ERROR_CONNECTION;
            break;
        }
    }
#if defined(_WIN32)
    if (options.kind == NK_TRANSPORT_LOCAL)
        cancel_local_pipe_io();
#endif
    if (stopping.load(std::memory_order_acquire))
        result = NK_TRANSPORT_ERROR_CANCELED;
    finish(result);
}

#if defined(_WIN32)
nk_result TransportResource::finish_local_read(DWORD count) noexcept {
    if (count == 0 || receive_application(pipe_read_buffer.data(), count))
        return NK_OK;
    return receive_overflow.load(std::memory_order_acquire) ? NK_TRANSPORT_ERROR_RECEIVE_OVERFLOW
                                                            : NK_TRANSPORT_ERROR_CLOSED;
}

void TransportResource::finish_local_write(DWORD sent) noexcept {
    std::unique_lock lock(mutex);
    if (!outgoing.empty()) {
        outgoing_offset += sent;
        if (outgoing_offset >= outgoing.front().size()) {
            outgoing_bytes -= outgoing.front().size();
            outgoing.pop_front();
            outgoing_offset = 0;
        }
    }
    const bool notify = outgoing.empty() && !writable_event_pending;
    lock.unlock();
    if (notify)
        emit_writable();
}

/**
 * One turn of a local transport's worker: keeps one overlapped read posted and one write in
 * flight, then sleeps until either completes, wake_service sets `pipe_wake` (a send or a stop),
 * or 100 ms pass. The pipe is never polled, so an idle connection costs no wakeups.
 */
nk_result TransportResource::pump_local_pipe() noexcept {
    const auto pipe_error = [](DWORD error) {
        return error == ERROR_BROKEN_PIPE || error == ERROR_PIPE_NOT_CONNECTED ||
                       error == ERROR_NO_DATA || error == ERROR_HANDLE_EOF
                   ? NK_TRANSPORT_ERROR_CLOSED
                   : NK_TRANSPORT_ERROR_CONNECTION;
    };
    // Collect any overlapped read or write that completed before posting new I/O, so neither
    // direction can starve the other when the opposite direction completes synchronously.
    const auto finish_pending_read = [&]() -> nk_result {
        if (!read_pending || WaitForSingleObject(pipe_read_event, 0) != WAIT_OBJECT_0)
            return NK_OK;
        read_pending = false;
        DWORD received = 0;
        if (!GetOverlappedResult(pipe, &read_overlapped, &received, FALSE))
            return pipe_error(GetLastError());
        return finish_local_read(received);
    };
    const auto finish_pending_write = [&]() -> nk_result {
        if (!write_pending || WaitForSingleObject(pipe_write_event, 0) != WAIT_OBJECT_0)
            return NK_OK;
        write_pending = false;
        DWORD sent = 0;
        if (!GetOverlappedResult(pipe, &write_overlapped, &sent, FALSE))
            return pipe_error(GetLastError());
        finish_local_write(sent);
        return NK_OK;
    };
    if (const auto read_result = finish_pending_read(); read_result != NK_OK)
        return read_result;
    if (const auto written = finish_pending_write(); written != NK_OK)
        return written;
    // A read or write that completes synchronously leaves no pending I/O in that direction: both
    // directions still get a chance to run before the worker loops back without waiting.
    bool read_done = false;
    bool write_done = false;
    bool can_post_read = false;
    {
        std::lock_guard lock(mutex);
        can_post_read = !has_pending_incoming && !receive_paused_locked();
        read_paused = !can_post_read;
    }
    if (!read_pending && can_post_read) {
        ResetEvent(pipe_read_event);
        read_overlapped = OVERLAPPED{};
        read_overlapped.hEvent = pipe_read_event;
        if (ReadFile(pipe, pipe_read_buffer.data(), static_cast<DWORD>(pipe_read_buffer.size()),
                     nullptr, &read_overlapped)) {
            DWORD count = 0;
            if (!GetOverlappedResult(pipe, &read_overlapped, &count, FALSE))
                return pipe_error(GetLastError());
            const auto result = finish_local_read(count);
            if (result != NK_OK)
                return result;
            if (count > 0)
                read_done = true;
        } else {
            const DWORD error = GetLastError();
            if (error != ERROR_IO_PENDING)
                return pipe_error(error);
            read_pending = true;
        }
    }
    if (!write_pending) {
        std::unique_lock lock(mutex);
        if (!outgoing.empty()) {
            const auto &chunk = outgoing.front();
            const std::size_t amount =
                std::min(chunk.size() - outgoing_offset, pipe_write_buffer.size());
            std::memcpy(pipe_write_buffer.data(), chunk.data() + outgoing_offset, amount);
            lock.unlock();
            ResetEvent(pipe_write_event);
            write_overlapped = OVERLAPPED{};
            write_overlapped.hEvent = pipe_write_event;
            if (WriteFile(pipe, pipe_write_buffer.data(), static_cast<DWORD>(amount), nullptr,
                          &write_overlapped)) {
                DWORD sent = 0;
                if (!GetOverlappedResult(pipe, &write_overlapped, &sent, FALSE))
                    return pipe_error(GetLastError());
                finish_local_write(sent);
                write_done = true;
            } else {
                const DWORD error = GetLastError();
                if (error != ERROR_IO_PENDING)
                    return pipe_error(error);
                write_pending = true;
            }
        }
    }
    if (read_done || write_done)
        return NK_OK;
    HANDLE waits[3];
    DWORD count = 0;
    waits[count++] = pipe_wake;
    if (read_pending)
        waits[count++] = pipe_read_event;
    if (write_pending)
        waits[count++] = pipe_write_event;
    const DWORD waited = WaitForMultipleObjects(count, waits, FALSE, 100);
    if (waited == WAIT_FAILED)
        return NK_TRANSPORT_ERROR_CONNECTION;
    if (stopping.load(std::memory_order_acquire))
        return NK_OK;
    if (const auto read_result = finish_pending_read(); read_result != NK_OK)
        return read_result;
    return finish_pending_write();
}

/** Ends the worker's overlapped operations before the pipe and their buffers go away. */
void TransportResource::cancel_local_pipe_io() noexcept {
    if (pipe == invalid_pipe || (!read_pending && !write_pending))
        return;
    CancelIoEx(pipe, nullptr);
    DWORD ignored = 0;
    if (read_pending)
        GetOverlappedResult(pipe, &read_overlapped, &ignored, TRUE);
    if (write_pending)
        GetOverlappedResult(pipe, &write_overlapped, &ignored, TRUE);
    read_pending = false;
    write_pending = false;
}
#endif

void ListenerResource::emit_failure(nk_result result) noexcept {
    (void)emit_simple(NK_EVENT_TRANSPORT_FAILED, handle, result);
}

void ListenerResource::run() noexcept {
#if defined(_WIN32)
    if (options.kind == NK_TRANSPORT_LOCAL) {
        if (!connect_event || !stop_event) {
            emit_failure(NK_TRANSPORT_ERROR_CONNECTION);
            return;
        }
        while (!stopping.load(std::memory_order_acquire)) {
            const auto current = pipe;
            if (current == invalid_pipe) {
                emit_failure(NK_TRANSPORT_ERROR_CONNECTION);
                return;
            }
            // Overlapped: the thread sleeps until a client connects or stop_event is signalled,
            // waking immediately on close with no polling.
            OVERLAPPED overlapped{};
            overlapped.hEvent = connect_event;
            ResetEvent(connect_event);
            BOOL connected = ConnectNamedPipe(current, &overlapped);
            DWORD error = connected ? ERROR_SUCCESS : GetLastError();
            if (!connected && error == ERROR_IO_PENDING) {
                DWORD ignored = 0;
                HANDLE waits[2] = {connect_event, stop_event};
                const DWORD waited = WaitForMultipleObjects(2, waits, FALSE, INFINITE);
                if (waited != WAIT_OBJECT_0 || stopping.load(std::memory_order_acquire)) {
                    // Always cancel and wait for the pending overlapped operation to finish before
                    // the stack-local OVERLAPPED goes out of scope (on stop or WAIT_FAILED).
                    CancelIoEx(current, &overlapped);
                    GetOverlappedResult(current, &overlapped, &ignored, TRUE);
                    if (!stopping.load(std::memory_order_acquire))
                        emit_failure(NK_TRANSPORT_ERROR_CONNECTION);
                    return;
                }
                connected = GetOverlappedResult(current, &overlapped, &ignored, TRUE);
                error = connected ? ERROR_SUCCESS : GetLastError();
            }
            if (!connected && error != ERROR_PIPE_CONNECTED) {
                if (stopping.load(std::memory_order_acquire))
                    return;
                emit_failure(NK_TRANSPORT_ERROR_CONNECTION);
                return;
            }
            if (stopping.load(std::memory_order_acquire))
                return;
            auto transport = std::make_shared<TransportResource>();
            transport->options = options;
            transport->generation = generation;
            transport->server_side = true;
            transport->listener = shared_from_this();
            transport->listener_handle = handle;
            transport->pipe = current;
            ULONG client_process = 0;
            if (GetNamedPipeClientProcessId(current, &client_process))
                transport->peer_process.store(client_process, std::memory_order_release);
            pipe = create_local_pipe(options.path);
            if (pipe == invalid_pipe) {
                transport->pipe = invalid_pipe;
                close_pipe(current);
                emit_failure(NK_TRANSPORT_ERROR_CONNECTION);
                return;
            }
            if (!transport->prepare()) {
                close_pipe(transport->pipe);
                transport->pipe = invalid_pipe;
                continue;
            }
            const auto transport_handle =
                nk::core::handles().insert(nk::core::ResourceType::transport, transport);
            transport->handle = static_cast<nk_transport>(transport_handle);
            if (transport_handle == NK_INVALID_HANDLE || !transport->start()) {
                if (transport_handle != NK_INVALID_HANDLE)
                    nk::core::handles().erase(transport_handle, nk::core::ResourceType::transport);
                close_pipe(transport->pipe);
                transport->pipe = invalid_pipe;
                continue;
            }
        }
        return;
    }
#endif
    if (options.kind == NK_TRANSPORT_UDP) {
        for (;;) {
            if (stopping.load(std::memory_order_acquire))
                return;
            const auto ready = wait_socket(socket, true, false, 100);
            if (ready < 0) {
                emit_failure(NK_TRANSPORT_ERROR_CONNECTION);
                return;
            }
            if (ready == 0)
                continue;
            std::array<uint8_t, max_udp_datagram> probe{};
            sockaddr_storage peer{};
            socket_length_type peer_size = sizeof(peer);
#if defined(_WIN32)
            const int count = ::recvfrom(socket, reinterpret_cast<char *>(probe.data()),
                                         static_cast<int>(probe.size()), MSG_PEEK,
                                         reinterpret_cast<sockaddr *>(&peer), &peer_size);
#else
            const ssize_t count = ::recvfrom(socket, probe.data(), probe.size(), MSG_PEEK,
                                             reinterpret_cast<sockaddr *>(&peer), &peer_size);
#endif
            if (count < 0) {
                if (socket_would_block(socket_error()) || socket_interrupted(socket_error()))
                    continue;
                emit_failure(NK_TRANSPORT_ERROR_CONNECTION);
                return;
            }
            auto transport = std::make_shared<TransportResource>();
            transport->options = options;
            transport->generation = generation;
            transport->server_side = true;
            transport->udp_server = true;
            transport->listener = shared_from_this();
            transport->listener_handle = handle;
            transport->udp_peer.storage = peer;
            transport->udp_peer.size = peer_size;
            transport->udp_peer_valid = true;
            transport->socket = socket;
            socket = invalid_socket;
            if (!transport->prepare()) {
                close_socket(transport->socket);
                transport->socket = invalid_socket;
                emit_failure(NK_ERROR_OUT_OF_MEMORY);
                return;
            }
            const auto transport_handle =
                nk::core::handles().insert(nk::core::ResourceType::transport, transport);
            transport->handle = static_cast<nk_transport>(transport_handle);
            if (transport_handle == NK_INVALID_HANDLE || !transport->start()) {
                if (transport_handle != NK_INVALID_HANDLE)
                    nk::core::handles().erase(transport_handle, nk::core::ResourceType::transport);
                close_socket(transport->socket);
                transport->socket = invalid_socket;
                emit_failure(NK_ERROR_OUT_OF_MEMORY);
                return;
            }
            return;
        }
    }

    while (!stopping.load(std::memory_order_acquire)) {
        const auto ready = wait_socket(socket, true, false, 100);
        if (stopping.load(std::memory_order_acquire))
            return;
        if (ready < 0) {
            emit_failure(NK_TRANSPORT_ERROR_CONNECTION);
            return;
        }
        if (ready == 0)
            continue;
        sockaddr_storage address{};
        socket_length_type address_size = sizeof(address);
        const auto accepted_socket =
            ::accept(socket, reinterpret_cast<sockaddr *>(&address), &address_size);
        if (accepted_socket == invalid_socket) {
            if (socket_would_block(socket_error()) || socket_interrupted(socket_error()))
                continue;
            emit_failure(NK_TRANSPORT_ERROR_CONNECTION);
            return;
        }
#if !defined(_WIN32)
        if (options.kind == NK_TRANSPORT_LOCAL && !local_peer_is_current_user(accepted_socket)) {
            close_socket(accepted_socket);
            continue;
        }
#endif
        if (!set_nonblocking(accepted_socket)) {
            close_socket(accepted_socket);
            continue;
        }
        auto transport = std::make_shared<TransportResource>();
        transport->options = options;
        transport->generation = generation;
        transport->server_side = true;
        transport->listener = shared_from_this();
        transport->listener_handle = handle;
        transport->socket = accepted_socket;
#if !defined(_WIN32)
        if (options.kind == NK_TRANSPORT_LOCAL)
            transport->peer_process.store(local_peer_process(accepted_socket),
                                          std::memory_order_release);
#endif
        if (!transport->prepare()) {
            close_socket(accepted_socket);
            transport->socket = invalid_socket;
            continue;
        }
        const auto transport_handle =
            nk::core::handles().insert(nk::core::ResourceType::transport, transport);
        transport->handle = static_cast<nk_transport>(transport_handle);
        if (transport_handle == NK_INVALID_HANDLE || !transport->start()) {
            if (transport_handle != NK_INVALID_HANDLE)
                nk::core::handles().erase(transport_handle, nk::core::ResourceType::transport);
            close_socket(accepted_socket);
            transport->socket = invalid_socket;
            continue;
        }
    }
}

} // namespace

namespace nk::transport {
nk_capabilities capabilities() noexcept {
    return NK_CAP_TRANSPORT;
}

bool subprotocol_offered(std::string_view offer, std::string_view token) noexcept {
    return header_has_token(offer, token);
}

#if !defined(NK_SECURE_WEBSOCKET_STREAM) && !defined(NK_SECURE_WEBSOCKET_MESSAGES)
bool secure_client_available() noexcept {
    return false;
}
#endif

void shutdown() noexcept {
    const auto listeners = nk::core::handles().handles_of_type(nk::core::ResourceType::listener);
    for (const auto handle : listeners) {
        if (auto listener = std::static_pointer_cast<ListenerResource>(
                nk::core::handles().get(handle, nk::core::ResourceType::listener))) {
            listener->stop_and_join();
            nk::core::handles().erase(handle, nk::core::ResourceType::listener);
        }
    }
    const auto transports = nk::core::handles().handles_of_type(nk::core::ResourceType::transport);
    for (const auto handle : transports) {
        if (auto transport = std::static_pointer_cast<TransportResource>(
                nk::core::handles().get(handle, nk::core::ResourceType::transport))) {
            transport->stop_and_join();
            nk::core::handles().erase(handle, nk::core::ResourceType::transport);
        }
    }
    /* Wait briefly for any recently closed detached transport workers to finish before teardown. */
    auto &workers = active_workers();
    std::unique_lock lock(workers.mutex);
    workers.cv.wait_for(lock, std::chrono::seconds(2), [&] { return workers.count == 0; });
}
} // namespace nk::transport

extern "C" {

nk_result NK_CALL nk_transport_query_capabilities(nk_transport_kind kind,
                                                  nk_transport_capabilities *out_capabilities) {
    if (!out_capabilities)
        return fail(NK_ERROR_INVALID_ARGUMENT, "transport capability output is null");
    *out_capabilities = 0;
    if (!valid_kind(kind))
        return fail(NK_ERROR_INVALID_ARGUMENT, "transport kind is invalid");
#if defined(_WIN32)
    initialize_sockets();
    if (socket_start_result != 0 && kind != NK_TRANSPORT_LOCAL)
        return NK_OK;
#endif
    *out_capabilities = NK_TRANSPORT_CAP_CLIENT | NK_TRANSPORT_CAP_LISTENER;
    if (kind == NK_TRANSPORT_WEBSOCKET) {
        *out_capabilities |= NK_TRANSPORT_CAP_SUBPROTOCOL;
        if (nk::transport::secure_client_available())
            *out_capabilities |= NK_TRANSPORT_CAP_SECURE_CLIENT;
    }
    return NK_OK;
}

nk_result NK_CALL nk_transport_connect(const nk_transport_options *options,
                                       nk_transport *out_transport) {
    return nk::core::result_boundary("transport connect", [&]() -> nk_result {
        if (const auto thread = nk::core::require_ui_thread(); thread != NK_OK)
            return thread;
        if (!out_transport)
            return fail(NK_ERROR_INVALID_ARGUMENT, "transport output is null");
        *out_transport = NK_INVALID_HANDLE;
        TransportOptions copied;
        if (!copy_options(options, copied, false))
            return fail(NK_ERROR_INVALID_ARGUMENT, "transport options are invalid");
        if ((copied.flags & NK_TRANSPORT_SECURE) != 0 && !nk::transport::secure_client_available())
            return fail(NK_ERROR_UNSUPPORTED, "secure WebSocket clients are unavailable: this "
                                              "system provides no TLS client NativeKit can use");
        auto transport = std::make_shared<TransportResource>();
        transport->options = std::move(copied);
        transport->generation = nk::core::runtime_generation();
        if (!transport->prepare())
            return fail(NK_ERROR_OUT_OF_MEMORY, "transport worker creation failed");
        const auto handle =
            nk::core::handles().insert(nk::core::ResourceType::transport, transport);
        if (handle == NK_INVALID_HANDLE)
            return fail(NK_ERROR_OUT_OF_MEMORY, "transport handle allocation failed");
        transport->handle = static_cast<nk_transport>(handle);
        nk::core::register_runtime_shutdown_hook(&nk::transport::shutdown);
        if (!transport->start()) {
            nk::core::handles().erase(handle, nk::core::ResourceType::transport);
            return fail(NK_ERROR_OUT_OF_MEMORY, "transport worker creation failed");
        }
        *out_transport = transport->handle;
        return NK_OK;
    });
}

nk_result NK_CALL nk_transport_listen(const nk_transport_options *options,
                                      nk_listener *out_listener) {
    return nk::core::result_boundary("transport listen", [&]() -> nk_result {
        if (const auto thread = nk::core::require_ui_thread(); thread != NK_OK)
            return thread;
        if (!out_listener)
            return fail(NK_ERROR_INVALID_ARGUMENT, "listener output is null");
        *out_listener = NK_INVALID_HANDLE;
        if (options && options->struct_size >= NK_TRANSPORT_OPTIONS_V1_SIZE &&
            (options->flags & NK_TRANSPORT_SECURE) != 0)
            return fail(NK_ERROR_UNSUPPORTED,
                        "secure transport listeners are unsupported by this backend");
        TransportOptions copied;
        if (!copy_options(options, copied, true))
            return fail(NK_ERROR_INVALID_ARGUMENT, "listener options are invalid");
        auto listener = std::make_shared<ListenerResource>();
        listener->options = std::move(copied);
        listener->generation = nk::core::runtime_generation();
        nk_result result = NK_OK;
#if defined(_WIN32)
        if (listener->options.kind == NK_TRANSPORT_LOCAL) {
            listener->pipe = create_local_pipe(listener->options.path, true);
            if (listener->pipe == invalid_pipe) {
                // Another process holds the name: never share it.
                const DWORD error = GetLastError();
                result = error == ERROR_ACCESS_DENIED || error == ERROR_PIPE_BUSY
                             ? NK_TRANSPORT_ERROR_ADDRESS_IN_USE
                             : NK_ERROR_PERMISSION_DENIED;
            }
        } else
#endif
            result =
                create_listener_socket(listener->options, listener->socket, listener->local_path);
        if (result != NK_OK)
            return fail(result, "listener socket creation failed");
        if (!listener->prepare()) {
            close_socket(listener->socket);
            listener->socket = invalid_socket;
#if defined(_WIN32)
            close_pipe(listener->pipe);
            listener->pipe = invalid_pipe;
#endif
            return fail(NK_ERROR_OUT_OF_MEMORY, "listener worker creation failed");
        }
        const auto handle = nk::core::handles().insert(nk::core::ResourceType::listener, listener);
        if (handle == NK_INVALID_HANDLE) {
            close_socket(listener->socket);
            listener->socket = invalid_socket;
#if defined(_WIN32)
            close_pipe(listener->pipe);
            listener->pipe = invalid_pipe;
#endif
            return fail(NK_ERROR_OUT_OF_MEMORY, "listener handle allocation failed");
        }
        listener->handle = static_cast<nk_listener>(handle);
        nk::core::register_runtime_shutdown_hook(&nk::transport::shutdown);
        if (!listener->start()) {
            nk::core::handles().erase(handle, nk::core::ResourceType::listener);
            close_socket(listener->socket);
            listener->socket = invalid_socket;
#if defined(_WIN32)
            close_pipe(listener->pipe);
            listener->pipe = invalid_pipe;
#endif
            return fail(NK_ERROR_OUT_OF_MEMORY, "listener worker creation failed");
        }
        *out_listener = listener->handle;
        return NK_OK;
    });
}

nk_result NK_CALL nk_transport_send(nk_transport handle, const void *data, uint64_t size) {
    return nk::core::result_boundary("transport send", [&]() -> nk_result {
        if (size != 0 && !data)
            return fail(NK_ERROR_INVALID_ARGUMENT, "transport data is null");
        if (size > max_message)
            return fail(NK_ERROR_PAYLOAD_TOO_LARGE, "transport payload is too large");
        auto transport = get_transport(handle);
        if (!transport)
            return fail(NK_ERROR_INVALID_HANDLE, "invalid transport handle");

#if NK_ENABLE_NO_EXCEPTIONS
        std::vector<uint8_t> payload(static_cast<std::size_t>(size));
#else
        std::vector<uint8_t> payload;
        try {
            payload.resize(static_cast<std::size_t>(size));
        } catch (...) {
            return fail(NK_ERROR_OUT_OF_MEMORY, "transport payload allocation failed");
        }
#endif
        if ((transport->options.flags & NK_TRANSPORT_TEXT) &&
            (!nk::platform::valid_utf8(std::string_view(size ? static_cast<const char *>(data) : "",
                                                        static_cast<std::size_t>(size))) ||
             (size && std::memchr(data, 0, size))))
            return fail(NK_ERROR_INVALID_ARGUMENT,
                        "WebSocket text must be UTF-8 without embedded NUL");
        if (size != 0)
            std::memcpy(payload.data(), data, static_cast<std::size_t>(size));
        if (transport->options.kind == NK_TRANSPORT_WEBSOCKET && !transport->platform_websocket())
            payload = websocket_frame(payload.data(), payload.size(), !transport->server_side,
                                      (transport->options.flags & NK_TRANSPORT_TEXT) ? 1 : 2);

        {
            std::lock_guard lock(transport->mutex);
            if (transport->state == TransportResource::State::closed)
                return fail(NK_ERROR_INVALID_REQUEST, "transport is closed");
            if (((transport->options.flags & NK_TRANSPORT_MESSAGES) &&
                 transport->outgoing.size() >= 1024) ||
                payload.size() > transport->options.send_buffer_size ||
                transport->outgoing_bytes > transport->options.send_buffer_size - payload.size())
                return fail(NK_ERROR_QUEUE_FULL, "transport send queue is full");
            transport->outgoing_bytes += payload.size();
            transport->outgoing.push_back(std::move(payload));
        }
        transport->condition.notify_all();
        transport->wake_service();
        return NK_OK;
    });
}

nk_result NK_CALL nk_transport_get_send_queue(nk_transport handle, uint64_t *out_queued_bytes,
                                              uint64_t *out_capacity) {
    return nk::core::result_boundary("transport get send queue", [&]() -> nk_result {
        if (!out_queued_bytes || !out_capacity)
            return fail(NK_ERROR_INVALID_ARGUMENT, "send queue output is null");
        *out_queued_bytes = 0;
        *out_capacity = 0;
        auto transport = get_transport(handle);
        if (!transport)
            return fail(NK_ERROR_INVALID_HANDLE, "invalid transport handle");
        std::lock_guard lock(transport->mutex);
        *out_queued_bytes = transport->outgoing_bytes;
        *out_capacity = transport->options.send_buffer_size;
        return NK_OK;
    });
}

nk_result NK_CALL nk_transport_get_peer_process(nk_transport handle, uint64_t *out_process_id) {
    return nk::core::result_boundary("transport get peer process", [&]() -> nk_result {
        if (!out_process_id)
            return fail(NK_ERROR_INVALID_ARGUMENT, "peer process output is null");
        *out_process_id = 0;
        auto transport = get_transport(handle);
        if (!transport)
            return fail(NK_ERROR_INVALID_HANDLE, "invalid transport handle");
        if (transport->options.kind != NK_TRANSPORT_LOCAL)
            return fail(NK_ERROR_UNSUPPORTED, "only local transports know their peer process");
        *out_process_id = transport->peer_process.load(std::memory_order_acquire);
        return *out_process_id == 0 ? fail(NK_ERROR_UNSUPPORTED, "peer process is unknown") : NK_OK;
    });
}

nk_result NK_CALL nk_transport_receive(nk_transport handle, void *data, uint64_t size,
                                       uint64_t *out_received) {
    return nk::core::result_boundary("transport receive", [&]() -> nk_result {
        if (!out_received || (size != 0 && !data))
            return fail(NK_ERROR_INVALID_ARGUMENT, "transport receive arguments are invalid");
        *out_received = 0;
        auto transport = get_transport(handle);
        if (!transport)
            return fail(NK_ERROR_INVALID_HANDLE, "invalid transport handle");
        bool should_wake = false;
        {
            std::lock_guard lock(transport->mutex);
            if (transport->incoming.empty()) {
                if (transport->state == TransportResource::State::closed)
                    return transport->terminal_result == NK_OK ? NK_OK : transport->terminal_result;
                return NK_TRANSPORT_ERROR_WOULD_BLOCK;
            }
            auto &chunk = transport->incoming.front();
            if ((transport->options.flags & NK_TRANSPORT_MESSAGES) && size < chunk.size()) {
                *out_received = chunk.size();
                return fail(NK_ERROR_PAYLOAD_TOO_LARGE,
                            "receive buffer cannot hold the complete message");
            }
            const auto amount = std::min<std::size_t>(static_cast<std::size_t>(size), chunk.size());
            if (amount != 0)
                std::memcpy(data, chunk.data(), amount);
            *out_received = amount;
            transport->incoming_bytes -= amount;
            if (amount == chunk.size()) {
                transport->incoming.pop_front();
            } else {
                chunk.erase(chunk.begin(), chunk.begin() + static_cast<std::ptrdiff_t>(amount));
            }
            if (transport->incoming.empty())
                transport->data_event_pending = false;
            if (transport->read_paused) {
                transport->read_paused = false;
                should_wake = true;
            }
            transport->condition.notify_all();
        }
        if (should_wake)
            transport->wake_service();
        return NK_OK;
    });
}

nk_result NK_CALL nk_transport_cancel(nk_transport handle) {
    return nk::core::result_boundary("transport cancel", [&]() -> nk_result {
        auto transport = get_transport(handle);
        if (!transport)
            return fail(NK_ERROR_INVALID_HANDLE, "invalid transport handle");
        {
            std::lock_guard lock(transport->mutex);
            if (transport->state == TransportResource::State::closed)
                return NK_OK;
        }
        transport->signal_stop(false);
        return NK_OK;
    });
}

nk_result NK_CALL nk_transport_close(nk_transport handle) {
    return nk::core::result_boundary("transport close", [&]() -> nk_result {
        auto transport = get_transport(handle);
        if (!transport)
            return fail(NK_ERROR_INVALID_HANDLE, "invalid transport handle");
        if (!nk::core::handles().erase(static_cast<nk_handle>(handle),
                                       nk::core::ResourceType::transport))
            return fail(NK_ERROR_INVALID_HANDLE, "invalid transport handle");
        transport->close_async();
        return NK_OK;
    });
}

nk_result NK_CALL nk_listener_close(nk_listener handle) {
    return nk::core::result_boundary("listener close", [&]() -> nk_result {
        auto listener = get_listener(handle);
        if (!listener)
            return fail(NK_ERROR_INVALID_HANDLE, "invalid listener handle");
        listener->stop_and_join();
        if (!nk::core::handles().erase(static_cast<nk_handle>(handle),
                                       nk::core::ResourceType::listener))
            return fail(NK_ERROR_INVALID_HANDLE, "invalid listener handle");
        return NK_OK;
    });
}

nk_result NK_CALL nk_transport_event_data(const nk_event *event,
                                          nk_transport_data_event *out_data) {
    if (!event || !out_data || out_data->struct_size < sizeof(*out_data) ||
        event->kind != NK_EVENT_TRANSPORT_DATA || !event->data ||
        event->data_size != sizeof(nk_transport_data_event))
        return fail(NK_ERROR_INVALID_ARGUMENT, "transport data event is invalid");
    std::memcpy(out_data, event->data, sizeof(*out_data));
    if (out_data->struct_size < sizeof(*out_data))
        return fail(NK_ERROR_INVALID_ARGUMENT, "transport data payload is malformed");
    out_data->struct_size = sizeof(*out_data);
    return NK_OK;
}

nk_result NK_CALL nk_transport_event_accepted(const nk_event *event,
                                              nk_transport_accepted_event *out_accepted) {
    if (!event || !out_accepted || out_accepted->struct_size < sizeof(*out_accepted) ||
        event->kind != NK_EVENT_TRANSPORT_ACCEPTED || !event->data ||
        event->data_size != sizeof(nk_transport_accepted_event))
        return fail(NK_ERROR_INVALID_ARGUMENT, "transport accepted event is invalid");
    std::memcpy(out_accepted, event->data, sizeof(*out_accepted));
    if (out_accepted->struct_size < sizeof(*out_accepted) || !valid_kind(out_accepted->kind) ||
        out_accepted->transport == NK_INVALID_HANDLE)
        return fail(NK_ERROR_INVALID_ARGUMENT, "transport accepted payload is malformed");
    out_accepted->struct_size = sizeof(*out_accepted);
    return NK_OK;
}

} // extern "C"

#endif
