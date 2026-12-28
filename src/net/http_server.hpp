#pragma once

#include "nativekit_window.h"

namespace nk::http_server {

nk_capabilities capabilities() noexcept;
void shutdown() noexcept;

} // namespace nk::http_server
