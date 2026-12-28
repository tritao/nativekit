#pragma once

#include "nativekit_window.h"

namespace nk::io_net {

/** NK_CAP_ASYNC_IO where the I/O loop exists. */
nk_capabilities capabilities() noexcept;

/** Closes every socket, pipe and name request. Runs before the I/O loop stops, which waits for the
 * close callbacks. */
void shutdown() noexcept;

} // namespace nk::io_net
