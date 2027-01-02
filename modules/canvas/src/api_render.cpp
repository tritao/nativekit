// Renderer lifecycle, sealed-plan submission on the render thread, stats and GPU frame timing.

#include "api_internal.h"

#include "nativekit_gpu.h"
#include "nativekit_time.h"

#include "core/executor.hpp"
#include "core/frame_backend.hpp"
#include "prepare/text_raster.h"
#include "render/render_cost.h"
#include "render/render_plan_executor.h"

#include <algorithm>
#include <cmath>
#include <cstdio>

using namespace nkcanvas_api;

static void apply_gpu_frame_timing(RendererSlot &slot);

namespace {

void accumulate_gpu_lifetime(nkcanvas::CanvasGpuStats &total,
                             const nkcanvas::CanvasGpuStats &current) {
    total.frames += current.frames;
    total.passes += current.passes;
    total.draw_calls += current.draw_calls;
    total.upload_bytes += current.upload_bytes;
    total.resource_creations += current.resource_creations;
    total.resource_destructions += current.resource_destructions;
    total.surface_recreations += current.surface_recreations;
    total.device_losses += current.device_losses;
    total.failed_allocations += current.failed_allocations;
}

} // namespace

namespace nkcanvas_api {

nkcanvas_result map_surface_status(nk_result status) {
    return status == NK_ERROR_SURFACE_LOST ? NKCANVAS_ERROR_RESOURCE_LIMIT
                                           : NKCANVAS_ERROR_RENDERING;
}

nkcanvas_result map_renderer_failure(const nkcanvas::CanvasRenderer *renderer) {
    return renderer && (renderer->resourceLimited() || renderer->lost())
               ? NKCANVAS_ERROR_RESOURCE_LIMIT
               : NKCANVAS_ERROR_RENDERING;
}

void retain_text_engine(const std::shared_ptr<nkcanvas::TextEngine> &engine,
                        std::vector<nkcanvas::TextEngine *> &engines,
                        std::vector<std::shared_ptr<nkcanvas::TextEngine>> &owners) {
    if (!engine || std::find(engines.begin(), engines.end(), engine.get()) != engines.end())
        return;
    engines.push_back(engine.get());
    owners.push_back(engine);
}

} // namespace nkcanvas_api

namespace {

struct RenderSubmission {
    nkcanvas_renderer renderer{};
    nk_surface surface = NK_INVALID_HANDLE;
    nk_surface_frame frame = NK_INVALID_HANDLE;
    nk_surface_frame_target frame_target{};
    std::shared_ptr<const nkcanvas::SealedRenderPlan> plan;
    std::vector<nkcanvas::TextEngine *> text_engines;
    std::vector<std::shared_ptr<nkcanvas::TextEngine>> text_engine_owners;
    std::shared_ptr<void> upload_owner;
    std::mutex *upload_mutex = nullptr;
    uint64_t acquired_at_ns = 0;
    uint64_t enqueued_at_ns = 0;
    uint64_t build_time_ns = 0;
    bool render_failed = false;
    /* Counted in its renderer's steps_to_run until it has run, or is released without running. */
    bool counted = false;
    std::vector<std::shared_ptr<const void>> atlas_pins{};
};

void attach_renderer_backend(RendererSlot &slot,
                             std::unique_ptr<nkcanvas::CanvasRenderer> renderer,
                             const nk_surface_frame_target &target) {
    slot.renderer = std::move(renderer);
    slot.backend_api = target.api;
    slot.backend_device = target.device;
    slot.backend_native_device = target.native_device;
    slot.backend_native_context = target.native_context;
    slot.backend_context_generation = target.reserved[0];
}

void discard_stale_renderer(RendererSlot &slot, const nk_surface_frame_target &target) {
    if (!slot.renderer)
        return;
    const bool was_lost = slot.renderer->lost();
    const bool api_changed = slot.backend_api != target.api;
    const bool device_changed = slot.backend_native_device && target.native_device
                                    ? slot.backend_native_device != target.native_device
                                    : slot.backend_device.id != target.device.id;
    const bool context_changed = (slot.backend_native_context && target.native_context &&
                                  slot.backend_native_context != target.native_context) ||
                                 slot.backend_context_generation != target.reserved[0];
    if (!was_lost && !api_changed && !device_changed && !context_changed)
        return;
    const nkcanvas::CanvasRendererStats old_stats = slot.renderer->stats();
    const nkcanvas::CanvasGpuStats &old = old_stats.gpu;
    accumulate_gpu_lifetime(slot.retired_gpu, old);
    slot.retired_gpu.resource_destructions += old.buffers_live + old.images_live +
                                              old.samplers_live + old.shaders_live +
                                              old.pipelines_live + old.render_targets_live;
    if (old.device_losses == 0 && (was_lost || api_changed || device_changed || context_changed))
        ++slot.retired_gpu.device_losses;
    if (old.surface_recreations == 0 && (api_changed || device_changed || context_changed))
        ++slot.retired_gpu.surface_recreations;
    slot.stats.text.glyph_uploads += old_stats.glyph_uploads;
    slot.stats.text.atlas_rebuilds += old_stats.atlas_rebuilds;
    slot.stats.text.atlas_partial_updates += old_stats.atlas_partial_updates;
    slot.stats.text.atlas_dirty_upload_bytes += old_stats.atlas_dirty_upload_bytes;
    slot.stats.text.atlas_scale_generation = std::max<uint64_t>(
        slot.stats.text.atlas_scale_generation, old_stats.atlas_scale_generation);
    slot.stats.compositor.transient_target_pool.hits += old_stats.transient_target_pool_hits;
    slot.stats.compositor.transient_target_pool.misses += old_stats.transient_target_pool_misses;
    slot.stats.compositor.effect_cache.hits += old_stats.effect_cache_hits;
    slot.stats.compositor.effect_cache.misses += old_stats.effect_cache_misses;
    slot.stats.compositor.raster_cache.hits += old_stats.raster_cache_hits;
    slot.stats.compositor.raster_cache.misses += old_stats.raster_cache_misses;
    slot.published_renderer_stats = {};
    slot.has_published_renderer_stats = false;
    slot.renderer.reset();
    slot.registered_custom_effects = 0;
}

nkcanvas_result register_custom_effects(RendererSlot &slot) {
    while (slot.registered_custom_effects < slot.custom_effects.size()) {
        const auto &stored = slot.custom_effects[slot.registered_custom_effects];
        const auto registration = stored.native();
        if (!slot.renderer->registerCustomEffect(registration)) {
            const nkcanvas_result failure = map_renderer_failure(slot.renderer.get());
            slot.renderer.reset();
            slot.registered_custom_effects = 0;
            return failure;
        }
        ++slot.registered_custom_effects;
    }
    return NKCANVAS_OK;
}

void finish_counted_step(RenderSubmission &submission) noexcept {
    if (!submission.counted)
        return;
    submission.counted = false;
    std::lock_guard lock(renderers_mutex);
    if (auto *slot = resolve(submission.renderer))
        --slot->steps_to_run;
}

void record_render_submission_stat(nkcanvas_renderer renderer,
                                   uint64_t nkcanvas_scheduler_stats::*counter) noexcept {
    std::lock_guard lock(renderers_mutex);
    if (auto *slot = resolve(renderer))
        ++(slot->stats.scheduler.*counter);
}

void record_render_submission_value(nkcanvas_renderer renderer,
                                    uint64_t nkcanvas_scheduler_stats::*counter,
                                    uint64_t value) noexcept {
    std::lock_guard lock(renderers_mutex);
    if (auto *slot = resolve(renderer))
        slot->stats.scheduler.*counter += value;
}

/* Releases a renderer's backend before returning, on every platform: a surface cannot close while
   its GPU resources remain. With a render thread the backend belongs to that thread, so the
   release runs there, after the work queued before it that still uses the backend. */
void run_after_render_work(std::unique_ptr<nkcanvas::CanvasRenderer> renderer);

void release_renderer_backend(std::unique_ptr<nkcanvas::CanvasRenderer> renderer) {
    if (!renderer)
        return;
    if (!nk::core::render_executor_physical() || nk_executor_is_current(NK_EXECUTOR_RENDER)) {
        renderer.reset();
        return;
    }
    run_after_render_work(std::move(renderer));
}

struct RendererReleaseState {
    std::unique_ptr<nkcanvas::CanvasRenderer> renderer;
};

void NK_CALL run_renderer_release(void *data) {
    static_cast<RendererReleaseState *>(data)->renderer.reset();
}

/* Waits for the render work queued so far, releasing `renderer` (when there is one) on the render
   thread after it. Uses flush_render_executor() so a full render queue never bypasses the barrier
   and destroys the backend while earlier render tasks still use it. */
void run_after_render_work(std::unique_ptr<nkcanvas::CanvasRenderer> renderer) {
    RendererReleaseState state{std::move(renderer)};
    (void)nk::core::flush_render_executor(&run_renderer_release, &state);
    /* When the render executor is stopping or stopped, flush_render_executor returns without
       invoking the callback; nothing else uses the backend then, so state's destructor releases
       any remaining renderer safely. */
}

bool render_sealed_submission(RenderSubmission &submission, bool target_bound = false) {
    nkcanvas::RenderCostFrame render_cost_frame(submission.frame);
    nkcanvas::RenderCostProbe render_cost(
        "worker", {"bind", "backend", "atlas_upload", "execute", "cleanup", "completion"});
    const uint64_t execution_started_at_ns = nk_time_now_ns();
    record_render_submission_value(submission.renderer, &nkcanvas_scheduler_stats::queue_latency_ns,
                                   elapsed_ns(submission.enqueued_at_ns, execution_started_at_ns));
    record_render_submission_stat(submission.renderer, &nkcanvas_scheduler_stats::executions);
    bool success = false;
    /* The stage a failed submission stopped at; the plan's execution reports its own failures. */
    const char *failed_stage = "binding the frame target";
    const bool context_backend = submission.frame_target.api == NK_GRAPHICS_OPENGL ||
                                 submission.frame_target.api == NK_GRAPHICS_OPENGL_ES;
    const bool bound = target_bound || !context_backend ||
                       nkgpu_bind_frame_target(&submission.frame_target) == NKGPU_OK;
    if (!bound && context_backend && nk::core::render_executor_physical())
        /* A failed bind may follow a surface-destroy callback while a prior
           frame left the context current on this thread. */
        nk_graphics_unbind_frame_target(&submission.frame_target);
    render_cost.mark(0);
    nkcanvas::CanvasRenderer *renderer_impl = nullptr;
    bool new_backend = false;
    nkgpu_frame_timing gpu_timing{};
    bool have_gpu_timing = false;
    nkcanvas::CanvasRendererStats published_stats{};
    bool have_published_stats = false;
    if (bound) {
        std::shared_lock<std::shared_mutex> renderer_execution_lock(renderer_execution_mutex,
                                                                    std::defer_lock);
        {
            std::lock_guard<std::mutex> lock(renderers_mutex);
            renderer_execution_lock.lock();
            auto *slot = resolve(submission.renderer);
            failed_stage = "resolving the renderer";
            if (slot) {
                failed_stage = "creating the backend";
                {
                    std::lock_guard<std::mutex> cpu_lock(renderer_cpu_mutex);
                    discard_stale_renderer(*slot, submission.frame_target);
                }
                if (!slot->renderer) {
                    attach_renderer_backend(
                        *slot,
                        nkcanvas::create_canvas_renderer(submission.surface,
                                                         &submission.frame_target),
                        submission.frame_target);
                }
                if (slot->renderer) {
                    new_backend = !slot->renderer->valid();
                    failed_stage = "initializing the backend";
                    success = !new_backend || slot->renderer->initialize();
                    if (success) {
                        failed_stage = "registering custom effects";
                        success = register_custom_effects(*slot) == NKCANVAS_OK;
                    }
                    if (success)
                        renderer_impl = slot->renderer.get();
                    /* The backend is created here, after the toggle was recorded, and again after
                     * device loss. */
                    if (renderer_impl)
                        apply_gpu_frame_timing(*slot);
                }
            }
        }

        render_cost.mark(1);
        if (renderer_impl && success) {
            failed_stage = "uploading glyph atlases";
            if (submission.upload_mutex) {
                std::scoped_lock upload_lock(resources_mutex, *submission.upload_mutex);
                for (auto *engine : submission.text_engines)
                    if (success)
                        success = renderer_impl->uploadAtlases(*engine);
            } else {
                std::lock_guard<std::mutex> upload_lock(resources_mutex);
                for (auto *engine : submission.text_engines)
                    if (success)
                        success = renderer_impl->uploadAtlases(*engine);
            }
            submission.atlas_pins.clear();
            render_cost.mark(2);
            if (success) {
                failed_stage = nullptr;
                nkcanvas::RenderExecutionError execution_error{};
                success = nkcanvas::execute_render_plan(
                    *renderer_impl, *submission.plan,
                    {nkcanvas::make_resource_id(nkcanvas::ResourceKind::RenderTarget, 1, 1),
                     submission.frame_target},
                    &execution_error);
                if (!success)
                    std::fprintf(stderr,
                                 "nativekit ui: render submission failed at pass=%u command=%u: %s "
                                 "(renderer=%s, gpu=%s)\n",
                                 execution_error.pass_index, execution_error.command_index,
                                 execution_error.message ? execution_error.message : "unknown",
                                 renderer_impl->lastError(), nkgpu_last_error());
            }
        }
        render_cost.mark(3);
        if (renderer_impl) {
            published_stats = renderer_impl->stats();
            have_published_stats = true;
        }
        if (renderer_impl && success && renderer_impl->gpuRenderer().id) {
            gpu_timing.struct_size = sizeof(gpu_timing);
            have_gpu_timing =
                nkgpu_get_frame_timing(renderer_impl->gpuRenderer(), &gpu_timing) == NKGPU_OK;
        }
        if (renderer_execution_lock.owns_lock())
            renderer_execution_lock.unlock();
    }
    if (have_gpu_timing || have_published_stats) {
        std::lock_guard lock(renderers_mutex);
        if (auto *slot = resolve(submission.renderer)) {
            if (have_gpu_timing) {
                slot->gpu_last_frame_ns = gpu_timing.last_frame_nanoseconds;
                slot->gpu_timed_frames = gpu_timing.timed_frames;
            }
            if (have_published_stats) {
                slot->published_renderer_stats = published_stats;
                slot->has_published_renderer_stats = true;
            }
        }
    }

    /* GL/EGL retains a thread-local context through submit so sealed-plan
       resource destructors can release external images on RENDER. */
    if (bound && nk::core::render_executor_physical() && context_backend) {
        submission.plan.reset();
        if (!target_bound)
            nk_graphics_unbind_frame_target(&submission.frame_target);
    }

    render_cost.mark(4);
    render_cost.success = success;
    const uint64_t execution_finished_at_ns = nk_time_now_ns();
    record_render_submission_value(submission.renderer, &nkcanvas_scheduler_stats::execution_ns,
                                   elapsed_ns(execution_started_at_ns, execution_finished_at_ns));
    if (!success) {
        if (failed_stage)
            std::fprintf(stderr,
                         "nativekit ui: render submission failed %s (renderer=%s, gpu=%s)\n",
                         failed_stage, renderer_impl ? renderer_impl->lastError() : "none",
                         nkgpu_last_error());
        record_render_submission_stat(submission.renderer, &nkcanvas_scheduler_stats::failures);
    }
    return success;
}

void clear_path_cache(RendererSlot &renderer) {
    renderer.paths.clear();
    renderer.path_recency.clear();
    renderer.stats.paths.cache.entries = 0;
    renderer.stats.paths.cache.bytes = 0;
}

} // namespace

namespace nkcanvas_api {

static nkcanvas_result register_canvas_frame_step(std::unique_ptr<RenderSubmission> submission,
                                           nk_surface_frame_step *out_step) {
    submission->frame = submission->frame_target.frame;
    submission->enqueued_at_ns = nk_time_now_ns();
    auto release = [](RenderSubmission *data) noexcept {
        finish_counted_step(*data);
        delete data;
    };
    std::shared_ptr<RenderSubmission> retained(submission.release(), release);
    const auto execute = [](void *data, const nk::core::FrameTicket &ticket) -> nk_result {
        auto &ui = *static_cast<RenderSubmission *>(data);
        if (ui.frame != ticket.frame)
            return NK_ERROR_INVALID_ARGUMENT;
        const bool rendered = render_sealed_submission(ui, true);
        finish_counted_step(ui);
        return rendered ? NK_OK : NK_ERROR_UNKNOWN;
    };
    return nk::core::register_frame_step({std::move(retained), execute}, out_step) == NK_OK
               ? NKCANVAS_OK
               : NKCANVAS_ERROR_RENDERING;
}

static bool submit_standalone_frame(std::unique_ptr<RenderSubmission> submission) {
    const auto renderer = submission->renderer;
    const auto frame = submission->frame;
    submission->enqueued_at_ns = nk_time_now_ns();
    record_render_submission_stat(renderer, &nkcanvas_scheduler_stats::submissions);
    record_render_submission_value(renderer, &nkcanvas_scheduler_stats::build_ns,
                                   submission->build_time_ns);
    auto execute = [](void *data, const nk::core::FrameTicket &) -> nk_result {
        auto &submission = *static_cast<RenderSubmission *>(data);
        submission.render_failed = !render_sealed_submission(submission, true);
        return submission.render_failed ? NK_ERROR_UNKNOWN : NK_OK;
    };
    auto complete = [](void *data, nk_result result) noexcept {
        const auto &submission = *static_cast<const RenderSubmission *>(data);
        if (result != NK_OK) {
            record_render_submission_stat(submission.renderer,
                                          &nkcanvas_scheduler_stats::cancellations);
            if (result != NK_ERROR_CANCELLED && !submission.render_failed) {
                std::fprintf(stderr, "nativekit ui: presenting a rendered frame failed: %d\n",
                             static_cast<int>(result));
                record_render_submission_stat(submission.renderer,
                                              &nkcanvas_scheduler_stats::failures);
            }
        }
        record_render_submission_value(submission.renderer,
                                       &nkcanvas_scheduler_stats::acquire_to_present_ns,
                                       elapsed_ns(submission.acquired_at_ns, nk_time_now_ns()));
    };
    nk_surface_frame_step step = NK_INVALID_HANDLE;
    auto status = nk::core::register_frame_step(
        {std::shared_ptr<RenderSubmission>(std::move(submission)), execute, complete}, &step);
    if (status == NK_OK) {
        status = nk_surface_frame_submit(frame, &step, 1);
        if (status != NK_OK)
            (void)nk_surface_frame_step_destroy(step);
    }
    if (status != NK_OK)
        record_render_submission_stat(renderer, &nkcanvas_scheduler_stats::failures);
    return status == NK_OK;
}

FrameScope::FrameScope()
    : renderer_lock_(renderers_mutex, std::defer_lock), lists_lock_(lists_mutex, std::defer_lock),
      resources_lock_(resources_mutex, std::defer_lock) {
    std::lock(renderer_lock_, lists_lock_, resources_lock_);
    cpu_lock_ = std::unique_lock<std::mutex>(renderer_cpu_mutex);
}

FrameScope::FrameScope(std::mutex &client_mutex)
    : renderer_lock_(renderers_mutex, std::defer_lock), lists_lock_(lists_mutex, std::defer_lock),
      resources_lock_(resources_mutex, std::defer_lock),
      client_lock_(client_mutex, std::defer_lock) {
    std::lock(renderer_lock_, lists_lock_, resources_lock_, client_lock_);
    cpu_lock_ = std::unique_lock<std::mutex>(renderer_cpu_mutex);
}

bool FrameScope::bind_renderer(nkcanvas_renderer renderer) {
    renderer_ = resolve(renderer);
    return renderer_ != nullptr;
}

nkcanvas_result FrameScope::ensure_inline_renderer(nk_surface surface,
                                                   const nk_surface_frame_target *acquired_target,
                                                   const nk_surface_frame_target &frame_target,
                                                   bool headless) {
    if (headless)
        return renderer_->headless && renderer_->renderer ? NKCANVAS_OK : NKCANVAS_ERROR_RENDERING;
    discard_stale_renderer(*renderer_, frame_target);
    if (!renderer_->renderer) {
        auto ui_renderer = nkcanvas::create_canvas_renderer(surface, acquired_target);
        if (!ui_renderer)
            return NKCANVAS_ERROR_RENDERING;
        attach_renderer_backend(*renderer_, std::move(ui_renderer), frame_target);
    }
    return NKCANVAS_OK;
}

nkcanvas_result FrameScope::ensure_inline_renderer_ready() {
    const bool new_backend = !renderer_->renderer->valid();
    if (new_backend && !renderer_->renderer->initialize())
        return map_renderer_failure(renderer_->renderer.get());
    if (new_backend) {
        const nkcanvas_result effects_result = register_custom_effects(*renderer_);
        if (effects_result != NKCANVAS_OK)
            return effects_result;
    }
    return NKCANVAS_OK;
}

nkcanvas::CanvasRenderer *FrameScope::backend() const { return renderer_->renderer.get(); }

nkcanvas::Compositor &FrameScope::compositor() const { return renderer_->compositor; }

nkcanvas_renderer_stats &FrameScope::stats() const { return renderer_->stats; }

DisplayListView FrameScope::display_list(nkcanvas_display_list handle) const {
    const DisplayListSlot *slot = resolve(handle);
    if (!slot)
        return {};
    return {slot->list.get(), slot->revision, slot->content_hash};
}

void FrameScope::settle_plan_text_atlases(const nkcanvas::RenderPlan &plan,
                                          const std::array<float, 6> &outer_transform,
                                          const nkcanvas_frame_info &frame_info) const {
    const auto compose = [](const std::array<float, 6> &outer,
                            const std::array<float, 6> &inner) -> std::array<float, 6> {
        return {outer[0] * inner[0] + outer[2] * inner[1],
                outer[1] * inner[0] + outer[3] * inner[1],
                outer[0] * inner[2] + outer[2] * inner[3],
                outer[1] * inner[2] + outer[3] * inner[3],
                outer[0] * inner[4] + outer[2] * inner[5] + outer[4],
                outer[1] * inner[4] + outer[3] * inner[5] + outer[5]};
    };
    for (const auto &pass : plan.passes) {
        nkcanvas::visit_commands(
            pass, [&](const nkcanvas::RenderCommand &command, const std::array<float, 2> &) {
                if (command.kind != nkcanvas::RenderCommandKind::GlyphBatch)
                    return true;
                auto *layout = resolve_retained(nkcanvas_resource{command.resource.value},
                                                nkcanvas::ResourceKind::TextLayout);
                if (!layout || !layout->shared_text)
                    return true;
                const auto transform = compose(outer_transform, command.transform);
                const auto scale = nkcanvas::text_raster_scale_for_transform(transform.data());
                if (!scale.key)
                    return true;
                const auto visible = visible_text_line_range(*layout, command, transform,
                                                             frame_info, pass.target_descriptor);
                const auto id = layout->text()->active_layout_id();
                for (uint32_t row = visible.first; row < visible.second; ++row)
                    layout->text()->prepare_glyph_atlas(id, static_cast<int32_t>(row), scale.value,
                                                        nkcanvas::GlyphMode::Alpha);
                return true;
            });
    }
}

nkcanvas_result FrameScope::prepare_plan(nkcanvas::RenderPlan &plan,
                                         const nkcanvas_frame_info &frame_info,
                                         nkcanvas::FrameResources &frame_resources,
                                         nkcanvas::OwnedFrameResources &owned_resources,
                                         const PlanResourcePrepareOptions &options,
                                         PlanResourceStorage &storage) {
    return prepare_plan_resources(*renderer_, plan, frame_info, frame_resources, owned_resources,
                                  options, storage);
}

nkcanvas_result FrameScope::execute_inline(const nkcanvas::RenderPlan &plan,
                                           const nkcanvas::FrameResources &resources,
                                           const nkcanvas::WindowTarget &window,
                                           const std::vector<nkcanvas::TextEngine *> &text_engines,
                                           nkcanvas::RenderExecutionError *error) {
    const nkcanvas_result ready_result = ensure_inline_renderer_ready();
    if (ready_result != NKCANVAS_OK)
        return ready_result;
    for (auto *engine : text_engines) {
        if (!renderer_->renderer->uploadAtlases(*engine))
            return map_renderer_failure(renderer_->renderer.get());
    }
    const bool executed =
        nkcanvas::execute_render_plan(*renderer_->renderer, plan, resources, window, error);
    return executed ? NKCANVAS_OK : map_renderer_failure(renderer_->renderer.get());
}

nkcanvas_result FrameScope::submit(FrameSubmission &&frame, uint64_t acquired_at_ns,
                                   uint64_t build_started_at_ns, AcquiredFrameGuard &frame_guard,
                                   nk_surface_frame_step *out_step) {
    auto submission = std::unique_ptr<RenderSubmission>(new RenderSubmission{
        frame.renderer, frame.surface, frame.frame, frame.frame_target, std::move(frame.plan),
        std::move(frame.text_engines), std::move(frame.text_engine_owners),
        std::move(frame.upload_owner), frame.upload_mutex});
    submission->acquired_at_ns = acquired_at_ns;
    submission->build_time_ns = elapsed_ns(build_started_at_ns, nk_time_now_ns());
    if (out_step) {
        ++renderer_->steps_to_run;
        submission->counted = true;
    }
    for (auto *engine : submission->text_engines)
        submission->atlas_pins.push_back(engine->pin_atlas());
    cpu_lock_.unlock();
    if (client_lock_.owns_lock())
        client_lock_.unlock();
    resources_lock_.unlock();
    lists_lock_.unlock();
    renderer_lock_.unlock();
    if (out_step)
        return register_canvas_frame_step(std::move(submission), out_step);
    if (!submit_standalone_frame(std::move(submission)))
        return NKCANVAS_ERROR_RENDERING;
    frame_guard.handed_off = true;
    return NKCANVAS_OK;
}

} // namespace nkcanvas_api

extern "C" nkcanvas_result nkcanvas_renderer_create(nkcanvas_renderer *out_renderer) {
    if (!out_renderer)
        return NKCANVAS_ERROR_INVALID_ARGUMENT;
    out_renderer->id = 0;
    std::lock_guard<std::mutex> lock(renderers_mutex);
    {
        for (uint32_t index = 0; index < renderers.size(); ++index) {
            auto &slot = renderers[index];
            if (!slot.active) {
                slot.renderer.reset();
                slot.backend_api = 0;
                slot.backend_device = {};
                slot.backend_native_device = 0;
                slot.backend_native_context = 0;
                slot.backend_context_generation = 0;
                slot.headless = false;
                slot.custom_effects.clear();
                slot.registered_custom_effects = 0;
                slot.active = true;
                slot.retired_gpu = {};
                slot.stats = {};
                out_renderer->id = make_handle(slot.generation, static_cast<uint16_t>(index + 1));
                return NKCANVAS_OK;
            }
        }
        if (renderers.size() >= UINT16_MAX)
            return NKCANVAS_ERROR_OUT_OF_MEMORY;
        renderers.emplace_back();
        auto &slot = renderers.back();
        slot.active = true;
        slot.custom_effects.clear();
        slot.registered_custom_effects = 0;
        slot.retired_gpu = {};
        slot.stats = {};
        out_renderer->id = make_handle(1, static_cast<uint16_t>(renderers.size()));
        return NKCANVAS_OK;
    }
}

extern "C" nkcanvas_result nkcanvas_renderer_prepare(nkcanvas_renderer renderer,
                                                     nk_surface surface) {
    if (!surface)
        return NKCANVAS_ERROR_INVALID_ARGUMENT;
    if (nk::core::render_executor_physical())
        return NKCANVAS_OK;
    nk_surface_frame_target target{};
    target.struct_size = sizeof(target);
    const nk_result current_status = nk_surface_make_current(surface);
    if (current_status != NK_OK)
        return map_surface_status(current_status);
    const nk_result target_status = nk_surface_get_frame_target(surface, &target);
    if (target_status != NK_OK)
        return map_surface_status(target_status);
    std::lock_guard<std::mutex> lock(renderers_mutex);
    std::unique_lock<std::mutex> cpu_lock(renderer_cpu_mutex);
    auto *slot = resolve(renderer);
    if (!slot)
        return NKCANVAS_ERROR_INVALID_HANDLE;
    discard_stale_renderer(*slot, target);
    if (!slot->renderer) {
        auto renderer_impl = nkcanvas::create_canvas_renderer(surface);
        if (!renderer_impl)
            return NKCANVAS_ERROR_RENDERING;
        attach_renderer_backend(*slot, std::move(renderer_impl), target);
    }
    if (!slot->renderer->valid() && !slot->renderer->initialize())
        return map_renderer_failure(slot->renderer.get());
    return register_custom_effects(*slot);
}

extern "C" nkcanvas_result nkcanvas_renderer_prepare_headless(nkcanvas_renderer renderer) {
    std::lock_guard<std::mutex> lock(renderers_mutex);
    std::unique_lock<std::mutex> cpu_lock(renderer_cpu_mutex);
    auto *slot = resolve(renderer);
    if (!slot)
        return NKCANVAS_ERROR_INVALID_HANDLE;
    if (slot->renderer && !slot->headless)
        return NKCANVAS_ERROR_INVALID_ARGUMENT;
    if (!slot->renderer) {
        slot->renderer = nkcanvas::create_headless_canvas_renderer();
        if (!slot->renderer)
            return NKCANVAS_ERROR_RENDERING;
        slot->headless = true;
    }
    if (!slot->renderer->valid() && !slot->renderer->initialize())
        return map_renderer_failure(slot->renderer.get());
    return register_custom_effects(*slot);
}

extern "C" nkcanvas_result nkcanvas_renderer_read_headless_rgba(nkcanvas_renderer renderer,
                                                                uint8_t *out_rgba,
                                                                uint32_t out_rgba_bytes,
                                                                uint32_t *out_written) {
    if (!out_rgba || out_rgba_bytes == 0 || !out_written)
        return NKCANVAS_ERROR_INVALID_ARGUMENT;
    *out_written = 0;
    std::lock_guard<std::mutex> lock(renderers_mutex);
    std::unique_lock<std::mutex> cpu_lock(renderer_cpu_mutex);
    auto *slot = resolve(renderer);
    if (!slot)
        return NKCANVAS_ERROR_INVALID_HANDLE;
    if (!slot->headless || !slot->renderer || !slot->renderer->valid())
        return NKCANVAS_ERROR_RENDERING;
    if (!slot->renderer->readHeadlessRgba(out_rgba, out_rgba_bytes)) {
        const char *msg = slot->renderer->lastError();
        std::fprintf(stderr, "UIKit headless readback failed: %s\n",
                     (msg && msg[0]) ? msg : "unknown renderer failure");
        return map_renderer_failure(slot->renderer.get());
    }
    *out_written = out_rgba_bytes;
    return NKCANVAS_OK;
}

extern "C" nkcanvas_result nkcanvas_renderer_get_gpu_renderer(nkcanvas_renderer renderer,
                                                              uint32_t *out_gpu_renderer_id) {
    if (!out_gpu_renderer_id)
        return NKCANVAS_ERROR_INVALID_ARGUMENT;
    *out_gpu_renderer_id = 0;
    std::lock_guard<std::mutex> lock(renderers_mutex);
    auto *slot = resolve(renderer);
    if (!slot)
        return NKCANVAS_ERROR_INVALID_HANDLE;
    /* A dedicated render thread creates the backend with the first frame it renders, and again
       after device loss: until then there is no renderer to borrow. */
    if (nk::core::render_executor_physical() && (!slot->renderer || !slot->renderer->valid()))
        return NKCANVAS_OK;
    if (!slot->renderer || !slot->renderer->valid())
        return NKCANVAS_ERROR_RENDERING;
    *out_gpu_renderer_id = slot->renderer->gpuRenderer().id;
    return *out_gpu_renderer_id ? NKCANVAS_OK : NKCANVAS_ERROR_RENDERING;
}

extern "C" nkcanvas_result nkcanvas_renderer_destroy(nkcanvas_renderer renderer) {
    // A frame submitted before the destroy may not have run its steps yet. With a render thread it
    // runs there, in order: wait for the work queued so far, outside the lock its execution takes.
    if (nk::core::render_executor_physical() && !nk_executor_is_current(NK_EXECUTOR_RENDER)) {
        bool pending = false;
        {
            std::lock_guard<std::mutex> lock(renderers_mutex);
            auto *slot = resolve(renderer);
            if (!slot)
                return NKCANVAS_ERROR_INVALID_HANDLE;
            pending = slot->steps_to_run != 0;
        }
        if (pending)
            run_after_render_work(nullptr);
    }
    std::unique_ptr<nkcanvas::CanvasRenderer> backend;
    {
        std::lock_guard<std::mutex> lock(renderers_mutex);
        auto *slot = resolve(renderer);
        if (!slot)
            return NKCANVAS_ERROR_INVALID_HANDLE;
        // Steps of frames not yet submitted could still run.
        if (slot->steps_to_run)
            return NKCANVAS_ERROR_RESOURCE_LIMIT;
        std::unique_lock<std::shared_mutex> execution_lock;
        if (nk::core::render_executor_physical())
            execution_lock = std::unique_lock<std::shared_mutex>(renderer_execution_mutex);
        backend = std::move(slot->renderer);
        slot->backend_api = 0;
        slot->backend_device = {};
        slot->backend_native_device = 0;
        slot->backend_native_context = 0;
        slot->backend_context_generation = 0;
        slot->headless = false;
        slot->active = false;
        slot->custom_effects.clear();
        slot->registered_custom_effects = 0;
        clear_path_cache(*slot);
        slot->retired_gpu = {};
        slot->stats = {};
        slot->generation = static_cast<uint16_t>(slot->generation + 1);
        if (!slot->generation)
            slot->generation = 1;
    }
    /* Released without the locks: the render work queued before the release takes them. */
    release_renderer_backend(std::move(backend));
    return NKCANVAS_OK;
}

extern "C" nkcanvas_result
nkcanvas_renderer_register_custom_effect(nkcanvas_renderer renderer,
                                         const nkcanvas_custom_effect_registration *registration) {
    if (!registration || registration->struct_size < sizeof(*registration) ||
        !registration->registration_id || !registration->name || !registration->name[0] ||
        registration->parameter_components > NKCANVAS_CUSTOM_EFFECT_PARAMETER_COMPONENTS ||
        registration->pass_count != 1 || registration->sampling_inputs != 1 ||
        (!registration->glsl410_fragment && !registration->glsl300es_fragment &&
         !registration->hlsl5_fragment && !registration->metal_macos_fragment))
        return NKCANVAS_ERROR_INVALID_ARGUMENT;
    for (const float value : registration->ink_overflow)
        if (!std::isfinite(value) || value < 0.0f)
            return NKCANVAS_ERROR_INVALID_ARGUMENT;
    std::lock_guard<std::mutex> lock(renderers_mutex);
    auto *slot = resolve(renderer);
    if (!slot)
        return NKCANVAS_ERROR_INVALID_HANDLE;
    for (const auto &existing : slot->custom_effects)
        if (existing.registration_id == registration->registration_id)
            return NKCANVAS_ERROR_INVALID_ARGUMENT;
    {
        CustomEffectRegistrationStorage stored{};
        stored.registration_id = registration->registration_id;
        stored.name = registration->name;
        if (registration->glsl410_fragment)
            stored.glsl410_fragment = registration->glsl410_fragment;
        if (registration->glsl300es_fragment)
            stored.glsl300es_fragment = registration->glsl300es_fragment;
        if (registration->hlsl5_fragment)
            stored.hlsl5_fragment = registration->hlsl5_fragment;
        if (registration->metal_macos_fragment)
            stored.metal_macos_fragment = registration->metal_macos_fragment;
        stored.parameter_components = registration->parameter_components;
        stored.pass_count = registration->pass_count;
        stored.sampling_inputs = registration->sampling_inputs;
        std::copy(std::begin(registration->ink_overflow), std::end(registration->ink_overflow),
                  stored.ink_overflow.begin());
        slot->custom_effects.push_back(std::move(stored));
        if (!nk::core::render_executor_physical() && slot->renderer &&
            !slot->renderer->registerCustomEffect(slot->custom_effects.back().native())) {
            slot->custom_effects.pop_back();
            return map_renderer_failure(slot->renderer.get());
        }
        if (!nk::core::render_executor_physical() && slot->renderer)
            ++slot->registered_custom_effects;
    }
    return NKCANVAS_OK;
}

extern "C" nkcanvas_result nkcanvas_renderer_get_stats(nkcanvas_renderer renderer,
                                                       nkcanvas_renderer_stats *out_stats) {
    if (!out_stats)
        return NKCANVAS_ERROR_INVALID_ARGUMENT;
    std::lock_guard<std::mutex> lock(renderers_mutex);
    auto *slot = resolve(renderer);
    if (!slot)
        return NKCANVAS_ERROR_INVALID_HANDLE;
    *out_stats = slot->stats;
    out_stats->struct_size = sizeof(*out_stats);
    out_stats->paths.cache.entries = slot->paths.size();
    const nkcanvas::CanvasGpuStats &retired = slot->retired_gpu;
    out_stats->gpu.frames = retired.frames;
    out_stats->gpu.passes = retired.passes;
    out_stats->gpu.draw_calls = retired.draw_calls;
    out_stats->gpu.upload_bytes = retired.upload_bytes;
    out_stats->gpu.resource_creations = retired.resource_creations;
    out_stats->gpu.resource_destructions = retired.resource_destructions;
    out_stats->gpu.surface_recreations = retired.surface_recreations;
    out_stats->gpu.device_losses = retired.device_losses;
    out_stats->gpu.failed_allocations = retired.failed_allocations;
    const bool threaded = nk::core::render_executor_physical();
    nkcanvas::CanvasRendererStats ui_stats{};
    bool have_ui_stats = false;
    if (threaded) {
        if (slot->has_published_renderer_stats) {
            ui_stats = slot->published_renderer_stats;
            have_ui_stats = true;
        }
    } else if (slot->renderer) {
        ui_stats = slot->renderer->stats();
        have_ui_stats = true;
    }
    if (have_ui_stats) {
        const nkcanvas::CanvasGpuStats &gpu = ui_stats.gpu;
        out_stats->gpu.frames += gpu.frames;
        out_stats->gpu.passes += gpu.passes;
        out_stats->gpu.draw_calls += gpu.draw_calls;
        out_stats->gpu.buffers_live = gpu.buffers_live;
        out_stats->gpu.images_live = gpu.images_live;
        out_stats->gpu.samplers_live = gpu.samplers_live;
        out_stats->gpu.shaders_live = gpu.shaders_live;
        out_stats->gpu.pipelines_live = gpu.pipelines_live;
        out_stats->gpu.render_targets_live = gpu.render_targets_live;
        out_stats->gpu.buffer_bytes = gpu.buffer_bytes;
        out_stats->gpu.image_bytes = gpu.image_bytes;
        out_stats->gpu.render_target_bytes = gpu.render_target_bytes;
        out_stats->gpu.upload_bytes += gpu.upload_bytes;
        out_stats->gpu.resource_creations += gpu.resource_creations;
        out_stats->gpu.resource_destructions += gpu.resource_destructions;
        out_stats->gpu.surface_recreations += gpu.surface_recreations;
        out_stats->gpu.device_losses += gpu.device_losses;
        out_stats->gpu.failed_allocations += gpu.failed_allocations;
        out_stats->gpu.surface_targets_live = ui_stats.surface_targets_live;
        out_stats->gpu.cache_resources = ui_stats.cache_resources;
        out_stats->text.atlas_pages = ui_stats.atlas_pages;
        out_stats->text.atlas_bytes = ui_stats.atlas_bytes;
        out_stats->text.glyph_uploads = slot->stats.text.glyph_uploads + ui_stats.glyph_uploads;
        out_stats->text.glyphs_rasterized = ui_stats.glyphs_rasterized;
        out_stats->text.atlas_rebuilds = slot->stats.text.atlas_rebuilds + ui_stats.atlas_rebuilds;
        out_stats->text.atlas_partial_updates =
            slot->stats.text.atlas_partial_updates + ui_stats.atlas_partial_updates;
        out_stats->text.atlas_dirty_upload_bytes =
            slot->stats.text.atlas_dirty_upload_bytes + ui_stats.atlas_dirty_upload_bytes;
        out_stats->text.atlas_scale_generation = std::max<uint64_t>(
            slot->stats.text.atlas_scale_generation, ui_stats.atlas_scale_generation);
        out_stats->text.layout_cache_hits = ui_stats.text_layout_cache_hits;
        out_stats->text.layout_cache_misses = ui_stats.text_layout_cache_misses;
        out_stats->compositor.transient_target_pool.hits =
            slot->stats.compositor.transient_target_pool.hits + ui_stats.transient_target_pool_hits;
        out_stats->compositor.transient_target_pool.misses =
            slot->stats.compositor.transient_target_pool.misses +
            ui_stats.transient_target_pool_misses;
        out_stats->compositor.transient_target_pool.entries = ui_stats.transient_target_pool_count;
        out_stats->compositor.transient_target_pool.bytes = ui_stats.transient_target_pool_bytes;
        out_stats->compositor.effect_cache.hits =
            slot->stats.compositor.effect_cache.hits + ui_stats.effect_cache_hits;
        out_stats->compositor.effect_cache.misses =
            slot->stats.compositor.effect_cache.misses + ui_stats.effect_cache_misses;
        out_stats->compositor.effect_cache.entries = ui_stats.effect_cache_entries;
        out_stats->compositor.effect_cache.bytes = ui_stats.effect_cache_bytes;
        out_stats->compositor.raster_cache.hits =
            slot->stats.compositor.raster_cache.hits + ui_stats.raster_cache_hits;
        out_stats->compositor.raster_cache.misses =
            slot->stats.compositor.raster_cache.misses + ui_stats.raster_cache_misses;
        out_stats->compositor.raster_cache.entries = ui_stats.raster_cache_entries;
        out_stats->compositor.raster_cache.bytes = ui_stats.raster_cache_bytes;
    }
    return NKCANVAS_OK;
}

/* Hands the slot's frame-timing choice to its current backend renderer, which a surface or device
   loss may have replaced since it was set. Callers hold the renderer locks. */
static void apply_gpu_frame_timing(RendererSlot &slot) {
    if (!slot.renderer)
        return;
    const nkgpu_renderer gpu = slot.renderer->gpuRenderer();
    if (gpu.id)
        nkgpu_set_frame_timing(gpu, slot.gpu_frame_timing ? 1u : 0u);
}

extern "C" nkcanvas_result nkcanvas_renderer_set_gpu_frame_timing(nkcanvas_renderer renderer,
                                                                  uint8_t enabled) {
    if (enabled > 1)
        return NKCANVAS_ERROR_INVALID_ARGUMENT;
    std::lock_guard<std::mutex> lock(renderers_mutex);
    auto *slot = resolve(renderer);
    if (!slot)
        return NKCANVAS_ERROR_INVALID_HANDLE;
    slot->gpu_frame_timing = enabled != 0;
    /* With a render thread the backend belongs to it, which applies the recorded state before its
       next frame; waiting for the frame in flight here would stall the caller. */
    if (!nk::core::render_executor_physical())
        apply_gpu_frame_timing(*slot);
    return NKCANVAS_OK;
}

extern "C" nkcanvas_result nkcanvas_renderer_get_gpu_frame_time(nkcanvas_renderer renderer,
                                                                uint64_t *out_nanoseconds,
                                                                uint64_t *out_timed_frames) {
    if (!out_nanoseconds || !out_timed_frames)
        return NKCANVAS_ERROR_INVALID_ARGUMENT;
    std::lock_guard<std::mutex> lock(renderers_mutex);
    auto *slot = resolve(renderer);
    if (!slot)
        return NKCANVAS_ERROR_INVALID_HANDLE;
    *out_nanoseconds = 0;
    *out_timed_frames = 0;
    if (nk::core::render_executor_physical()) {
        /* The render thread owns the backend and holds the execution lock while it draws; waiting
           for that lock would make every poll wait for the frame in flight. It publishes the newest
           result after each frame instead. */
        *out_nanoseconds = slot->gpu_last_frame_ns;
        *out_timed_frames = slot->gpu_timed_frames;
        return NKCANVAS_OK;
    }
    apply_gpu_frame_timing(*slot);
    if (!slot->renderer || !slot->renderer->gpuRenderer().id)
        return NKCANVAS_OK;
    nkgpu_frame_timing timing{};
    timing.struct_size = sizeof(timing);
    if (nkgpu_get_frame_timing(slot->renderer->gpuRenderer(), &timing) == NKGPU_OK) {
        *out_nanoseconds = timing.last_frame_nanoseconds;
        *out_timed_frames = timing.timed_frames;
    }
    return NKCANVAS_OK;
}
