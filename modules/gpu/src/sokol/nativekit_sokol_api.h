#ifndef NATIVEKIT_SOKOL_API_H
#define NATIVEKIT_SOKOL_API_H

#include "sokol_gfx.h"
#include "nativekit_graphics.h"

typedef struct nk_sokol_transfer_api nk_sokol_transfer_api;

#if defined(NK_SOKOL_API_PREFIX)
#define NK_SOKOL_API_CAT2(a, b) a##b
#define NK_SOKOL_API_CAT(a, b) NK_SOKOL_API_CAT2(a, b)
#define nk_sokol_get_api NK_SOKOL_API_CAT(NK_SOKOL_API_PREFIX, get_api)
#endif

#ifdef __cplusplus
extern "C" {
#endif

/** NativeKit lease plus the dispatch table for one Sokol runtime. */
typedef struct nk_sokol_api {
    const sg_api *gfx;
    sg_features (*query_features)(void);
    sg_limits (*query_limits)(void);
    sg_pixelformat_info (*query_pixelformat)(sg_pixel_format format);
    int (*query_max_samples)(void);
    void (*update_buffer)(sg_buffer buffer, const sg_range *data);
    int (*update_buffer_range)(sg_buffer buffer, size_t offset, const sg_range *data);
    int (*update_image_region)(sg_image image, uint32_t x, uint32_t y, uint32_t width,
                               uint32_t height, const void *pixels, uint32_t row_pitch);
    void (*apply_viewport)(int x, int y, int width, int height, bool origin_top_left);
    void (*dispatch)(int num_groups_x, int num_groups_y, int num_groups_z);
    void (*draw_ex)(int base_element, int num_elements, int num_instances, int base_vertex,
                    int base_instance);
    int (*draw_indexed_indirect)(sg_buffer commands, uint32_t offset, bool barrier);
    /* NULL where the backend has no native multi-draw. `stride` is never zero. */
    int (*multi_draw_indexed_indirect)(sg_buffer commands, uint32_t offset, uint32_t draw_count,
                                       uint32_t stride, bool barrier);
    const nk_sokol_transfer_api *transfer;
    int (*runtime_acquire)(const sg_desc *desc, nk_graphics_device device, uint64_t native_device);
    int (*runtime_is_compatible)(const sg_desc *desc, nk_graphics_device device,
                                 uint64_t native_device);
    void (*runtime_release)(void);
    uint32_t (*external_image_create)(sg_image image, sg_view view, int32_t width, int32_t height);
    void (*external_image_release)(uint32_t image);
    int (*external_image_resolve)(uint32_t image, sg_view *out_view, int32_t *out_width,
                                  int32_t *out_height);
    const char *(*last_log_message)(void);
    void (*clear_last_log_message)(void);
    sg_buffer_info (*query_buffer_info)(sg_buffer buffer);
    bool (*query_buffer_will_overflow)(sg_buffer buffer, size_t size);
} nk_sokol_api;

const nk_sokol_api *nk_sokol_get_api(void);
const nk_sokol_api *nk_sokol_glcore_get_api(void);
const nk_sokol_api *nk_sokol_gles3_get_api(void);
#if defined(NK_SOKOL_MULTI_CONTEXT)
#if defined(NK_SOKOL_RUNTIME_MATRIX)
const nk_sokol_api *nk_sokol_glcore_secondary_get_api(void);
const nk_sokol_api *nk_sokol_gles3_secondary_get_api(void);
#else
const nk_sokol_api *nk_sokol_secondary_get_api(void);
#endif
#endif

#ifdef __cplusplus
}
#endif

#endif
