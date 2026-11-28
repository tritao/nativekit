#ifndef NATIVEKIT_CREDENTIALS_BACKEND_HPP
#define NATIVEKIT_CREDENTIALS_BACKEND_HPP

#include "nativekit_credentials.h"

#include <cstdint>

namespace nkc {

struct Request {
    const char *service;
    const char *account;
    /** False for nk_credentials_get_without_ui: fail where the OS would ask the user. */
    bool allow_ui = true;
};

int32_t set(const Request &request, const uint8_t *secret, uint32_t secret_size);
int32_t get(const Request &request, uint8_t *secret, uint32_t capacity,
            uint32_t *out_secret_size);
int32_t erase(const Request &request);

void set_error(const char *message) noexcept;
void clear_error() noexcept;

} // namespace nkc

#endif
