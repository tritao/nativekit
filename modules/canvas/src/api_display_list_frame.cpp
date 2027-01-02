// Frames built from a display list: nkcanvas_renderer_render_frame,
// nkcanvas_frame_step_display_list, nkcanvas_renderer_render.

#include "nativekit_canvas_ext.h"

#include "nativekit_time.h"

#include "core/executor.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <limits>

using namespace nkcanvas_api;

static nkcanvas_result renderer_render_frame_impl(nkcanvas_renderer renderer,
                                                  nkcanvas_display_list list, nk_surface surface,
                                                  const nkcanvas_frame_info *frame_info,
                                                  bool load_existing,
                                                  const nk_surface_frame_target *acquired_target,
                                                  nk_surface_frame_step *out_step = nullptr,
                                                  bool headless = false) {
    if (!valid_frame_info(frame_info))
        return NKCANVAS_ERROR_INVALID_ARGUMENT;
    const bool threaded = !headless && (out_step || nk::core::render_executor_physical());
    nk_surface_frame frame = NK_INVALID_HANDLE;
    uint64_t frame_acquired_at_ns = 0;
    AcquiredFrameGuard frame_guard;
    nk_surface_frame_target frame_target{};
    const nkcanvas_result acquire_result = acquire_render_surface(
        surface, frame_info, acquired_target, threaded, headless, frame, frame_target, frame_guard,
        frame_acquired_at_ns);
    if (acquire_result != NKCANVAS_OK)
        return acquire_result;
    const uint64_t build_started_at_ns = nk_time_now_ns();
    FrameScope scope;
    const DisplayListView list_view = scope.display_list(list);
    if (!scope.bind_renderer(renderer) || !list_view)
        return NKCANVAS_ERROR_INVALID_HANDLE;
    if (!threaded) {
        const nkcanvas_result renderer_result =
            scope.ensure_inline_renderer(surface, acquired_target, frame_target, headless);
        if (renderer_result != NKCANVAS_OK)
            return renderer_result;
    }
    const nkcanvas::ResourceId main_target =
        nkcanvas::make_resource_id(nkcanvas::ResourceKind::RenderTarget, 1, 1);
    const bool has_backdrop = list_view.list->has_backdrop_effects();
    const nkcanvas::ResourceId compile_target = has_backdrop ? backdrop_root_target() : main_target;
    nkcanvas::RenderPlan plan;
    if (!scope.compositor().compile(*list_view.list, compile_target, plan))
        return NKCANVAS_ERROR_INVALID_TRANSACTION;
    accumulate_render_plan_stats(scope.stats(), plan);
    // Compositor geometry is expressed in logical pixels. Resolve bounded
    // transient targets to physical dimensions only at the frame boundary,
    // where the device pixel ratio is known.
    for (auto &pass : plan.passes) {
        if (pass.target_descriptor.logical_width > 0.0f) {
            const double width =
                static_cast<double>(pass.target_descriptor.logical_width) * frame_info->pixel_scale;
            const double height = static_cast<double>(pass.target_descriptor.logical_height) *
                                  frame_info->pixel_scale;
            if (!std::isfinite(width) || !std::isfinite(height) || width > INT32_MAX ||
                height > INT32_MAX)
                return NKCANVAS_ERROR_INVALID_ARGUMENT;
            pass.target_descriptor.width = std::max(1, static_cast<int>(std::ceil(width)));
            pass.target_descriptor.height = std::max(1, static_cast<int>(std::ceil(height)));
        }
        if (!nkcanvas::scale_render_plan_parameters(pass, frame_info->pixel_scale))
            return NKCANVAS_ERROR_INVALID_ARGUMENT;
    }
    if (!finalize_frame_plan(plan, compile_target, main_target, load_existing,
                             frame_info->pixel_scale))
        return NKCANVAS_ERROR_INVALID_ARGUMENT;
    ++scope.stats().compositor.display_list_count;
    scope.stats().compositor.display_list_bytes += list_view.list->size();
    for (const auto &pass : plan.passes)
        scope.stats().compositor.render_plan_commands += pass.commands.size();
    if (load_existing && !plan.passes.empty())
        plan.passes.front().load_existing = true;

    nkcanvas::FrameResources frame_resources;
    nkcanvas::OwnedFrameResources owned_resources;
    PlanResourcePrepareOptions prepare_options{};
    prepare_options.compile_target = compile_target;
    prepare_options.prepared_generation = 0x0FFE;
    prepare_options.custom_payload_only = false;
    prepare_options.scale_to_device = true;
    prepare_options.skip_empty_paths = false;
    prepare_options.promote_row_rasters = false;
    prepare_options.always_use_row_path = false;
    PlanResourceStorage prepared;
    const nkcanvas_result prepare_result = scope.prepare_plan(
        plan, *frame_info, frame_resources, owned_resources, prepare_options, prepared);
    if (prepare_result != NKCANVAS_OK)
        return prepare_result;
    if (threaded) {
        if (!prepared.sealable)
            return NKCANVAS_ERROR_RENDERING;
        nkcanvas::RenderPlanSealError seal_error;
        auto sealed = nkcanvas::SealedRenderPlan::seal(std::move(plan), std::move(owned_resources),
                                                       &seal_error);
        if (!sealed)
            return NKCANVAS_ERROR_OUT_OF_MEMORY;
        return scope.submit({renderer, surface, frame, frame_target, std::move(sealed),
                             std::move(prepared.text_engines),
                             std::move(prepared.text_engine_owners), {}, nullptr},
                            frame_acquired_at_ns, build_started_at_ns, frame_guard, out_step);
    }
    /* Frames that composite a live surface producer keep the borrowed path. */
    const nkcanvas::FrameResources &exec_resources =
        prepared.sealable ? static_cast<const nkcanvas::FrameResources &>(owned_resources)
                          : frame_resources;
    nkcanvas::RenderExecutionError execution_error{};
    const nkcanvas_result executed = scope.execute_inline(
        plan, exec_resources, {main_target, frame_target}, prepared.text_engines, &execution_error);
    if (executed != NKCANVAS_OK && execution_error.message)
        std::fprintf(stderr, "UIKit render execution failed: pass %u command %u: %s\n",
                     execution_error.pass_index, execution_error.command_index,
                     execution_error.message);
    return executed;
}

extern "C" nkcanvas_result nkcanvas_renderer_render_frame(nkcanvas_renderer renderer,
                                                          nkcanvas_display_list list,
                                                          nk_surface surface,
                                                          const nkcanvas_frame_info *frame_info) {
    return renderer_render_frame_impl(renderer, list, surface, frame_info, false, nullptr);
}

extern "C" nkcanvas_result
nkcanvas_renderer_render_frame_headless(nkcanvas_renderer renderer, nkcanvas_display_list list,
                                        const nkcanvas_frame_info *frame_info) {
    return renderer_render_frame_impl(renderer, list, NK_INVALID_HANDLE, frame_info, false, nullptr,
                                      nullptr, true);
}

extern "C" nkcanvas_result
nkcanvas_frame_step_display_list(nkcanvas_renderer renderer, nkcanvas_display_list list,
                                 nk_surface_frame frame, const nkcanvas_frame_info *frame_info,
                                 nk_bool load_existing, nk_surface_frame_step *out_step) {
    nk_surface surface = NK_INVALID_HANDLE;
    nk_surface_frame_target target{};
    const nkcanvas_result ticket_result =
        resolve_frame_step_ticket(frame, load_existing, out_step, surface, target);
    if (ticket_result != NKCANVAS_OK)
        return ticket_result;
    return renderer_render_frame_impl(renderer, list, surface, frame_info, load_existing != 0,
                                      &target, out_step);
}

extern "C" nkcanvas_result nkcanvas_renderer_render(nkcanvas_renderer renderer,
                                                    nkcanvas_display_list list,
                                                    nk_surface surface) {
    int32_t width = 0;
    int32_t height = 0;
    if (!surface || nk_surface_make_current(surface) != NK_OK ||
        nk_surface_get_framebuffer_size(surface, &width, &height) != NK_OK)
        return NKCANVAS_ERROR_INVALID_ARGUMENT;
    const nkcanvas_frame_info frame_info{sizeof(nkcanvas_frame_info),
                                         static_cast<float>(width),
                                         static_cast<float>(height),
                                         width,
                                         height,
                                         1.0f};
    return nkcanvas_renderer_render_frame(renderer, list, surface, &frame_info);
}
