#ifndef NATIVEKIT_CANVAS_RENDER_PLAN_EXECUTOR_H
#define NATIVEKIT_CANVAS_RENDER_PLAN_EXECUTOR_H

#include "canvas_internal_api.h"
#include "nativekit_graphics.h"
#include "compositor/render_plan.h"
#include "render/frame_resources.h"
#include "render/sealed_render_plan.h"
#include "render/canvas_renderer.h"

namespace nkcanvas {

struct WindowTarget {
    ResourceId id{};
    nk_surface_frame_target frame_target{};
};

struct RenderExecutionError {
    uint32_t pass_index = 0;
    uint32_t command_index = 0;
    const char *message = nullptr;
};

NKCANVAS_INTERNAL_API bool execute_render_plan(CanvasRenderer &renderer, const RenderPlan &plan,
                                               const FrameResources &resources,
                                               const WindowTarget &window,
                                               RenderExecutionError *error = nullptr);

/** Executes a sealed plan; the plan and its resources stay alive for the call. */
NKCANVAS_INTERNAL_API bool execute_render_plan(CanvasRenderer &renderer,
                                               const SealedRenderPlan &sealed,
                                               const WindowTarget &window,
                                               RenderExecutionError *error = nullptr);

} // namespace nkcanvas

#endif
