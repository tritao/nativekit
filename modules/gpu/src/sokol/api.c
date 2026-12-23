#include "nativekit_sokol_api.h"

#include "nativekit_sokol_runtime.h"

static nk_sokol_api api;

const nk_sokol_api *nk_sokol_get_api(void) {
    if (!api.gfx) {
        api.gfx = sg_query_api();
        api.query_features = sg_query_features;
        api.query_limits = sg_query_limits;
        api.query_pixelformat = sg_query_pixelformat;
        api.query_max_samples = nk_sokol_query_max_samples;
        api.update_buffer = sg_update_buffer;
        api.update_buffer_range = nk_sokol_update_buffer_range;
        api.update_image_region = nk_sokol_update_image_region;
        api.apply_viewport = sg_apply_viewport;
        api.dispatch = sg_dispatch;
        api.draw_ex = sg_draw_ex;
#if defined(NK_SOKOL_BACKEND_GLCORE) && defined(__linux__)
        api.draw_indexed_indirect = nk_sokol_draw_indexed_indirect;
        api.multi_draw_indexed_indirect = nk_sokol_multi_draw_indexed_indirect;
#endif
        api.transfer = nk_sokol_transfer_get_api();
        api.runtime_acquire = nk_sokol_runtime_acquire;
        api.runtime_is_compatible = nk_sokol_runtime_is_compatible;
        api.runtime_release = nk_sokol_runtime_release;
        api.external_image_create = nk_sokol_external_image_create;
        api.external_image_release = nk_sokol_external_image_release;
        api.external_image_resolve = nk_sokol_external_image_resolve;
        api.last_log_message = nk_sokol_last_log_message;
        api.clear_last_log_message = nk_sokol_clear_last_log_message;
        api.query_buffer_info = sg_query_buffer_info;
        api.query_buffer_will_overflow = sg_query_buffer_will_overflow;
    }
    return &api;
}
