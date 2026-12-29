#pragma once

#include "nativekit_clipboard.h"

#include "core/error.hpp"

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <vector>

namespace nk::platform {

inline nk_result validate_clipboard_image_input(uint32_t width, uint32_t height,
                                                const uint8_t *pixels, uint32_t pixel_bytes) {
    if (!pixels || width == 0 || height == 0) {
        nk::core::set_error("clipboard image dimensions and pixels must be non-empty");
        return NK_ERROR_INVALID_ARGUMENT;
    }
    if (width > NK_CLIPBOARD_IMAGE_MAX_DIMENSION || height > NK_CLIPBOARD_IMAGE_MAX_DIMENSION ||
        static_cast<uint64_t>(width) * static_cast<uint64_t>(height) >
            NK_CLIPBOARD_IMAGE_MAX_PIXELS) {
        nk::core::set_error("clipboard image exceeds maximum allowed dimensions");
        return NK_ERROR_PAYLOAD_TOO_LARGE;
    }
    const uint64_t expected =
        static_cast<uint64_t>(width) * static_cast<uint64_t>(height) * 4u;
    if (pixel_bytes != expected) {
        nk::core::set_error("clipboard image pixel_bytes must equal width * height * 4");
        return NK_ERROR_INVALID_ARGUMENT;
    }
    return NK_OK;
}

inline std::vector<std::byte> clipboard_image_payload(uint32_t width, uint32_t height,
                                                      const uint8_t *rgba8, uint32_t pixel_bytes) {
    nk_clipboard_image header{};
    header.width = width;
    header.height = height;
    header.pixels_offset = static_cast<uint32_t>(sizeof(nk_clipboard_image));
    header.pixels_size = pixel_bytes;
    std::vector<std::byte> data(sizeof(nk_clipboard_image) + pixel_bytes);
    std::memcpy(data.data(), &header, sizeof(header));
    if (pixel_bytes > 0 && rgba8)
        std::memcpy(data.data() + sizeof(header), rgba8, pixel_bytes);
    return data;
}

} // namespace nk::platform
