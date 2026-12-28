#pragma once

#include "core/error.hpp"
#include "nativekit.h"

#include <new>
#include <string_view>
#include <utility>

/* What the compiler was told, not what the build meant to tell it: without exceptions a `try`
 * doesn't compile, or (MSVC) catches nothing. */
#if defined(__cpp_exceptions) || defined(_CPPUNWIND)
#define NK_HAS_EXCEPTIONS 1
#else
#define NK_HAS_EXCEPTIONS 0
#endif

namespace nk::core {

template <typename Function>
nk_result result_boundary(std::string_view operation, Function &&function) noexcept {
#if NK_HAS_EXCEPTIONS
    try {
        return std::forward<Function>(function)();
    } catch (const std::bad_alloc &) {
        set_error("out of memory at NativeKit C boundary");
        return NK_ERROR_OUT_OF_MEMORY;
    } catch (...) {
        set_error(operation);
        return NK_ERROR_UNKNOWN;
    }
#else
    (void)operation;
    return std::forward<Function>(function)();
#endif
}

template <typename Function> void callback_boundary(Function &&function) noexcept {
#if NK_HAS_EXCEPTIONS
    try {
        std::forward<Function>(function)();
    } catch (...) {
        /* Native callback frames must never observe a C++ exception. */
    }
#else
    std::forward<Function>(function)();
#endif
}

template <typename Result, typename Function>
Result callback_boundary_or(Result fallback, Function &&function) noexcept {
#if NK_HAS_EXCEPTIONS
    try {
        return std::forward<Function>(function)();
    } catch (...) {
        return fallback;
    }
#else
    (void)fallback;
    return std::forward<Function>(function)();
#endif
}

} // namespace nk::core
