#pragma once

#include "nativekit_gamepad.h"

namespace nk::windows_joystick {
void pump() noexcept;
bool needs_fast_pump() noexcept;
void shutdown() noexcept;
bool standard_gamepad(nk_handle handle) noexcept;
nk_result standard_gamepad_state(nk_handle handle, nk_gamepad_state *out_state) noexcept;
} // namespace nk::windows_joystick
