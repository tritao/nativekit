// ABI layout checks, the API version, and the handle tables every C API unit shares.

#include "api_internal.h"

#include "prepare/prepared_path.h"

static_assert(sizeof(nkcanvas_command_header) == sizeof(nkcanvas::CommandHeader));
static_assert(sizeof(nkcanvas_draw_rect_border_command) == sizeof(nkcanvas::DrawRectBorderCommand));
static_assert(sizeof(nkcanvas_text_metrics) == 5 * sizeof(uint32_t));
static_assert(sizeof(nkcanvas_text_position) == 2 * sizeof(uint32_t));
static_assert(sizeof(nkcanvas_text_caret) == 7 * sizeof(uint32_t));
static_assert(sizeof(nkcanvas_text_rect) == 5 * sizeof(uint32_t));
static_assert(sizeof(nkcanvas_text_style) == 4 * sizeof(uint32_t));
static_assert(sizeof(nkcanvas_paragraph_style) == 6 * sizeof(uint32_t));
static_assert(sizeof(nkcanvas_path_element) == 7 * sizeof(uint32_t));
static_assert(sizeof(nkcanvas_color) == 4 * sizeof(uint32_t));
static_assert(sizeof(nkcanvas_gradient_stop) == 5 * sizeof(uint32_t));
static_assert(nkcanvas::kMaxPreparedGradientStops == NKCANVAS_GRADIENT_MAX_STOPS);
static_assert(sizeof(nkcanvas_transform_command) == sizeof(nkcanvas::SetTransformCommand));
static_assert(sizeof(nkcanvas_resource_command) == sizeof(nkcanvas::DrawResourceCommand));
static_assert(sizeof(nkcanvas_scalar_command) == sizeof(nkcanvas::SetGlobalAlphaCommand));
static_assert(sizeof(nkcanvas_composite_command) == sizeof(nkcanvas::SetCompositeModeCommand));
static_assert(sizeof(nkcanvas_rect_command) == sizeof(nkcanvas::ClipRectCommand));
static_assert(sizeof(nkcanvas_draw_rect_command) == sizeof(nkcanvas::DrawRectResourceCommand));
static_assert(sizeof(nkcanvas_layer_command) == sizeof(nkcanvas::BeginLayerCommand));
static_assert(sizeof(nkcanvas_custom_effect_descriptor) ==
              sizeof(nkcanvas::CustomEffectDescriptor));
static_assert(sizeof(nkcanvas_effect_op_command) == sizeof(nkcanvas::EffectOpCommand));
static_assert(sizeof(nkcanvas_stroke_path_command) == sizeof(nkcanvas::StrokePathCommand));

namespace nkcanvas_api {

// The handle tables are never destroyed. A program may exit with handles still live, and their
// teardown then would call into NativeKit GPU after its own statics are gone; the operating system
// reclaims everything at exit anyway.
std::mutex lists_mutex;
std::vector<DisplayListSlot> &lists = *new std::vector<DisplayListSlot>();
std::mutex resources_mutex;
std::vector<ResourceSlot> &resources = *new std::vector<ResourceSlot>();
std::mutex renderers_mutex;
std::deque<RendererSlot> &renderers = *new std::deque<RendererSlot>();
std::shared_mutex renderer_execution_mutex;
std::mutex renderer_cpu_mutex;

} // namespace nkcanvas_api

extern "C" uint32_t nkcanvas_api_version(void) {
    return NKCANVAS_API_VERSION;
}
