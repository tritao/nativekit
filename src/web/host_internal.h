#pragma once

// State and helpers shared by the web host translation units. Not part of the host's interface
// (web/host.h).

#include "web/host.h"

#include <memory>
#include <string>
#include <unordered_map>

// Set by whatever installed the handlers, so that a program which never does links none of their
// JavaScript.
namespace nk::web_host_hooks {
extern void (*remove_drop_handlers)(const char *) noexcept;
extern void (*remove_device_orientation)() noexcept;
} // namespace nk::web_host_hooks

namespace nk::web::detail {

struct HostState {
    std::string selector;
    uint32_t route = 0;
    HostCallbacks callbacks{};
    void *user_data = nullptr;
    bool installed = false;
    bool observes_size = false;
    CanvasSize measured_size{};
    int32_t requested_width = 300;
    int32_t requested_height = 150;
    // Worker hosts only: what the page last told us, and whether a text field wants committed text.
    double injected_scale = 1.0;
    bool text_input_active = false;
};

extern std::unordered_map<uint32_t, std::unique_ptr<HostState>> host_states;
extern std::unordered_map<std::string, HostState *> host_states_by_selector;

// A host in a Web Worker draws to an OffscreenCanvas with no DOM around it: the page that owns the
// worker shows the pixels and sends the input, through Module.nkInput (install_worker_input).
bool headless() noexcept;
HostState *state_for_route(uint32_t route);
HostState *state_for_selector(const char *selector);
HostState *primary_state();
// What a worker host asks of its page, through the Module callback named by hook. False when the
// page has none.
bool tell_page(const char *hook, const char *value) noexcept;

// Canvas (host_canvas.cpp): size, context and pointer lock events of one surface.
void install_canvas_handlers(HostState &state) noexcept;
void remove_canvas_handlers(HostState &state, const char *target) noexcept;
void remove_canvas_window_handlers() noexcept;
void install_context_handlers(HostState &state, const char *selector) noexcept;
// Measures the surface again and reports its size.
void notify_resize(HostState &state);

// Input (host_input.cpp).
void install_input_handlers(HostState &state, const char *selector) noexcept;
void remove_input_handlers(HostState &state, const char *target) noexcept;
void remove_input_window_handlers() noexcept;
void install_worker_input(uint32_t route) noexcept;

// Orientation (host_sensors.cpp).
void install_orientation_handlers(const HostCallbacks &callbacks) noexcept;
void remove_orientation_handlers() noexcept;

} // namespace nk::web::detail
