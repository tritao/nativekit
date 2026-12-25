#ifndef NATIVEKIT_SOKOL_RUNTIME_H
#define NATIVEKIT_SOKOL_RUNTIME_H

#include "nativekit_sokol_backend_config.h"
#include "nativekit_graphics.h"
#include "sokol_gfx.h"

#if defined(NK_SOKOL_RUNTIME_PREFIX)
#define NK_SOKOL_RUNTIME_CAT2(a, b) a##b
#define NK_SOKOL_RUNTIME_CAT(a, b) NK_SOKOL_RUNTIME_CAT2(a, b)
#define nk_sokol_draw_indexed_indirect                                                             \
    NK_SOKOL_RUNTIME_CAT(NK_SOKOL_RUNTIME_PREFIX, draw_indexed_indirect)
#define nk_sokol_multi_draw_indexed_indirect                                                       \
    NK_SOKOL_RUNTIME_CAT(NK_SOKOL_RUNTIME_PREFIX, multi_draw_indexed_indirect)
#define nk_sokol_runtime_acquire NK_SOKOL_RUNTIME_CAT(NK_SOKOL_RUNTIME_PREFIX, acquire)
#define nk_sokol_runtime_is_compatible NK_SOKOL_RUNTIME_CAT(NK_SOKOL_RUNTIME_PREFIX, is_compatible)
#define nk_sokol_runtime_release NK_SOKOL_RUNTIME_CAT(NK_SOKOL_RUNTIME_PREFIX, release)
#define nk_sokol_query_max_samples NK_SOKOL_RUNTIME_CAT(NK_SOKOL_RUNTIME_PREFIX, query_max_samples)
#define nk_sokol_update_buffer_range                                                               \
    NK_SOKOL_RUNTIME_CAT(NK_SOKOL_RUNTIME_PREFIX, update_buffer_range)
#define nk_sokol_update_image_region                                                               \
    NK_SOKOL_RUNTIME_CAT(NK_SOKOL_RUNTIME_PREFIX, update_image_region)
#define nk_sokol_external_image_create                                                             \
    NK_SOKOL_RUNTIME_CAT(NK_SOKOL_RUNTIME_PREFIX, external_image_create)
#define nk_sokol_external_image_release                                                            \
    NK_SOKOL_RUNTIME_CAT(NK_SOKOL_RUNTIME_PREFIX, external_image_release)
#define nk_sokol_external_image_resolve                                                            \
    NK_SOKOL_RUNTIME_CAT(NK_SOKOL_RUNTIME_PREFIX, external_image_resolve)
#define nk_sokol_transfer_get_api NK_SOKOL_RUNTIME_CAT(NK_SOKOL_RUNTIME_PREFIX, transfer_get_api)
#define nk_sokol_last_log_message NK_SOKOL_RUNTIME_CAT(NK_SOKOL_RUNTIME_PREFIX, last_log_message)
#define nk_sokol_clear_last_log_message                                                            \
    NK_SOKOL_RUNTIME_CAT(NK_SOKOL_RUNTIME_PREFIX, clear_last_log_message)
#endif

#ifdef __cplusplus
extern "C" {
#endif

int nk_sokol_draw_indexed_indirect(sg_buffer commands, uint32_t offset, bool barrier);
int nk_sokol_multi_draw_indexed_indirect(sg_buffer commands, uint32_t offset, uint32_t draw_count,
                                         uint32_t stride, bool barrier);

/* Internal NativeKit-wide lease for Sokol's process-global runtime. */
/*
 * Every NativeKit Sokol owner must use compatible environment defaults. The
 * first owner establishes the native-device and color/depth/sample identity;
 * later owners retain the lease only when they request the same configuration
 * on that native device.  The logical NativeKit device remains a per-surface
 * lifetime token and is therefore not suitable as the runtime identity.
 */
int nk_sokol_runtime_acquire(const sg_desc *desc, nk_graphics_device device,
                             uint64_t native_device);
int nk_sokol_runtime_is_compatible(const sg_desc *desc, nk_graphics_device device,
                                   uint64_t native_device);
void nk_sokol_runtime_release(void);
int nk_sokol_query_max_samples(void);

/* Writes `data` at `offset` into a dynamic-update buffer's current contents, leaving the rest as it
 * is. Returns 0, having written nothing, when the backend can only replace the whole buffer; the
 * caller then uses sg_update_buffer with complete contents. */
int nk_sokol_update_buffer_range(sg_buffer buffer, size_t offset, const sg_range *data);

/* Updates a 2D subregion of an existing single-mip, single-layer, non-MSAA image in place.
 * Returns 1 if the backend updated the texture directly, or 0 (having written nothing) when
 * the backend or image shape requires recreating the image with complete contents. */
int nk_sokol_update_image_region(sg_image image, uint32_t x, uint32_t y, uint32_t width,
                                 uint32_t height, const void *pixels, uint32_t row_pitch);

/* The most recent panic/error message Sokol's installed logger captured
 * (e.g. "buffer pool exhausted"), or NULL if none is pending. Valid only
 * right after a failed sg_make_*()/sg_alloc_*() call; read and clear it in
 * the same breath as reporting that failure. */
const char *nk_sokol_last_log_message(void);
void nk_sokol_clear_last_log_message(void);

/* Shared, retained sampled images used to bridge Sokol producers to consumers. */
uint32_t nk_sokol_external_image_create(sg_image image, sg_view view, int32_t width,
                                        int32_t height);
void nk_sokol_external_image_release(uint32_t image);
int nk_sokol_external_image_resolve(uint32_t image, sg_view *out_view, int32_t *out_width,
                                    int32_t *out_height);

typedef struct nk_sokol_transfer_api nk_sokol_transfer_api;

/* Transfer callbacks use a third result for a valid operation that the
 * selected backend cannot express for the requested resource shape. Keep
 * this distinction out of the public API while allowing the adapter to
 * report NKGPU_ERROR_UNSUPPORTED instead of collapsing it into UNKNOWN. */
enum {
    NK_SOKOL_TRANSFER_FAILED = 0,
    NK_SOKOL_TRANSFER_OK = 1,
    NK_SOKOL_TRANSFER_UNSUPPORTED = 2,
};

struct nk_sokol_transfer_api {
    uint32_t (*buffer_copy)(sg_buffer source, uint32_t source_offset, sg_buffer destination,
                            uint32_t destination_offset, uint32_t size);
    uint32_t (*image_copy)(sg_image source, uint32_t source_mip, uint32_t source_layer,
                           uint32_t source_x, uint32_t source_y, sg_image destination,
                           uint32_t destination_mip, uint32_t destination_layer,
                           uint32_t destination_x, uint32_t destination_y, uint32_t width,
                           uint32_t height);
    uint32_t (*buffer_to_image)(sg_buffer source, uint32_t source_offset, uint32_t row_pitch,
                                sg_image destination, uint32_t mip_level, uint32_t layer,
                                uint32_t x, uint32_t y, uint32_t width, uint32_t height);
    uint32_t (*image_to_buffer)(sg_image source, uint32_t mip_level, uint32_t layer, uint32_t x,
                                uint32_t y, uint32_t width, uint32_t height, sg_buffer destination,
                                uint32_t destination_offset, uint32_t row_pitch);
    uint32_t (*readback_begin)(sg_image source, uint32_t mip_level, uint32_t layer, uint32_t x,
                               uint32_t y, uint32_t width, uint32_t height);
    uint32_t (*readback_begin_buffer)(sg_buffer source, uint32_t offset, uint32_t size);
    uint32_t (*readback_status)(uint32_t readback);
    uint32_t (*readback_size)(uint32_t readback);
    uint32_t (*readback_row_pitch)(uint32_t readback);
    int (*readback_read)(uint32_t readback, void *destination, uint32_t size);
    void (*readback_destroy)(uint32_t readback);
    int (*begin_pass)(void);
    int (*end_pass)(void);
    uint32_t (*timestamp_begin)(void);
    int (*timestamp_end)(uint32_t timestamp);
    uint32_t (*timestamp_status)(uint32_t timestamp);
    uint64_t (*timestamp_elapsed_ns)(uint32_t timestamp);
    void (*timestamp_destroy)(uint32_t timestamp);
    int (*timestamp_supported)(void);
};

const nk_sokol_transfer_api *nk_sokol_transfer_get_api(void);
#if defined(NK_SOKOL_BACKEND_D3D11)
const nk_sokol_transfer_api *nk_sokol_d3d11_transfer_get_api(void);
void nk_sokol_d3d11_transfer_shutdown(void);
int nk_sokol_d3d11_query_max_samples(void);
#elif defined(NK_SOKOL_BACKEND_METAL)
const nk_sokol_transfer_api *nk_sokol_metal_transfer_get_api(void);
void nk_sokol_metal_transfer_shutdown(void);
int nk_sokol_metal_query_max_samples(void);
#endif

#ifdef __cplusplus
}
#endif

#endif
