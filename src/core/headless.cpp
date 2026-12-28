#include "nativekit_window.h"

#include "core/executor.hpp"
#include "core/frame_backend.hpp"
#include "core/runtime.hpp"
#include "core/system_internal.hpp"

/*
 * The backend of nativekit_io (ADR 0021): what the runtime asks of a platform and of the subsystems
 * that need one, for a program without windows.
 */

namespace nk::backend {

void pump_events() noexcept {}
void shutdown() noexcept {}

} // namespace nk::backend

namespace nk::core {

void system_initialize(const nk_init_options *) {}
void system_shutdown() noexcept {}

void mark_surface_frames_lost(nk_surface) noexcept {}
bool frame_completions_pending() noexcept {
    return false;
}
bool poll_frame_completion(nk_event &) noexcept {
    return false;
}
void clear_frame_tickets() noexcept {}

} // namespace nk::core

extern "C" {

nk_capabilities NK_CALL nk_get_capabilities(void) {
    return NK_CAP_RESOURCE_IO | nk::core::optional_capabilities();
}
}
