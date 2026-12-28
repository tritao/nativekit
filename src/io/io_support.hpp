#pragma once

#include "core/error.hpp"
#include "core/event_queue.hpp"
#include "io/io_loop.hpp"
#include "nativekit_io.h"

#include <cstddef>
#include <cstdint>
#include <string_view>
#include <vector>

namespace nk::io_net {

constexpr std::uint64_t k_default_high_water_bytes = 256u * 1024u;
/* Keeps a write on top of a full buffer within uv_buf_t's 32-bit length. */
constexpr std::uint64_t k_max_transfer_bytes = 1024u * 1024u * 1024u;
constexpr std::uint32_t k_default_backlog = 512;
constexpr std::uint32_t k_default_max_pending = 128;
/* The largest buffer an idle connection keeps for its next bytes. */
constexpr std::size_t k_retained_buffer_bytes = 64u * 1024u;

nk_result fail(nk_result code, std::string_view message) noexcept;

/** Fails with libuv's message for a function that reports its result to the caller. */
nk_result fail_uv(int uv_error) noexcept;

/** The result for a libuv error. */
nk_result result_of(int uv_error) noexcept;

/** A high-water mark from an options field: 0 is the default. */
std::uint64_t high_water(std::uint64_t option) noexcept;

/** Announces something from the I/O thread; the loop wakes the application once for a batch. */
void post_event(nk_event_kind kind, nk_handle source, nk_result result = NK_OK) noexcept;
void post_event(nk::core::QueuedEvent event) noexcept;

nk_io_address address_of(const sockaddr *address) noexcept;
/** Parses an IP literal; false when `host` is not one. */
bool parse_literal(const char *host, std::uint16_t port, sockaddr_storage &out) noexcept;
/** The socket address for a caller's nk_io_address; false when it is not valid. */
bool socket_address(const nk_io_address *address, sockaddr_storage &out) noexcept;

/** The size a caller gave a struct, checked. */
template <typename Struct> bool valid_struct(const Struct *value) noexcept {
    return value && value->struct_size >= sizeof(Struct);
}

/** A buffer for one read on the I/O thread; release_read_buffer() follows in the read's callback.
 */
void allocate_read_buffer(uv_handle_t *handle, std::size_t suggested, uv_buf_t *buffer) noexcept;
void release_read_buffer(const uv_buf_t *buffer) noexcept;

/** Reports NK_ERROR_NOT_INITIALIZED, or starts the I/O loop. */
nk_result require_loop() noexcept;

void shutdown_streams() noexcept;
void shutdown_udp() noexcept;
void shutdown_dns() noexcept;

} // namespace nk::io_net
