#include "nativekit_image.h"

#include <cassert>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

namespace {

std::vector<uint8_t> make_rgba_pattern(uint32_t width, uint32_t height) {
    std::vector<uint8_t> pixels(static_cast<size_t>(width) * height * 4u);
    for (uint32_t y = 0; y < height; ++y) {
        for (uint32_t x = 0; x < width; ++x) {
            const size_t at = (static_cast<size_t>(y) * width + x) * 4u;
            pixels[at + 0] = static_cast<uint8_t>((x * 255u) / (width > 1 ? width - 1 : 1));
            pixels[at + 1] = static_cast<uint8_t>((y * 255u) / (height > 1 ? height - 1 : 1));
            pixels[at + 2] = static_cast<uint8_t>((x + y) & 0xffu);
            pixels[at + 3] = static_cast<uint8_t>(((x ^ y) & 1u) ? 255u : 180u);
        }
    }
    return pixels;
}

std::vector<uint8_t> encode_png_exact(const std::vector<uint8_t> &pixels, uint32_t width,
                                      uint32_t height, nk_image_pixel_format format) {
    uint32_t needed = 0;
    nk_result status = nk_image_encode_png(pixels.data(), static_cast<uint32_t>(pixels.size()),
                                           width, height, format, nullptr, &needed);
    assert(status == NK_ERROR_BUFFER_TOO_SMALL);
    assert(needed > 8u);

    std::vector<uint8_t> encoded(needed);
    uint32_t actual = needed;
    status = nk_image_encode_png(pixels.data(), static_cast<uint32_t>(pixels.size()), width, height,
                                 format, encoded.data(), &actual);
    assert(status == NK_OK);
    assert(actual == needed);
    return encoded;
}

void test_png_roundtrip_and_probe() {
    const uint32_t width = 16;
    const uint32_t height = 12;
    const auto original = make_rgba_pattern(width, height);
    const auto png = encode_png_exact(original, width, height, NK_IMAGE_PIXEL_RGBA8);

    nk_image_info info{};
    info.struct_size = sizeof(info);
    assert(nk_image_probe_memory(png.data(), static_cast<uint32_t>(png.size()), nullptr, &info) ==
           NK_OK);
    assert(info.format == NK_IMAGE_FORMAT_PNG);
    assert(info.width == width);
    assert(info.height == height);
    assert(info.channels == 4u);

    // Two-step decode: query size without decoding, then decode exact buffer.
    uint32_t needed = 0;
    nk_image_info decoded_info{};
    decoded_info.struct_size = sizeof(decoded_info);
    assert(nk_image_decode_memory(png.data(), static_cast<uint32_t>(png.size()),
                                  NK_IMAGE_PIXEL_RGBA8, nullptr, &decoded_info, nullptr,
                                  &needed) == NK_ERROR_BUFFER_TOO_SMALL);
    assert(needed == width * height * 4u);
    assert(decoded_info.width == width);
    assert(decoded_info.height == height);

    std::vector<uint8_t> decoded(needed);
    uint32_t written = needed;
    assert(nk_image_decode_memory(png.data(), static_cast<uint32_t>(png.size()),
                                  NK_IMAGE_PIXEL_RGBA8, nullptr, &decoded_info, decoded.data(),
                                  &written) == NK_OK);
    assert(written == needed);
    assert(decoded == original);

    // Decode the same PNG as RGB8 and GRAY8.
    uint32_t rgb_needed = 0;
    assert(nk_image_decode_memory(png.data(), static_cast<uint32_t>(png.size()),
                                  NK_IMAGE_PIXEL_RGB8, nullptr, &decoded_info, nullptr,
                                  &rgb_needed) == NK_ERROR_BUFFER_TOO_SMALL);
    assert(rgb_needed == width * height * 3u);
    std::vector<uint8_t> rgb(rgb_needed);
    assert(nk_image_decode_memory(png.data(), static_cast<uint32_t>(png.size()),
                                  NK_IMAGE_PIXEL_RGB8, nullptr, &decoded_info, rgb.data(),
                                  &rgb_needed) == NK_OK);
    assert(rgb[0] == original[0]);
    assert(rgb[1] == original[1]);
    assert(rgb[2] == original[2]);

    uint32_t gray_needed = 0;
    assert(nk_image_decode_memory(png.data(), static_cast<uint32_t>(png.size()),
                                  NK_IMAGE_PIXEL_GRAY8, nullptr, &decoded_info, nullptr,
                                  &gray_needed) == NK_ERROR_BUFFER_TOO_SMALL);
    assert(gray_needed == width * height);
    std::vector<uint8_t> gray(gray_needed);
    assert(nk_image_decode_memory(png.data(), static_cast<uint32_t>(png.size()),
                                  NK_IMAGE_PIXEL_GRAY8, nullptr, &decoded_info, gray.data(),
                                  &gray_needed) == NK_OK);
}

void test_jpeg_roundtrip() {
    const uint32_t width = 16;
    const uint32_t height = 16;
    std::vector<uint8_t> solid(width * height * 3u);
    for (size_t i = 0; i < solid.size(); i += 3) {
        solid[i + 0] = 200;
        solid[i + 1] = 100;
        solid[i + 2] = 50;
    }

    uint32_t needed = 0;
    assert(nk_image_encode_jpeg(solid.data(), static_cast<uint32_t>(solid.size()), width, height,
                                NK_IMAGE_PIXEL_RGB8, 95, nullptr, &needed) ==
           NK_ERROR_BUFFER_TOO_SMALL);
    assert(needed > 16u);
    std::vector<uint8_t> jpeg(needed);
    uint32_t written = needed;
    assert(nk_image_encode_jpeg(solid.data(), static_cast<uint32_t>(solid.size()), width, height,
                                NK_IMAGE_PIXEL_RGB8, 95, jpeg.data(), &written) == NK_OK);
    assert(written == needed);

    nk_image_info info{};
    info.struct_size = sizeof(info);
    assert(nk_image_probe_memory(jpeg.data(), static_cast<uint32_t>(jpeg.size()), nullptr, &info) ==
           NK_OK);
    assert(info.format == NK_IMAGE_FORMAT_JPEG);
    assert(info.width == width);
    assert(info.height == height);

    std::vector<uint8_t> decoded(width * height * 3u);
    uint32_t decoded_bytes = static_cast<uint32_t>(decoded.size());
    assert(nk_image_decode_memory(jpeg.data(), static_cast<uint32_t>(jpeg.size()),
                                  NK_IMAGE_PIXEL_RGB8, nullptr, &info, decoded.data(),
                                  &decoded_bytes) == NK_OK);
    // Solid color JPEG should stay very close to original RGB values.
    assert(decoded[0] >= 190 && decoded[0] <= 210);
    assert(decoded[1] >= 90 && decoded[1] <= 110);
    assert(decoded[2] >= 40 && decoded[2] <= 60);
}

void test_limits_and_malformed_data() {
    const auto original = make_rgba_pattern(32, 24);
    const auto png = encode_png_exact(original, 32, 24, NK_IMAGE_PIXEL_RGBA8);

    nk_image_limits tight{};
    tight.struct_size = sizeof(tight);
    tight.max_width = 16;
    nk_image_info info{};
    info.struct_size = sizeof(info);
    assert(nk_image_probe_memory(png.data(), static_cast<uint32_t>(png.size()), &tight, &info) ==
           NK_ERROR_PAYLOAD_TOO_LARGE);

    nk_image_limits tight_pixels{};
    tight_pixels.struct_size = sizeof(tight_pixels);
    tight_pixels.max_pixels = 100;
    assert(nk_image_probe_memory(png.data(), static_cast<uint32_t>(png.size()), &tight_pixels,
                                 &info) == NK_ERROR_PAYLOAD_TOO_LARGE);

    nk_image_limits tight_input{};
    tight_input.struct_size = sizeof(tight_input);
    tight_input.max_input_bytes = 16;
    assert(nk_image_probe_memory(png.data(), static_cast<uint32_t>(png.size()), &tight_input,
                                 &info) == NK_ERROR_PAYLOAD_TOO_LARGE);

    const uint8_t garbage[] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10};
    assert(nk_image_probe_memory(garbage, sizeof(garbage), nullptr, &info) ==
           NK_ERROR_INVALID_DATA);
    assert(std::strlen(nk_image_last_error()) > 0);

    // Truncated PNG header should fail cleanly.
    assert(nk_image_probe_memory(png.data(), 12, nullptr, &info) == NK_ERROR_INVALID_DATA);

    // Bad struct_size should fail with INVALID_ARGUMENT.
    nk_image_limits bad_limits{};
    bad_limits.struct_size = 4;
    assert(nk_image_probe_memory(png.data(), static_cast<uint32_t>(png.size()), &bad_limits,
                                 &info) == NK_ERROR_INVALID_ARGUMENT);
}

void test_resize_and_thumbnail() {
    // 20x10 solid color image -> resize to 10x5 preserves color.
    std::vector<uint8_t> src(20 * 10 * 4u);
    for (size_t i = 0; i < src.size(); i += 4) {
        src[i + 0] = 64;
        src[i + 1] = 128;
        src[i + 2] = 192;
        src[i + 3] = 255;
    }

    uint32_t needed = 0;
    assert(nk_image_resize(src.data(), static_cast<uint32_t>(src.size()), 20, 10,
                           NK_IMAGE_PIXEL_RGBA8, 10, 5, NK_IMAGE_FILTER_MITCHELL, nullptr,
                           &needed) == NK_ERROR_BUFFER_TOO_SMALL);
    assert(needed == 10u * 5u * 4u);
    std::vector<uint8_t> resized(needed);
    uint32_t written = needed;
    assert(nk_image_resize(src.data(), static_cast<uint32_t>(src.size()), 20, 10,
                           NK_IMAGE_PIXEL_RGBA8, 10, 5, NK_IMAGE_FILTER_MITCHELL, resized.data(),
                           &written) == NK_OK);
    assert(written == needed);
    for (size_t i = 0; i < resized.size(); i += 4) {
        assert(resized[i + 0] >= 62 && resized[i + 0] <= 66);
        assert(resized[i + 1] >= 126 && resized[i + 1] <= 130);
        assert(resized[i + 2] >= 190 && resized[i + 2] <= 194);
        assert(resized[i + 3] == 255);
    }

    // Thumbnail fit: 40x20 into 16x16 -> 16x8; into 100x100 -> stays 40x20 (no upscale).
    const auto wide = make_rgba_pattern(40, 20);
    const auto png = encode_png_exact(wide, 40, 20, NK_IMAGE_PIXEL_RGBA8);

    nk_image_info thumb_info{};
    thumb_info.struct_size = sizeof(thumb_info);
    uint32_t thumb_bytes = 0;
    assert(nk_image_thumbnail_memory(png.data(), static_cast<uint32_t>(png.size()), 16, 16,
                                     NK_IMAGE_PIXEL_RGBA8, NK_IMAGE_FILTER_DEFAULT, nullptr,
                                     &thumb_info, nullptr, &thumb_bytes) ==
           NK_ERROR_BUFFER_TOO_SMALL);
    assert(thumb_info.width == 16u);
    assert(thumb_info.height == 8u);
    assert(thumb_info.format == NK_IMAGE_FORMAT_PNG);
    assert(thumb_bytes == 16u * 8u * 4u);

    std::vector<uint8_t> thumb(thumb_bytes);
    assert(nk_image_thumbnail_memory(png.data(), static_cast<uint32_t>(png.size()), 16, 16,
                                     NK_IMAGE_PIXEL_RGBA8, NK_IMAGE_FILTER_DEFAULT, nullptr,
                                     &thumb_info, thumb.data(), &thumb_bytes) == NK_OK);
    assert(thumb_bytes == 16u * 8u * 4u);

    uint32_t no_upscale_bytes = 0;
    assert(nk_image_thumbnail_memory(png.data(), static_cast<uint32_t>(png.size()), 100, 100,
                                     NK_IMAGE_PIXEL_RGBA8, NK_IMAGE_FILTER_DEFAULT, nullptr,
                                     &thumb_info, nullptr, &no_upscale_bytes) ==
           NK_ERROR_BUFFER_TOO_SMALL);
    assert(thumb_info.width == 40u);
    assert(thumb_info.height == 20u);
    assert(no_upscale_bytes == 40u * 20u * 4u);
}

void test_file_probe_and_decode() {
    const auto original = make_rgba_pattern(8, 6);
    const auto png = encode_png_exact(original, 8, 6, NK_IMAGE_PIXEL_RGBA8);
    const std::string path = "nativekit_image_test_tmp.png";
    {
        FILE *f = std::fopen(path.c_str(), "wb");
        assert(f != nullptr);
        assert(std::fwrite(png.data(), 1, png.size(), f) == png.size());
        std::fclose(f);
    }

    nk_image_info info{};
    info.struct_size = sizeof(info);
    assert(nk_image_probe_file(path.c_str(), nullptr, &info) == NK_OK);
    assert(info.format == NK_IMAGE_FORMAT_PNG);
    assert(info.width == 8u);
    assert(info.height == 6u);

    uint32_t needed = 0;
    assert(nk_image_decode_file(path.c_str(), NK_IMAGE_PIXEL_RGBA8, nullptr, &info, nullptr,
                                &needed) == NK_ERROR_BUFFER_TOO_SMALL);
    std::vector<uint8_t> decoded(needed);
    assert(nk_image_decode_file(path.c_str(), NK_IMAGE_PIXEL_RGBA8, nullptr, &info, decoded.data(),
                                &needed) == NK_OK);
    assert(decoded == original);

    std::remove(path.c_str());

    assert(nk_image_probe_file("nativekit_image_does_not_exist_12345.png", nullptr, &info) ==
           NK_ERROR_NOT_FOUND);
}

} // namespace

int main() {
    test_png_roundtrip_and_probe();
    test_jpeg_roundtrip();
    test_limits_and_malformed_data();
    test_resize_and_thumbnail();
    test_file_probe_and_decode();
    return 0;
}
