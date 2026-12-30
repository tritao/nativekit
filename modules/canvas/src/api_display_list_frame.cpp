// Frames built from a display list: nkcanvas_renderer_render_frame,
// nkcanvas_frame_step_display_list, nkcanvas_renderer_render.

#include "api_internal.h"

#include "nativekit_time.h"

#include "core/executor.hpp"
#include "core/frame_backend.hpp"
#include "render/render_plan_executor.h"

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
    if (headless) {
        frame_target.struct_size = sizeof(frame_target);
        frame_target.width = frame_info->framebuffer_width;
        frame_target.height = frame_info->framebuffer_height;
    } else {
        const nkcanvas_result acquire_result =
            acquire_render_surface(surface, frame_info, acquired_target, threaded, frame,
                                   frame_target, frame_guard, frame_acquired_at_ns);
        if (acquire_result != NKCANVAS_OK)
            return acquire_result;
    }
    const uint64_t build_started_at_ns = nk_time_now_ns();
    std::unique_lock<std::mutex> renderer_lock(renderers_mutex, std::defer_lock);
    std::unique_lock<std::mutex> lists_lock(lists_mutex, std::defer_lock);
    std::unique_lock<std::mutex> resources_lock(resources_mutex, std::defer_lock);
    std::lock(renderer_lock, lists_lock, resources_lock);
    std::unique_lock<std::mutex> cpu_lock(renderer_cpu_mutex);
    auto *renderer_slot = resolve(renderer);
    auto *list_slot = resolve(list);
    if (!renderer_slot || !list_slot)
        return NKCANVAS_ERROR_INVALID_HANDLE;
    if (!threaded) {
        if (headless) {
            if (!renderer_slot->headless || !renderer_slot->renderer)
                return NKCANVAS_ERROR_RENDERING;
        } else {
            const nkcanvas_result renderer_result =
                ensure_inline_renderer(*renderer_slot, surface, acquired_target, frame_target);
            if (renderer_result != NKCANVAS_OK)
                return renderer_result;
        }
    }
    const nkcanvas::ResourceId main_target =
        nkcanvas::make_resource_id(nkcanvas::ResourceKind::RenderTarget, 1, 1);
    const bool has_backdrop = list_slot->list->has_backdrop_effects();
    const nkcanvas::ResourceId compile_target = has_backdrop ? backdrop_root_target() : main_target;
    nkcanvas::RenderPlan plan;
    if (!renderer_slot->compositor.compile(*list_slot->list, compile_target, plan))
        return NKCANVAS_ERROR_INVALID_TRANSACTION;
    if (has_backdrop)
        append_backdrop_window_composite(plan, compile_target, main_target, load_existing);
    accumulate_render_plan_stats(renderer_slot->stats, plan);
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
    if (!nkcanvas::resolve_render_target_sampling(plan, frame_info->pixel_scale))
        return NKCANVAS_ERROR_INVALID_ARGUMENT;
    add_effect_cache_pixel_scale(plan, frame_info->pixel_scale);
    ++renderer_slot->stats.compositor.display_list_count;
    renderer_slot->stats.compositor.display_list_bytes += list_slot->list->size();
    for (const auto &pass : plan.passes)
        renderer_slot->stats.compositor.render_plan_commands += pass.commands.size();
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
    const nkcanvas_result prepare_result =
        prepare_plan_resources(*renderer_slot, plan, *frame_info, frame_resources, owned_resources,
                               prepare_options, prepared);
    if (prepare_result != NKCANVAS_OK)
        return prepare_result;
    const bool sealable = prepared.sealable;
    if (!sealable && threaded)
        return NKCANVAS_ERROR_RENDERING;
    if (!threaded) {
        const nkcanvas_result ready_result = ensure_inline_renderer_ready(*renderer_slot);
        if (ready_result != NKCANVAS_OK)
            return ready_result;
        for (auto *engine : prepared.text_engines) {
            if (!renderer_slot->renderer->uploadAtlases(*engine))
                return map_renderer_failure(renderer_slot->renderer.get());
        }
    }
    if (sealable) {
        nkcanvas::RenderPlanSealError seal_error;
        auto sealed = nkcanvas::SealedRenderPlan::seal(std::move(plan), std::move(owned_resources),
                                                       &seal_error);
        if (!sealed)
            return NKCANVAS_ERROR_OUT_OF_MEMORY;
        if (threaded) {
            auto submission = std::make_unique<RenderSubmission>(
                RenderSubmission{renderer,
                                 surface,
                                 frame,
                                 frame_target,
                                 std::move(sealed),
                                 std::move(prepared.text_engines),
                                 std::move(prepared.text_engine_owners),
                                 {}});
            submission->acquired_at_ns = frame_acquired_at_ns;
            submission->build_time_ns = elapsed_ns(build_started_at_ns, nk_time_now_ns());
            if (out_step) {
                ++renderer_slot->steps_to_run;
                submission->counted = true;
            }
            renderer_lock.unlock();
            lists_lock.unlock();
            resources_lock.unlock();
            cpu_lock.unlock();
            if (out_step)
                return register_canvas_frame_step(std::move(submission), out_step);
            if (!submit_standalone_frame(std::move(submission))) {
                return NKCANVAS_ERROR_RENDERING;
            }
            frame_guard.handed_off = true;
            return NKCANVAS_OK;
        }
        const bool sealed_executed = nkcanvas::execute_render_plan(
            *renderer_slot->renderer, *sealed, {main_target, frame_target});
        return sealed_executed ? NKCANVAS_OK : map_renderer_failure(renderer_slot->renderer.get());
    }
    /* Frames that composite a live surface producer keep the borrowed path. */
    nkcanvas::RenderExecutionError execution_error{};
    const bool executed =
        nkcanvas::execute_render_plan(*renderer_slot->renderer, plan, frame_resources,
                                      {main_target, frame_target}, &execution_error);
    if (!executed)
        std::fprintf(stderr, "UIKit render execution failed: pass %u command %u: %s\n",
                     execution_error.pass_index, execution_error.command_index,
                     execution_error.message ? execution_error.message
                                             : "unknown renderer failure");
    return executed ? NKCANVAS_OK : map_renderer_failure(renderer_slot->renderer.get());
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
