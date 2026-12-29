#include "nativekit_image.h"

#include "stb_image.h"
#include "stb_image_resize2.h"
#include "stb_image_write.h"

#include <cerrno>
#include <cstdio>
#include <cstring>
#include <limits>
#include <memory>
#include <string>
#include <vector>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <sys/stat.h>
#include <windows.h>
#else
#include <sys/stat.h>
#endif

namespace {

thread_local std::string last_error;

void clear_error() noexcept {
    last_error.clear();
}

void set_error(const char *message) noexcept {
    last_error = message ? message : "image operation failed";
}

struct EffectiveLimits {
    uint32_t max_input_bytes = NK_IMAGE_DEFAULT_MAX_INPUT_BYTES;
    uint32_t max_width = NK_IMAGE_DEFAULT_MAX_DIMENSION;
    uint32_t max_height = NK_IMAGE_DEFAULT_MAX_DIMENSION;
    uint64_t max_pixels = NK_IMAGE_DEFAULT_MAX_PIXELS;
};

nk_result resolve_limits(const nk_image_limits *limits, EffectiveLimits &out) {
    out = {};
    if (!limits)
        return NK_OK;
    if (limits->struct_size != sizeof(nk_image_limits)) {
        set_error("nk_image_limits.struct_size does not match sizeof(nk_image_limits)");
        return NK_ERROR_INVALID_ARGUMENT;
    }
    if (limits->max_input_bytes != 0)
        out.max_input_bytes = limits->max_input_bytes;
    if (limits->max_width != 0)
        out.max_width = limits->max_width;
    if (limits->max_height != 0)
        out.max_height = limits->max_height;
    if (limits->max_pixels != 0)
        out.max_pixels = limits->max_pixels;
    if (out.max_width > NK_IMAGE_MAX_DIMENSION)
        out.max_width = NK_IMAGE_MAX_DIMENSION;
    if (out.max_height > NK_IMAGE_MAX_DIMENSION)
        out.max_height = NK_IMAGE_MAX_DIMENSION;
    return NK_OK;
}

uint32_t bytes_per_pixel(nk_image_pixel_format format) {
    switch (format) {
    case NK_IMAGE_PIXEL_RGBA8:
        return 4;
    case NK_IMAGE_PIXEL_RGB8:
        return 3;
    case NK_IMAGE_PIXEL_GRAY8:
        return 1;
    default:
        return 0;
    }
}

bool to_stbir_layout(nk_image_pixel_format format, stbir_pixel_layout &layout,
                     stbir_datatype &datatype) {
    switch (format) {
    case NK_IMAGE_PIXEL_RGBA8:
        layout = STBIR_RGBA;
        datatype = STBIR_TYPE_UINT8_SRGB;
        return true;
    case NK_IMAGE_PIXEL_RGB8:
        layout = STBIR_RGB;
        datatype = STBIR_TYPE_UINT8_SRGB;
        return true;
    case NK_IMAGE_PIXEL_GRAY8:
        layout = STBIR_1CHANNEL;
        datatype = STBIR_TYPE_UINT8;
        return true;
    default:
        return false;
    }
}

bool to_stbir_filter(nk_image_resize_filter filter, stbir_filter &out) {
    switch (filter) {
    case NK_IMAGE_FILTER_DEFAULT:
        out = STBIR_FILTER_DEFAULT;
        return true;
    case NK_IMAGE_FILTER_BOX:
        out = STBIR_FILTER_BOX;
        return true;
    case NK_IMAGE_FILTER_TRIANGLE:
        out = STBIR_FILTER_TRIANGLE;
        return true;
    case NK_IMAGE_FILTER_CUBIC_BSPLINE:
        out = STBIR_FILTER_CUBICBSPLINE;
        return true;
    case NK_IMAGE_FILTER_CATMULL_ROM:
        out = STBIR_FILTER_CATMULLROM;
        return true;
    case NK_IMAGE_FILTER_MITCHELL:
        out = STBIR_FILTER_MITCHELL;
        return true;
    case NK_IMAGE_FILTER_POINT:
        out = STBIR_FILTER_POINT_SAMPLE;
        return true;
    default:
        return false;
    }
}

nk_image_format detect_format(const uint8_t *data, uint32_t size) {
    if (!data)
        return NK_IMAGE_FORMAT_UNKNOWN;
    if (size >= 8 && data[0] == 0x89 && data[1] == 0x50 && data[2] == 0x4e && data[3] == 0x47 &&
        data[4] == 0x0d && data[5] == 0x0a && data[6] == 0x1a && data[7] == 0x0a)
        return NK_IMAGE_FORMAT_PNG;
    if (size >= 3 && data[0] == 0xff && data[1] == 0xd8 && data[2] == 0xff)
        return NK_IMAGE_FORMAT_JPEG;
    if (size >= 6 && data[0] == 'G' && data[1] == 'I' && data[2] == 'F' && data[3] == '8' &&
        (data[4] == '7' || data[4] == '9') && data[5] == 'a')
        return NK_IMAGE_FORMAT_GIF;
    if (size >= 14 && data[0] == 'B' && data[1] == 'M')
        return NK_IMAGE_FORMAT_BMP;
    return NK_IMAGE_FORMAT_UNKNOWN;
}

bool checked_pixel_bytes(uint32_t width, uint32_t height, uint32_t bpp, uint32_t &out_bytes) {
    if (width == 0 || height == 0 || bpp == 0)
        return false;
    const uint64_t pixels = static_cast<uint64_t>(width) * static_cast<uint64_t>(height);
    const uint64_t total = pixels * static_cast<uint64_t>(bpp);
    if (total > (std::numeric_limits<uint32_t>::max)())
        return false;
    out_bytes = static_cast<uint32_t>(total);
    return true;
}

nk_result validate_out_info(nk_image_info *out_info) {
    if (!out_info) {
        set_error("out_info is required");
        return NK_ERROR_INVALID_ARGUMENT;
    }
    if (out_info->struct_size != 0 && out_info->struct_size != sizeof(nk_image_info)) {
        set_error("nk_image_info.struct_size does not match sizeof(nk_image_info)");
        return NK_ERROR_INVALID_ARGUMENT;
    }
    std::memset(out_info, 0, sizeof(*out_info));
    out_info->struct_size = sizeof(nk_image_info);
    return NK_OK;
}

nk_result probe_memory_impl(const uint8_t *data, uint32_t data_size, const EffectiveLimits &limits,
                            nk_image_info &info) {
    if (!data || data_size == 0) {
        set_error("encoded image data must not be empty");
        return NK_ERROR_INVALID_ARGUMENT;
    }
    if (data_size > limits.max_input_bytes) {
        set_error("encoded image exceeds max_input_bytes");
        return NK_ERROR_PAYLOAD_TOO_LARGE;
    }
    if (data_size > static_cast<uint32_t>((std::numeric_limits<int>::max)())) {
        set_error("encoded image exceeds decoder input size limit");
        return NK_ERROR_PAYLOAD_TOO_LARGE;
    }

    const nk_image_format format = detect_format(data, data_size);
    if (format == NK_IMAGE_FORMAT_UNKNOWN) {
        set_error("unrecognized or unsupported image format");
        return NK_ERROR_INVALID_DATA;
    }

    int width = 0;
    int height = 0;
    int channels = 0;
    if (!stbi_info_from_memory(data, static_cast<int>(data_size), &width, &height, &channels)) {
        set_error(stbi_failure_reason() ? stbi_failure_reason() : "malformed image header");
        return NK_ERROR_INVALID_DATA;
    }
    if (width <= 0 || height <= 0 || channels <= 0) {
        set_error("image header reported non-positive dimensions or channels");
        return NK_ERROR_INVALID_DATA;
    }

    const uint32_t uwidth = static_cast<uint32_t>(width);
    const uint32_t uheight = static_cast<uint32_t>(height);
    const uint64_t pixels = static_cast<uint64_t>(uwidth) * static_cast<uint64_t>(uheight);
    if (uwidth > limits.max_width || uheight > limits.max_height || pixels > limits.max_pixels) {
        set_error("image dimensions exceed configured limits");
        return NK_ERROR_PAYLOAD_TOO_LARGE;
    }

    info = {};
    info.struct_size = sizeof(nk_image_info);
    info.format = format;
    info.width = uwidth;
    info.height = uheight;
    info.channels = static_cast<uint32_t>(channels);
    info.reserved = 0;
    return NK_OK;
}

nk_result read_file_bounded(const char *path, uint32_t max_bytes, std::vector<uint8_t> &out) {
    out.clear();
    if (!path || path[0] == '\0') {
        set_error("image path must not be empty");
        return NK_ERROR_INVALID_ARGUMENT;
    }

    FILE *file = nullptr;
#if defined(_WIN32)
    const int wide_len = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path, -1, nullptr, 0);
    if (wide_len <= 0) {
        set_error("image path is not valid UTF-8");
        return NK_ERROR_INVALID_ARGUMENT;
    }
    std::wstring wpath(static_cast<size_t>(wide_len), L'\0');
    if (MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path, -1, wpath.data(), wide_len) <= 0) {
        set_error("image path is not valid UTF-8");
        return NK_ERROR_INVALID_ARGUMENT;
    }
    struct _stat64 st {};
    if (_wstat64(wpath.c_str(), &st) != 0) {
        if (errno == ENOENT) {
            set_error("image file not found");
            return NK_ERROR_NOT_FOUND;
        }
        if (errno == EACCES || errno == EPERM) {
            set_error("permission denied reading image file");
            return NK_ERROR_PERMISSION_DENIED;
        }
        set_error("could not inspect image file");
        return NK_ERROR_UNKNOWN;
    }
    if ((st.st_mode & _S_IFDIR) != 0) {
        set_error("image path refers to a directory");
        return NK_ERROR_INVALID_ARGUMENT;
    }
    if (st.st_size <= 0) {
        set_error("image file is empty");
        return NK_ERROR_INVALID_DATA;
    }
    if (static_cast<uint64_t>(st.st_size) > static_cast<uint64_t>(max_bytes)) {
        set_error("image file exceeds max_input_bytes");
        return NK_ERROR_PAYLOAD_TOO_LARGE;
    }
    file = _wfopen(wpath.c_str(), L"rb");
#else
    struct stat st {};
    if (stat(path, &st) != 0) {
        if (errno == ENOENT) {
            set_error("image file not found");
            return NK_ERROR_NOT_FOUND;
        }
        if (errno == EACCES || errno == EPERM) {
            set_error("permission denied reading image file");
            return NK_ERROR_PERMISSION_DENIED;
        }
        set_error("could not inspect image file");
        return NK_ERROR_UNKNOWN;
    }
    if (S_ISDIR(st.st_mode)) {
        set_error("image path refers to a directory");
        return NK_ERROR_INVALID_ARGUMENT;
    }
    if (st.st_size <= 0) {
        set_error("image file is empty");
        return NK_ERROR_INVALID_DATA;
    }
    if (static_cast<uint64_t>(st.st_size) > static_cast<uint64_t>(max_bytes)) {
        set_error("image file exceeds max_input_bytes");
        return NK_ERROR_PAYLOAD_TOO_LARGE;
    }
    file = std::fopen(path, "rb");
#endif

    if (!file) {
        if (errno == ENOENT) {
            set_error("image file not found");
            return NK_ERROR_NOT_FOUND;
        }
        if (errno == EACCES || errno == EPERM) {
            set_error("permission denied opening image file");
            return NK_ERROR_PERMISSION_DENIED;
        }
        set_error("could not open image file");
        return NK_ERROR_UNKNOWN;
    }

    const size_t expected = static_cast<size_t>(st.st_size);
    out.resize(expected);
    size_t offset = 0;
    while (offset < expected) {
        const size_t chunk = std::fread(out.data() + offset, 1, expected - offset, file);
        if (chunk == 0) {
            if (std::ferror(file)) {
                std::fclose(file);
                out.clear();
                set_error("error reading image file");
                return NK_ERROR_UNKNOWN;
            }
            break;
        }
        offset += chunk;
    }
    // Confirm the file did not grow past max_bytes while being read.
    uint8_t extra = 0;
    if (offset == expected && expected == static_cast<size_t>(max_bytes) &&
        std::fread(&extra, 1, 1, file) == 1) {
        std::fclose(file);
        out.clear();
        set_error("image file exceeds max_input_bytes");
        return NK_ERROR_PAYLOAD_TOO_LARGE;
    }
    std::fclose(file);
    out.resize(offset);
    if (out.empty()) {
        set_error("image file is empty");
        return NK_ERROR_INVALID_DATA;
    }
    return NK_OK;
}

void compute_fit_dimensions(uint32_t src_w, uint32_t src_h, uint32_t max_w, uint32_t max_h,
                            uint32_t &dst_w, uint32_t &dst_h) {
    if (src_w <= max_w && src_h <= max_h) {
        dst_w = src_w;
        dst_h = src_h;
        return;
    }
    const uint64_t lhs = static_cast<uint64_t>(src_w) * static_cast<uint64_t>(max_h);
    const uint64_t rhs = static_cast<uint64_t>(max_w) * static_cast<uint64_t>(src_h);
    if (lhs >= rhs) {
        dst_w = max_w;
        const uint64_t scaled =
            (static_cast<uint64_t>(src_h) * static_cast<uint64_t>(max_w) + src_w / 2u) / src_w;
        dst_h = scaled < 1u ? 1u : static_cast<uint32_t>(scaled);
        if (dst_h > max_h)
            dst_h = max_h;
    } else {
        dst_h = max_h;
        const uint64_t scaled =
            (static_cast<uint64_t>(src_w) * static_cast<uint64_t>(max_h) + src_h / 2u) / src_h;
        dst_w = scaled < 1u ? 1u : static_cast<uint32_t>(scaled);
        if (dst_w > max_w)
            dst_w = max_w;
    }
}

nk_result resize_pixels_impl(const uint8_t *src_pixels, uint32_t src_w, uint32_t src_h,
                             nk_image_pixel_format pixel_format, uint32_t dst_w, uint32_t dst_h,
                             nk_image_resize_filter filter, uint8_t *dst_pixels) {
    stbir_pixel_layout layout{};
    stbir_datatype datatype{};
    if (!to_stbir_layout(pixel_format, layout, datatype)) {
        set_error("unsupported pixel format");
        return NK_ERROR_INVALID_ARGUMENT;
    }
    stbir_filter stbir_flt{};
    if (!to_stbir_filter(filter, stbir_flt)) {
        set_error("unsupported resize filter");
        return NK_ERROR_INVALID_ARGUMENT;
    }
    if (src_w == dst_w && src_h == dst_h) {
        uint32_t byte_count = 0;
        if (!checked_pixel_bytes(src_w, src_h, bytes_per_pixel(pixel_format), byte_count)) {
            set_error("image dimensions overflow output buffer size");
            return NK_ERROR_PAYLOAD_TOO_LARGE;
        }
        std::memcpy(dst_pixels, src_pixels, byte_count);
        return NK_OK;
    }

    STBIR_RESIZE resize;
    stbir_resize_init(&resize, src_pixels, static_cast<int>(src_w), static_cast<int>(src_h), 0,
                      dst_pixels, static_cast<int>(dst_w), static_cast<int>(dst_h), 0, layout,
                      datatype);
    if (filter != NK_IMAGE_FILTER_DEFAULT) {
        stbir_set_filters(&resize, stbir_flt, stbir_flt);
    }
    if (!stbir_resize_extended(&resize)) {
        set_error("image resize failed");
        return NK_ERROR_UNKNOWN;
    }
    return NK_OK;
}

struct EncodeSink {
    std::vector<uint8_t> bytes;
    bool overflow = false;
};

void write_to_sink(void *context, void *data, int size) {
    auto *sink = static_cast<EncodeSink *>(context);
    if (!sink || sink->overflow || !data || size <= 0)
        return;
    const size_t add = static_cast<size_t>(size);
    if (sink->bytes.size() > (std::numeric_limits<uint32_t>::max)() - add) {
        sink->overflow = true;
        return;
    }
    const auto *raw = static_cast<const uint8_t *>(data);
    sink->bytes.insert(sink->bytes.end(), raw, raw + add);
}

nk_result finish_encode(const EncodeSink &sink, uint8_t *out_bytes, uint32_t capacity,
                        uint32_t *inout_bytes) {
    if (sink.overflow) {
        set_error("encoded image exceeds 32-bit byte limit");
        return NK_ERROR_PAYLOAD_TOO_LARGE;
    }
    const uint32_t encoded_size = static_cast<uint32_t>(sink.bytes.size());
    *inout_bytes = encoded_size;
    if (!out_bytes || capacity < encoded_size) {
        return NK_ERROR_BUFFER_TOO_SMALL;
    }
    if (encoded_size > 0) {
        std::memcpy(out_bytes, sink.bytes.data(), encoded_size);
    }
    return NK_OK;
}

nk_result validate_encode_inputs(const uint8_t *pixels, uint32_t pixel_bytes, uint32_t width,
                                 uint32_t height, nk_image_pixel_format pixel_format,
                                 uint8_t *out_bytes, uint32_t *inout_bytes, uint32_t &out_bpp) {
    if (!inout_bytes) {
        set_error("inout_bytes is required");
        return NK_ERROR_INVALID_ARGUMENT;
    }
    const uint32_t capacity = *inout_bytes;
    if (!out_bytes && capacity != 0) {
        *inout_bytes = 0;
        set_error("a null output buffer requires a zero input capacity");
        return NK_ERROR_INVALID_ARGUMENT;
    }
    out_bpp = bytes_per_pixel(pixel_format);
    if (out_bpp == 0) {
        *inout_bytes = 0;
        set_error("unsupported pixel format");
        return NK_ERROR_INVALID_ARGUMENT;
    }
    if (width == 0 || height == 0 || width > NK_IMAGE_MAX_DIMENSION ||
        height > NK_IMAGE_MAX_DIMENSION) {
        *inout_bytes = 0;
        set_error("image dimensions must be within 1..65535");
        return NK_ERROR_INVALID_ARGUMENT;
    }
    uint32_t expected_bytes = 0;
    if (!checked_pixel_bytes(width, height, out_bpp, expected_bytes)) {
        *inout_bytes = 0;
        set_error("image dimensions overflow pixel buffer size");
        return NK_ERROR_PAYLOAD_TOO_LARGE;
    }
    if (!pixels || pixel_bytes != expected_bytes) {
        *inout_bytes = 0;
        set_error("pixel buffer length does not match width * height * bytes_per_pixel");
        return NK_ERROR_INVALID_ARGUMENT;
    }
    return NK_OK;
}

} // namespace

extern "C" {

nk_result NK_CALL nk_image_probe_memory(const uint8_t *data, uint32_t data_size,
                                        const nk_image_limits *limits, nk_image_info *out_info) {
    clear_error();
    const nk_result info_ok = validate_out_info(out_info);
    if (info_ok != NK_OK)
        return info_ok;
    EffectiveLimits resolved;
    const nk_result limits_ok = resolve_limits(limits, resolved);
    if (limits_ok != NK_OK)
        return limits_ok;
    nk_image_info probed{};
    const nk_result status = probe_memory_impl(data, data_size, resolved, probed);
    if (status == NK_OK)
        *out_info = probed;
    return status;
}

nk_result NK_CALL nk_image_probe_file(const char *path, const nk_image_limits *limits,
                                      nk_image_info *out_info) {
    clear_error();
    const nk_result info_ok = validate_out_info(out_info);
    if (info_ok != NK_OK)
        return info_ok;
    EffectiveLimits resolved;
    const nk_result limits_ok = resolve_limits(limits, resolved);
    if (limits_ok != NK_OK)
        return limits_ok;
    std::vector<uint8_t> bytes;
    const nk_result read_ok = read_file_bounded(path, resolved.max_input_bytes, bytes);
    if (read_ok != NK_OK)
        return read_ok;
    nk_image_info probed{};
    const nk_result status =
        probe_memory_impl(bytes.data(), static_cast<uint32_t>(bytes.size()), resolved, probed);
    if (status == NK_OK)
        *out_info = probed;
    return status;
}

nk_result NK_CALL nk_image_decode_memory(const uint8_t *data, uint32_t data_size,
                                         nk_image_pixel_format pixel_format,
                                         const nk_image_limits *limits, nk_image_info *out_info,
                                         uint8_t *out_pixels, uint32_t *inout_bytes) {
    clear_error();
    if (!inout_bytes) {
        set_error("inout_bytes is required");
        return NK_ERROR_INVALID_ARGUMENT;
    }
    const uint32_t capacity = *inout_bytes;
    *inout_bytes = 0;
    const nk_result info_ok = validate_out_info(out_info);
    if (info_ok != NK_OK)
        return info_ok;
    if (!out_pixels && capacity != 0) {
        set_error("a null output buffer requires a zero input capacity");
        return NK_ERROR_INVALID_ARGUMENT;
    }
    const uint32_t bpp = bytes_per_pixel(pixel_format);
    if (bpp == 0) {
        set_error("unsupported pixel format");
        return NK_ERROR_INVALID_ARGUMENT;
    }
    EffectiveLimits resolved;
    const nk_result limits_ok = resolve_limits(limits, resolved);
    if (limits_ok != NK_OK)
        return limits_ok;

    nk_image_info probed{};
    const nk_result probe_ok = probe_memory_impl(data, data_size, resolved, probed);
    if (probe_ok != NK_OK)
        return probe_ok;

    uint32_t required_bytes = 0;
    if (!checked_pixel_bytes(probed.width, probed.height, bpp, required_bytes)) {
        set_error("decoded image overflows 32-bit byte size");
        return NK_ERROR_PAYLOAD_TOO_LARGE;
    }

    *out_info = probed;
    *inout_bytes = required_bytes;
    if (!out_pixels || capacity < required_bytes) {
        return NK_ERROR_BUFFER_TOO_SMALL;
    }

    int decoded_w = 0;
    int decoded_h = 0;
    int decoded_channels = 0;
    using StbPixels = std::unique_ptr<uint8_t, decltype(&stbi_image_free)>;
    StbPixels pixels(stbi_load_from_memory(data, static_cast<int>(data_size), &decoded_w,
                                           &decoded_h, &decoded_channels, static_cast<int>(bpp)),
                     stbi_image_free);
    if (!pixels) {
        *inout_bytes = 0;
        set_error(stbi_failure_reason() ? stbi_failure_reason() : "image decode failed");
        return NK_ERROR_INVALID_DATA;
    }
    if (decoded_w <= 0 || decoded_h <= 0 || static_cast<uint32_t>(decoded_w) != probed.width ||
        static_cast<uint32_t>(decoded_h) != probed.height) {
        *inout_bytes = 0;
        set_error("decoded image dimensions did not match header probe");
        return NK_ERROR_INVALID_DATA;
    }

    std::memcpy(out_pixels, pixels.get(), required_bytes);
    return NK_OK;
}

nk_result NK_CALL nk_image_decode_file(const char *path, nk_image_pixel_format pixel_format,
                                       const nk_image_limits *limits, nk_image_info *out_info,
                                       uint8_t *out_pixels, uint32_t *inout_bytes) {
    clear_error();
    if (!inout_bytes) {
        set_error("inout_bytes is required");
        return NK_ERROR_INVALID_ARGUMENT;
    }
    const uint32_t capacity = *inout_bytes;
    *inout_bytes = 0;
    const nk_result info_ok = validate_out_info(out_info);
    if (info_ok != NK_OK)
        return info_ok;
    if (!out_pixels && capacity != 0) {
        set_error("a null output buffer requires a zero input capacity");
        return NK_ERROR_INVALID_ARGUMENT;
    }
    if (bytes_per_pixel(pixel_format) == 0) {
        set_error("unsupported pixel format");
        return NK_ERROR_INVALID_ARGUMENT;
    }
    EffectiveLimits resolved;
    const nk_result limits_ok = resolve_limits(limits, resolved);
    if (limits_ok != NK_OK)
        return limits_ok;

    std::vector<uint8_t> bytes;
    const nk_result read_ok = read_file_bounded(path, resolved.max_input_bytes, bytes);
    if (read_ok != NK_OK)
        return read_ok;

    *inout_bytes = capacity;
    return nk_image_decode_memory(bytes.data(), static_cast<uint32_t>(bytes.size()), pixel_format,
                                  limits, out_info, out_pixels, inout_bytes);
}

nk_result NK_CALL nk_image_resize(const uint8_t *src_pixels, uint32_t src_bytes, uint32_t src_width,
                                  uint32_t src_height, nk_image_pixel_format pixel_format,
                                  uint32_t dst_width, uint32_t dst_height,
                                  nk_image_resize_filter filter, uint8_t *out_pixels,
                                  uint32_t *inout_bytes) {
    clear_error();
    if (!inout_bytes) {
        set_error("inout_bytes is required");
        return NK_ERROR_INVALID_ARGUMENT;
    }
    const uint32_t capacity = *inout_bytes;
    *inout_bytes = 0;
    if (!out_pixels && capacity != 0) {
        set_error("a null output buffer requires a zero input capacity");
        return NK_ERROR_INVALID_ARGUMENT;
    }
    const uint32_t bpp = bytes_per_pixel(pixel_format);
    if (bpp == 0) {
        set_error("unsupported pixel format");
        return NK_ERROR_INVALID_ARGUMENT;
    }
    stbir_filter ignored_filter{};
    if (!to_stbir_filter(filter, ignored_filter)) {
        set_error("unsupported resize filter");
        return NK_ERROR_INVALID_ARGUMENT;
    }
    if (src_width == 0 || src_height == 0 || dst_width == 0 || dst_height == 0 ||
        src_width > NK_IMAGE_MAX_DIMENSION || src_height > NK_IMAGE_MAX_DIMENSION ||
        dst_width > NK_IMAGE_MAX_DIMENSION || dst_height > NK_IMAGE_MAX_DIMENSION) {
        set_error("resize dimensions must be within 1..65535");
        return NK_ERROR_INVALID_ARGUMENT;
    }
    uint32_t expected_src = 0;
    if (!checked_pixel_bytes(src_width, src_height, bpp, expected_src) || !src_pixels ||
        src_bytes != expected_src) {
        set_error("source pixel buffer length does not match src_width * src_height * bpp");
        return NK_ERROR_INVALID_ARGUMENT;
    }
    uint32_t required_dst = 0;
    if (!checked_pixel_bytes(dst_width, dst_height, bpp, required_dst)) {
        set_error("destination image overflows 32-bit byte size");
        return NK_ERROR_PAYLOAD_TOO_LARGE;
    }

    *inout_bytes = required_dst;
    if (!out_pixels || capacity < required_dst) {
        return NK_ERROR_BUFFER_TOO_SMALL;
    }

    return resize_pixels_impl(src_pixels, src_width, src_height, pixel_format, dst_width,
                              dst_height, filter, out_pixels);
}

nk_result NK_CALL nk_image_thumbnail_memory(const uint8_t *data, uint32_t data_size,
                                            uint32_t max_width, uint32_t max_height,
                                            nk_image_pixel_format pixel_format,
                                            nk_image_resize_filter filter,
                                            const nk_image_limits *limits, nk_image_info *out_info,
                                            uint8_t *out_pixels, uint32_t *inout_bytes) {
    clear_error();
    if (!inout_bytes) {
        set_error("inout_bytes is required");
        return NK_ERROR_INVALID_ARGUMENT;
    }
    const uint32_t capacity = *inout_bytes;
    *inout_bytes = 0;
    const nk_result info_ok = validate_out_info(out_info);
    if (info_ok != NK_OK)
        return info_ok;
    if (!out_pixels && capacity != 0) {
        set_error("a null output buffer requires a zero input capacity");
        return NK_ERROR_INVALID_ARGUMENT;
    }
    if (max_width == 0 || max_height == 0 || max_width > NK_IMAGE_MAX_DIMENSION ||
        max_height > NK_IMAGE_MAX_DIMENSION) {
        set_error("thumbnail bounds must be within 1..65535");
        return NK_ERROR_INVALID_ARGUMENT;
    }
    const uint32_t bpp = bytes_per_pixel(pixel_format);
    if (bpp == 0) {
        set_error("unsupported pixel format");
        return NK_ERROR_INVALID_ARGUMENT;
    }
    stbir_filter ignored_filter{};
    if (!to_stbir_filter(filter, ignored_filter)) {
        set_error("unsupported resize filter");
        return NK_ERROR_INVALID_ARGUMENT;
    }
    EffectiveLimits resolved;
    const nk_result limits_ok = resolve_limits(limits, resolved);
    if (limits_ok != NK_OK)
        return limits_ok;

    nk_image_info probed{};
    const nk_result probe_ok = probe_memory_impl(data, data_size, resolved, probed);
    if (probe_ok != NK_OK)
        return probe_ok;

    uint32_t dst_w = 0;
    uint32_t dst_h = 0;
    compute_fit_dimensions(probed.width, probed.height, max_width, max_height, dst_w, dst_h);

    uint32_t required_bytes = 0;
    if (!checked_pixel_bytes(dst_w, dst_h, bpp, required_bytes)) {
        set_error("thumbnail image overflows 32-bit byte size");
        return NK_ERROR_PAYLOAD_TOO_LARGE;
    }

    out_info->struct_size = sizeof(nk_image_info);
    out_info->format = probed.format;
    out_info->width = dst_w;
    out_info->height = dst_h;
    out_info->channels = bpp;
    out_info->reserved = 0;
    *inout_bytes = required_bytes;

    if (!out_pixels || capacity < required_bytes) {
        return NK_ERROR_BUFFER_TOO_SMALL;
    }

    int decoded_w = 0;
    int decoded_h = 0;
    int decoded_channels = 0;
    using StbPixels = std::unique_ptr<uint8_t, decltype(&stbi_image_free)>;
    StbPixels pixels(stbi_load_from_memory(data, static_cast<int>(data_size), &decoded_w,
                                           &decoded_h, &decoded_channels, static_cast<int>(bpp)),
                     stbi_image_free);
    if (!pixels) {
        *inout_bytes = 0;
        set_error(stbi_failure_reason() ? stbi_failure_reason() : "image decode failed");
        return NK_ERROR_INVALID_DATA;
    }
    if (decoded_w <= 0 || decoded_h <= 0 || static_cast<uint32_t>(decoded_w) != probed.width ||
        static_cast<uint32_t>(decoded_h) != probed.height) {
        *inout_bytes = 0;
        set_error("decoded image dimensions did not match header probe");
        return NK_ERROR_INVALID_DATA;
    }

    return resize_pixels_impl(pixels.get(), probed.width, probed.height, pixel_format, dst_w, dst_h,
                              filter, out_pixels);
}

nk_result NK_CALL nk_image_encode_png(const uint8_t *pixels, uint32_t pixel_bytes, uint32_t width,
                                      uint32_t height, nk_image_pixel_format pixel_format,
                                      uint8_t *out_bytes, uint32_t *inout_bytes) {
    clear_error();
    uint32_t bpp = 0;
    const nk_result valid = validate_encode_inputs(pixels, pixel_bytes, width, height, pixel_format,
                                                   out_bytes, inout_bytes, bpp);
    if (valid != NK_OK)
        return valid;
    const uint32_t capacity = *inout_bytes;
    *inout_bytes = 0;

    EncodeSink sink;
    const int stride = static_cast<int>(width * bpp);
    if (!stbi_write_png_to_func(write_to_sink, &sink, static_cast<int>(width),
                                static_cast<int>(height), static_cast<int>(bpp), pixels, stride)) {
        set_error("PNG encode failed");
        return NK_ERROR_UNKNOWN;
    }
    return finish_encode(sink, out_bytes, capacity, inout_bytes);
}

nk_result NK_CALL nk_image_encode_jpeg(const uint8_t *pixels, uint32_t pixel_bytes, uint32_t width,
                                       uint32_t height, nk_image_pixel_format pixel_format,
                                       uint32_t quality, uint8_t *out_bytes,
                                       uint32_t *inout_bytes) {
    clear_error();
    uint32_t bpp = 0;
    const nk_result valid = validate_encode_inputs(pixels, pixel_bytes, width, height, pixel_format,
                                                   out_bytes, inout_bytes, bpp);
    if (valid != NK_OK)
        return valid;
    const uint32_t capacity = *inout_bytes;
    *inout_bytes = 0;

    uint32_t effective_quality =
        quality == 0 ? static_cast<uint32_t>(NK_IMAGE_DEFAULT_JPEG_QUALITY) : quality;
    if (effective_quality > 100u)
        effective_quality = 100u;

    EncodeSink sink;
    if (!stbi_write_jpg_to_func(write_to_sink, &sink, static_cast<int>(width),
                                static_cast<int>(height), static_cast<int>(bpp), pixels,
                                static_cast<int>(effective_quality))) {
        set_error("JPEG encode failed");
        return NK_ERROR_UNKNOWN;
    }
    return finish_encode(sink, out_bytes, capacity, inout_bytes);
}

const char *NK_CALL nk_image_last_error(void) {
    return last_error.c_str();
}

} // extern "C"
