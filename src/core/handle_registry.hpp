#pragma once

#include "core/internal_api.hpp"
#include "nativekit.h"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <vector>

namespace nk::core {

enum class ResourceType : std::uint8_t {
    none,
    window,
    webview,
    view,
    mobile_host,
    surface,
    cursor,
    monitor,
    resource_cache,
    resource_asset,
    joystick,
    sensor,
    file_watch,
    clipboard_watch,
    resource_stream,
    task,
    http_client,
    http_stream,
    http_server,
    http_server_request,
    tcp_listener,
    tcp,
    udp,
    pipe_listener,
    pipe,
    transport,
    listener,
    pty,
    plugin,
    library,
    menu,
    menu_item,
    audio_engine,
    audio_bus,
    audio_bus_effect,
    audio_mix_snapshot,
    audio_clip,
    audio_voice,
    audio_dsp_engine,
    audio_dsp_patch,
    audio_dsp_instrument,
    audio_dsp_wavetable,
    audio_bus_send,
    audio_soundfont,
    tray
};

struct Resource {
    virtual ~Resource() = default;
};

/**
 * Generation-tagged handles over a slot table. Insert, get and erase are O(1).
 *
 * A freed slot is reused at once under its next generation. A slot whose generations are used up
 * waits in a first-in first-out quarantine and starts over at generation 1 only once
 * `quarantine_slots` slots wait with it. So the table never holds more than the live handles' peak
 * plus the quarantine, and a stale handle stays invalid for at least
 * `quarantine_slots * max_generation` later inserts (268 million by default) after its slot is
 * used up.
 */
class HandleRegistry {
  public:
    static constexpr std::uint32_t default_quarantine_slots = 1u << 16;

    explicit HandleRegistry(std::uint32_t quarantine_slots = default_quarantine_slots)
        : quarantine_slots_(quarantine_slots) {}

    NK_INTERNAL_API nk_handle insert(ResourceType type, std::shared_ptr<Resource> resource);
    NK_INTERNAL_API std::shared_ptr<Resource> get(nk_handle handle, ResourceType type) const;
    NK_INTERNAL_API std::vector<nk_handle> handles_of_type(ResourceType type) const;
    // Removal invalidates handles under the lock; resource destruction occurs outside it.
    NK_INTERNAL_API bool erase(nk_handle handle, ResourceType type);
    void clear();
    /** Slots allocated so far, free and quarantined ones included. */
    std::size_t slot_count() const;

  private:
    static constexpr std::uint32_t no_slot = UINT32_MAX;

    struct Slot {
        std::uint16_t generation = 1;
        ResourceType type = ResourceType::none;
        /** The next slot of the free list or the quarantine this one is in. */
        std::uint32_t next = no_slot;
        std::shared_ptr<Resource> resource;
    };

    static constexpr std::uint32_t index_bits = 20;
    static constexpr std::uint32_t index_mask = (1u << index_bits) - 1u;
    static constexpr std::uint32_t max_generation = (1u << (32 - index_bits)) - 1u;

    static nk_handle encode(std::uint32_t index, std::uint16_t generation);
    static std::uint32_t decode_index(nk_handle handle);
    static std::uint16_t decode_generation(nk_handle handle);

    /** Invalidates a slot's handle and makes the slot available. Requires mutex_. */
    std::shared_ptr<Resource> release_slot(std::uint32_t index);
    std::uint32_t take_quarantined_slot();

    mutable std::mutex mutex_;
    std::vector<Slot> slots_;
    std::uint32_t free_head_ = no_slot;
    std::uint32_t quarantine_head_ = no_slot;
    std::uint32_t quarantine_tail_ = no_slot;
    std::uint32_t quarantine_count_ = 0;
    std::uint32_t quarantine_slots_;
};

} // namespace nk::core
