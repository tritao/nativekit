#pragma once

#include "core/internal_api.hpp"
#include "nativekit.h"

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

class HandleRegistry {
  public:
    NK_INTERNAL_API nk_handle insert(ResourceType type, std::shared_ptr<Resource> resource);
    NK_INTERNAL_API std::shared_ptr<Resource> get(nk_handle handle, ResourceType type) const;
    NK_INTERNAL_API std::vector<nk_handle> handles_of_type(ResourceType type) const;
    // Removal invalidates handles under the lock; resource destruction occurs outside it.
    NK_INTERNAL_API bool erase(nk_handle handle, ResourceType type);
    void clear();

  private:
    struct Slot {
        std::uint16_t generation = 1;
        ResourceType type = ResourceType::none;
        std::shared_ptr<Resource> resource;
        bool retired = false;
    };

    static constexpr std::uint32_t index_bits = 20;
    static constexpr std::uint32_t index_mask = (1u << index_bits) - 1u;
    static constexpr std::uint32_t max_generation = (1u << (32 - index_bits)) - 1u;

    static nk_handle encode(std::uint32_t index, std::uint16_t generation);
    static std::uint32_t decode_index(nk_handle handle);
    static std::uint16_t decode_generation(nk_handle handle);

    mutable std::mutex mutex_;
    std::vector<Slot> slots_;
};

} // namespace nk::core
