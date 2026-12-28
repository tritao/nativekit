#pragma once

#include "nativekit.h"

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <deque>
#include <memory>
#include <mutex>
#include <vector>

namespace nk::core {

/** Event payload bytes in the allocation the polled nk_event will own. */
struct EventBuffer {
    std::unique_ptr<std::byte[]> bytes;
    std::size_t size = 0;

    EventBuffer() = default;
    explicit EventBuffer(std::size_t byte_count)
        : bytes(new std::byte[byte_count]), size(byte_count) {}
    EventBuffer(EventBuffer &&) noexcept = default;
    EventBuffer &operator=(EventBuffer &&) noexcept = default;
    EventBuffer(const EventBuffer &other) {
        if (!other.bytes)
            return;
        *this = EventBuffer(other.size);
        std::memcpy(bytes.get(), other.bytes.get(), size);
    }
    EventBuffer &operator=(const EventBuffer &other) {
        if (this != &other)
            *this = EventBuffer(other);
        return *this;
    }
};

struct QueuedEvent {
    nk_event_kind kind = NK_EVENT_NONE;
    nk_handle source = NK_INVALID_HANDLE;
    std::uint32_t flags = 0;
    nk_request_id request_id = NK_INVALID_REQUEST_ID;
    nk_result result = NK_OK;
    std::uint32_t data_count = 0;
    std::vector<std::byte> data;
    /** The payload when it is built in place, instead of `data`: polling hands it over without a
     * copy. Only for kinds the queue neither coalesces nor compares. */
    EventBuffer buffer;
    /** When the OS stamped the input behind this event, on nk_time_now_ns()'s clock; 0 when unknown
     * or not an input. */
    std::uint64_t os_time_ns = 0;

    std::size_t payload_size() const noexcept { return buffer.bytes ? buffer.size : data.size(); }
};

class EventQueue {
  public:
    explicit EventQueue(std::size_t capacity, std::size_t byte_capacity = 16u * 1024u * 1024u);
    /** Queues an event. `coalesced`, when given, is set when an already queued event stands for
     * it, so nothing new was queued. */
    nk_result push(QueuedEvent event, bool *coalesced = nullptr);
    /** Takes the oldest event. `os_time_ns`, when given, receives its OS timestamp (0 for none). */
    nk_result poll(nk_event &output, std::uint64_t *os_time_ns = nullptr);
    bool empty();
    void clear();

  private:
    std::size_t capacity_;
    std::size_t byte_capacity_;
    std::size_t queued_bytes_ = 0;
    std::mutex mutex_;
    std::deque<QueuedEvent> queue_;
    std::deque<QueuedEvent> deferred_readiness_;
    std::deque<QueuedEvent> pending_file_watch_overflows_;
};

} // namespace nk::core
