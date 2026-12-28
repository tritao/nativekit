#include "core/handle_registry.hpp"

#include <utility>

namespace nk::core {

nk_handle HandleRegistry::encode(std::uint32_t index, std::uint16_t generation) {
    return (static_cast<std::uint32_t>(generation) << index_bits) | (index + 1u);
}

std::uint32_t HandleRegistry::decode_index(nk_handle handle) {
    return (handle & index_mask) - 1u;
}

std::uint16_t HandleRegistry::decode_generation(nk_handle handle) {
    return static_cast<std::uint16_t>(handle >> index_bits);
}

nk_handle HandleRegistry::insert(ResourceType type, std::shared_ptr<Resource> resource) {
    if (type == ResourceType::none || !resource)
        return NK_INVALID_HANDLE;
    std::lock_guard lock(mutex_);
    std::uint32_t index = free_head_;
    if (index != no_slot) {
        free_head_ = slots_[index].next;
    } else if (quarantine_count_ != 0 &&
               (quarantine_count_ >= quarantine_slots_ || slots_.size() >= index_mask)) {
        index = take_quarantined_slot();
    } else if (slots_.size() < index_mask) {
        index = static_cast<std::uint32_t>(slots_.size());
        slots_.emplace_back();
    } else {
        return NK_INVALID_HANDLE;
    }
    auto &slot = slots_[index];
    slot.next = no_slot;
    slot.type = type;
    slot.resource = std::move(resource);
    return encode(index, slot.generation);
}

std::uint32_t HandleRegistry::take_quarantined_slot() {
    const std::uint32_t index = quarantine_head_;
    quarantine_head_ = slots_[index].next;
    if (quarantine_head_ == no_slot)
        quarantine_tail_ = no_slot;
    --quarantine_count_;
    return index;
}

std::shared_ptr<Resource> HandleRegistry::release_slot(std::uint32_t index) {
    auto &slot = slots_[index];
    auto released = std::move(slot.resource);
    slot.resource.reset();
    slot.type = ResourceType::none;
    if (slot.generation < max_generation) {
        ++slot.generation;
        slot.next = free_head_;
        free_head_ = index;
        return released;
    }
    slot.generation = 1;
    slot.next = no_slot;
    if (quarantine_tail_ == no_slot)
        quarantine_head_ = index;
    else
        slots_[quarantine_tail_].next = index;
    quarantine_tail_ = index;
    ++quarantine_count_;
    return released;
}

std::size_t HandleRegistry::slot_count() const {
    std::lock_guard lock(mutex_);
    return slots_.size();
}

std::shared_ptr<Resource> HandleRegistry::get(nk_handle handle, ResourceType type) const {
    if (handle == NK_INVALID_HANDLE || (handle & index_mask) == 0)
        return {};
    std::lock_guard lock(mutex_);
    const auto index = decode_index(handle);
    if (index >= slots_.size())
        return {};
    const auto &slot = slots_[index];
    if (slot.generation != decode_generation(handle) || slot.type != type)
        return {};
    return slot.resource;
}

std::vector<nk_handle> HandleRegistry::handles_of_type(ResourceType type) const {
    std::lock_guard lock(mutex_);
    std::vector<nk_handle> result;
    for (std::uint32_t index = 0; index < slots_.size(); ++index) {
        const auto &slot = slots_[index];
        if (slot.resource && slot.type == type)
            result.push_back(encode(index, slot.generation));
    }
    return result;
}

bool HandleRegistry::erase(nk_handle handle, ResourceType type) {
    if (handle == NK_INVALID_HANDLE || (handle & index_mask) == 0)
        return false;
    std::shared_ptr<Resource> released;
    {
        std::lock_guard lock(mutex_);
        const auto index = decode_index(handle);
        if (index >= slots_.size())
            return false;
        const auto &slot = slots_[index];
        if (!slot.resource || slot.generation != decode_generation(handle) || slot.type != type)
            return false;
        released = release_slot(index);
    }
    // Resource teardown may take subsystem locks or re-enter this registry.
    // Invalidate the handle under the lock, then release ownership outside it.
    return true;
}

void HandleRegistry::clear() {
    std::vector<std::shared_ptr<Resource>> released;
    {
        std::lock_guard lock(mutex_);
        released.reserve(slots_.size());
        for (std::uint32_t index = 0; index < slots_.size(); ++index) {
            if (slots_[index].resource)
                released.push_back(release_slot(index));
        }
    }
    // All old handles are invalid before any destructor runs. Retain slot
    // generations so stale handles remain invalid after a runtime restart.
}

} // namespace nk::core
