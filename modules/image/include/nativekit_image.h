#ifndef NATIVEKIT_IMAGE_H
#define NATIVEKIT_IMAGE_H

/* ------------------------------------------------------------------------- */
/* Dependencies                                                              */
/* ------------------------------------------------------------------------- */

#include <stdint.h>
#include "nativekit.h"

/* ------------------------------------------------------------------------- */
/* Export macros                                                             */
/* ------------------------------------------------------------------------- */

#if defined(_WIN32)
#if defined(NKI_STATIC)
#define NKI_API
#elif defined(NKI_BUILDING_LIBRARY)
#define NKI_API __declspec(dllexport)
#else
#define NKI_API __declspec(dllimport)
#endif
#else
#define NKI_API __attribute__((visibility("default")))
#endif

#ifdef __cplusplus
extern "C" {
#endif

/* ------------------------------------------------------------------------- */
/* Limits and constants                                                      */
/* ------------------------------------------------------------------------- */

enum {
    /** Default upper bound on encoded input bytes (64 MiB). */
    NK_IMAGE_DEFAULT_MAX_INPUT_BYTES = 64u * 1024u * 1024u,
    /** Default upper bound on image width or height in pixels. */
    NK_IMAGE_DEFAULT_MAX_DIMENSION = 16384u,
    /** Default upper bound on total pixel count (64 megapixels). */
    NK_IMAGE_DEFAULT_MAX_PIXELS = 67108864u,
    /** Hard upper bound on image width or height accepted by this module. */
    NK_IMAGE_MAX_DIMENSION = 65535u,
    /** Default JPEG encoder quality (1..100). */
    NK_IMAGE_DEFAULT_JPEG_QUALITY = 85u
};

/* ------------------------------------------------------------------------- */
/* Enums and structures                                                      */
/* ------------------------------------------------------------------------- */

/** Encoded raster container format recognized by probe and decode. */
typedef uint32_t nk_image_format;
enum NK_ENUM(nk_image_format) {
    /** Unrecognized or unspecified encoded image format. */
    NK_IMAGE_FORMAT_UNKNOWN = 0,
    /** Portable Network Graphics (PNG). */
    NK_IMAGE_FORMAT_PNG = 1,
    /** JPEG / JFIF. */
    NK_IMAGE_FORMAT_JPEG = 2,
    /** Graphics Interchange Format (GIF87a / GIF89a). */
    NK_IMAGE_FORMAT_GIF = 3,
    /** Windows / OS/2 Device Independent Bitmap (BMP). */
    NK_IMAGE_FORMAT_BMP = 4
};

/** Tightly packed CPU pixel layout accepted by decode, resize, and encode. */
typedef uint32_t nk_image_pixel_format;
enum NK_ENUM(nk_image_pixel_format) {
    /** 8-bit unsigned RGBA, 4 bytes per pixel, non-premultiplied sRGB + linear alpha. */
    NK_IMAGE_PIXEL_RGBA8 = 1,
    /** 8-bit unsigned RGB, 3 bytes per pixel, sRGB. */
    NK_IMAGE_PIXEL_RGB8 = 2,
    /** 8-bit unsigned single-channel grayscale, 1 byte per pixel. */
    NK_IMAGE_PIXEL_GRAY8 = 3
};

/** Resampling kernel used by resize and thumbnail operations. */
typedef uint32_t nk_image_resize_filter;
enum NK_ENUM(nk_image_resize_filter) {
    /** Automatic default (Mitchell when downsampling, Catmull-Rom when upsampling). */
    NK_IMAGE_FILTER_DEFAULT = 0,
    /** Box / area averaging filter. */
    NK_IMAGE_FILTER_BOX = 1,
    /** Bilinear triangle filter. */
    NK_IMAGE_FILTER_TRIANGLE = 2,
    /** Smooth cubic B-spline filter. */
    NK_IMAGE_FILTER_CUBIC_BSPLINE = 3,
    /** Sharp Catmull-Rom bicubic filter. */
    NK_IMAGE_FILTER_CATMULL_ROM = 4,
    /** Balanced Mitchell-Netravali cubic filter. */
    NK_IMAGE_FILTER_MITCHELL = 5,
    /** Nearest-neighbor point sampling. */
    NK_IMAGE_FILTER_POINT = 6
};

/**
 * Resource bounds enforced before pixel allocation. Pass NULL or set any field
 * to zero to use the corresponding NK_IMAGE_DEFAULT_* ceiling.
 */
typedef struct nk_image_limits {
    /** Set to sizeof(nk_image_limits) before calling. */
    uint32_t struct_size NK_STRUCT_SIZE;
    /** Maximum encoded input size in bytes, or 0 for default. */
    uint32_t max_input_bytes;
    /** Maximum image width in pixels, or 0 for default. */
    uint32_t max_width;
    /** Maximum image height in pixels, or 0 for default. */
    uint32_t max_height;
    /** Maximum width * height pixel count, or 0 for default. */
    uint64_t max_pixels;
} nk_image_limits;

/** Metadata reported by probe, decode, and thumbnail calls. */
typedef struct nk_image_info {
    /** Set to sizeof(nk_image_info) before calling. */
    uint32_t struct_size NK_STRUCT_SIZE;
    /** Detected encoded container format. */
    nk_image_format format;
    /** Image width in pixels. */
    uint32_t width;
    /** Image height in pixels. */
    uint32_t height;
    /** Native source channel count reported by the header (or output channels for thumbnails). */
    uint32_t channels;
    /** Reserved for future metadata; always zero. */
    uint32_t reserved;
} nk_image_info;

/* ------------------------------------------------------------------------- */
/* Probe                                                                     */
/* ------------------------------------------------------------------------- */

/**
 * Inspect encoded image bytes without decoding pixels.
 * Rejects inputs exceeding `limits` with NK_ERROR_PAYLOAD_TOO_LARGE and
 * unrecognized or malformed headers with NK_ERROR_INVALID_DATA.
 */
NKI_API nk_result NK_CALL nk_image_probe_memory(const uint8_t *data NK_IN_ARRAY(data_size),
                                                uint32_t data_size,
                                                const nk_image_limits *NK_NULLABLE limits,
                                                nk_image_info *out_info NK_OUT);

/**
 * Inspect an encoded image file without decoding pixels.
 * Missing files return NK_ERROR_NOT_FOUND; files larger than `max_input_bytes`
 * return NK_ERROR_PAYLOAD_TOO_LARGE before reading.
 */
NKI_API nk_result NK_CALL nk_image_probe_file(const char *path NK_UTF8,
                                              const nk_image_limits *NK_NULLABLE limits,
                                              nk_image_info *out_info NK_OUT);

/* ------------------------------------------------------------------------- */
/* Decode                                                                    */
/* ------------------------------------------------------------------------- */

/**
 * Decode encoded image bytes into tightly packed pixels of `pixel_format`.
 *
 * Pass `out_pixels == NULL` with `*inout_bytes == 0` to probe dimensions and
 * query the required output byte count without decoding pixels; this sets
 * `*out_info` and `*inout_bytes` and returns NK_ERROR_BUFFER_TOO_SMALL. A short
 * buffer is never partially written.
 */
NKI_API nk_result NK_CALL nk_image_decode_memory(
    const uint8_t *data NK_IN_ARRAY(data_size), uint32_t data_size,
    nk_image_pixel_format pixel_format, const nk_image_limits *NK_NULLABLE limits,
    nk_image_info *out_info NK_OUT, uint8_t *NK_NULLABLE out_pixels NK_OUT_BUFFER(inout_bytes),
    uint32_t *inout_bytes NK_INOUT);

/**
 * Decode an encoded image file into tightly packed pixels of `pixel_format`.
 * Follows the same two-step buffer sizing and limit rules as nk_image_decode_memory().
 */
NKI_API nk_result NK_CALL nk_image_decode_file(
    const char *path NK_UTF8, nk_image_pixel_format pixel_format,
    const nk_image_limits *NK_NULLABLE limits, nk_image_info *out_info NK_OUT,
    uint8_t *NK_NULLABLE out_pixels NK_OUT_BUFFER(inout_bytes), uint32_t *inout_bytes NK_INOUT);

/* ------------------------------------------------------------------------- */
/* Resize and thumbnail                                                      */
/* ------------------------------------------------------------------------- */

/**
 * Resize a tightly packed pixel buffer from `(src_width, src_height)` to
 * `(dst_width, dst_height)` using `filter`.
 *
 * Pass `out_pixels == NULL` with `*inout_bytes == 0` to query the required
 * byte count (`dst_width * dst_height * bytes_per_pixel`).
 */
NKI_API nk_result NK_CALL nk_image_resize(
    const uint8_t *src_pixels NK_IN_ARRAY(src_bytes), uint32_t src_bytes, uint32_t src_width,
    uint32_t src_height, nk_image_pixel_format pixel_format, uint32_t dst_width,
    uint32_t dst_height, nk_image_resize_filter filter,
    uint8_t *NK_NULLABLE out_pixels NK_OUT_BUFFER(inout_bytes), uint32_t *inout_bytes NK_INOUT);

/**
 * Decode encoded image bytes and fit them inside `(max_width, max_height)` while
 * preserving aspect ratio without upscaling images that already fit.
 *
 * `out_info` receives the resulting thumbnail width, height, and source format.
 * Passing `out_pixels == NULL` computes the fitted dimensions and required byte
 * count from the header alone without decoding pixels.
 */
NKI_API nk_result NK_CALL nk_image_thumbnail_memory(
    const uint8_t *data NK_IN_ARRAY(data_size), uint32_t data_size, uint32_t max_width,
    uint32_t max_height, nk_image_pixel_format pixel_format, nk_image_resize_filter filter,
    const nk_image_limits *NK_NULLABLE limits, nk_image_info *out_info NK_OUT,
    uint8_t *NK_NULLABLE out_pixels NK_OUT_BUFFER(inout_bytes), uint32_t *inout_bytes NK_INOUT);

/* ------------------------------------------------------------------------- */
/* Encode                                                                    */
/* ------------------------------------------------------------------------- */

/**
 * Encode tightly packed pixels as PNG into `out_bytes`.
 *
 * Pass `out_bytes == NULL` or a smaller buffer to query the required encoded
 * size (returns NK_ERROR_BUFFER_TOO_SMALL with `*inout_bytes` set).
 */
NKI_API nk_result NK_CALL nk_image_encode_png(
    const uint8_t *pixels NK_IN_ARRAY(pixel_bytes), uint32_t pixel_bytes, uint32_t width,
    uint32_t height, nk_image_pixel_format pixel_format,
    uint8_t *NK_NULLABLE out_bytes NK_OUT_BUFFER(inout_bytes) NK_INITIAL_CAPACITY(65536),
    uint32_t *inout_bytes NK_INOUT);

/**
 * Encode tightly packed pixels as JPEG into `out_bytes`.
 * `quality` is clamped to 1..100; pass 0 for NK_IMAGE_DEFAULT_JPEG_QUALITY (85).
 */
NKI_API nk_result NK_CALL nk_image_encode_jpeg(
    const uint8_t *pixels NK_IN_ARRAY(pixel_bytes), uint32_t pixel_bytes, uint32_t width,
    uint32_t height, nk_image_pixel_format pixel_format, uint32_t quality,
    uint8_t *NK_NULLABLE out_bytes NK_OUT_BUFFER(inout_bytes) NK_INITIAL_CAPACITY(65536),
    uint32_t *inout_bytes NK_INOUT);

/* ------------------------------------------------------------------------- */
/* Diagnostics                                                               */
/* ------------------------------------------------------------------------- */

/** Thread-local diagnostic for the most recent image call. */
NKI_API const char *NK_CALL nk_image_last_error(void) NK_RETURNS_BORROWED_UTF8;

#ifdef __cplusplus
}
#endif

#endif
