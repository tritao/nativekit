// The surface a module that renders through Canvas with its own retained state (UIKit's layout sessions) builds on:
// acquiring and submitting frames, preparing a plan's resources, and holding display lists. The handle tables, their
// slot types and their mutexes stay private to Canvas; what needs them locked is a method of a scope object here.
//
// A source-level extension, not part of the C ABI and not installed: it names Canvas's C++ module types, so its
// includers also have Canvas's `src` directory on their include path, and link a build made with
// NKCANVAS_EXPORT_INTERNALS.
#pragma once

#include "canvas_internal_api.h"
#include "nativekit_canvas.h"

#include "compositor/compositor.h"
#include "display_list/display_list.h"
#include "prepare/text_engine.h"
#include "render/canvas_renderer.h"
#include "render/frame_resources.h"
#include "render/render_plan_executor.h"
#include "render/sealed_render_plan.h"

#include <array>
#include <cstdint>
#include <memory>
#include <mutex>
#include <vector>

namespace nkcanvas_api {

struct RendererSlot;

// A handle of a generation-counted slot table; the slot number starts at one.
inline uint32_t make_handle(uint16_t generation, uint16_t slot) {
    return (static_cast<uint32_t>(generation) << 16) | slot;
}

// ---- Frames ----

// Cancels the acquired surface frame unless a submission took it over.
struct AcquiredFrameGuard {
    nk_surface_frame frame = NK_INVALID_HANDLE;
    bool handed_off = false;
    ~AcquiredFrameGuard() {
        if (frame != NK_INVALID_HANDLE && !handed_off)
            nk_surface_cancel_frame(frame);
    }
};

NKCANVAS_INTERNAL_API bool valid_frame_info(const nkcanvas_frame_info *frame_info);
// A headless frame has no surface: its target is only the framebuffer size.
NKCANVAS_INTERNAL_API nkcanvas_result
acquire_render_surface(nk_surface surface, const nkcanvas_frame_info *frame_info,
                       const nk_surface_frame_target *acquired_target, bool threaded, bool headless,
                       nk_surface_frame &out_frame, nk_surface_frame_target &out_target,
                       AcquiredFrameGuard &frame_guard, uint64_t &out_acquired_at_ns);
NKCANVAS_INTERNAL_API nkcanvas_result resolve_frame_step_ticket(
    nk_surface_frame frame, nk_bool load_existing, nk_surface_frame_step *out_step,
    nk_surface &out_surface, nk_surface_frame_target &out_target);

NKCANVAS_INTERNAL_API nkcanvas::ResourceId backdrop_root_target();
// The steps a compiled frame plan takes at the frame boundary: composites the backdrop root onto the
// window when `compile_target` is not it, then scales targets and effect cache keys to the device.
// False when the plan's target sizes cannot be resolved at this scale.
NKCANVAS_INTERNAL_API bool finalize_frame_plan(nkcanvas::RenderPlan &plan,
                                               nkcanvas::ResourceId compile_target,
                                               nkcanvas::ResourceId window_target,
                                               bool load_existing, float pixel_scale);
NKCANVAS_INTERNAL_API void accumulate_render_plan_stats(nkcanvas_renderer_stats &stats,
                                                        const nkcanvas::RenderPlan &plan);
NKCANVAS_INTERNAL_API nkcanvas_result
map_renderer_failure(const nkcanvas::CanvasRenderer *renderer);

// What a built frame read of a mutable resource: a frame is stale once the state differs.
using ResourceDependencyState = std::array<uint64_t, 6>;
// False unless the handle names a retained text layout or render target. Only valid inside a
// FrameScope, including from PlanResourcePrepareOptions::on_dependency.
NKCANVAS_INTERNAL_API bool resource_dependency_state(nkcanvas_resource handle,
                                                     ResourceDependencyState &out);

struct PlanResourcePrepareOptions {
    nkcanvas::ResourceId compile_target{};
    uint16_t prepared_generation = 0x0FFE;
    bool custom_payload_only = false;
    bool scale_to_device = true;
    bool skip_empty_paths = false;
    bool promote_row_rasters = false;
    bool always_use_row_path = false;
    // Told each mutable resource the plan reads; resource_dependency_state answers for it.
    void (*on_dependency)(nkcanvas_resource handle, void *user) = nullptr;
    void *on_dependency_user = nullptr;
};

struct PlanResourceStorage {
    std::vector<std::shared_ptr<nkcanvas::PreparedPath>> paths;
    std::vector<std::shared_ptr<nkcanvas::PreparedTexture>> images;
    std::vector<std::shared_ptr<nkcanvas::PreparedGlyphs>> text_owners;
    std::vector<std::shared_ptr<const nkcanvas::PreparedGlyphs>> row_owners;
    std::vector<nkcanvas::TextEngine *> text_engines;
    std::vector<std::shared_ptr<nkcanvas::TextEngine>> text_engine_owners;
    bool sealable = true;
    const char *invalid_reason = "a frame resource could not be prepared";
    const char *frame_stage = "start";
};

// A sealed frame for the render thread.
struct FrameSubmission {
    nkcanvas_renderer renderer{};
    nk_surface surface = NK_INVALID_HANDLE;
    nk_surface_frame frame = NK_INVALID_HANDLE;
    nk_surface_frame_target frame_target{};
    std::shared_ptr<const nkcanvas::SealedRenderPlan> plan;
    std::vector<nkcanvas::TextEngine *> text_engines;
    std::vector<std::shared_ptr<nkcanvas::TextEngine>> text_engine_owners;
    // Kept alive until the frame has rendered; `upload_mutex`, which it owns, is held while the
    // frame's atlases upload.
    std::shared_ptr<void> upload_owner;
    std::mutex *upload_mutex = nullptr;
};

struct DisplayListView {
    const nkcanvas::DisplayList *list = nullptr;
    uint64_t revision = 0;
    // Hash of the commands last submitted, so resubmitting identical commands is not seen as a change.
    uint64_t content_hash = 0;
    explicit operator bool() const { return list != nullptr; }
};

// Holds Canvas's renderers, display lists and resources, with the caller's own state when given,
// locked together while a frame is built. submit() releases them all.
class NKCANVAS_INTERNAL_API FrameScope {
public:
    FrameScope();
    explicit FrameScope(std::mutex &client_mutex);
    FrameScope(const FrameScope &) = delete;
    FrameScope &operator=(const FrameScope &) = delete;

    // Selects the renderer the methods below use; false when the handle is stale. Call it first.
    bool bind_renderer(nkcanvas_renderer renderer);
    // The backend renderer for a frame built and executed on this thread. A headless frame needs
    // the renderer to already have one.
    nkcanvas_result ensure_inline_renderer(nk_surface surface,
                                           const nk_surface_frame_target *acquired_target,
                                           const nk_surface_frame_target &frame_target,
                                           bool headless);
    nkcanvas_result ensure_inline_renderer_ready();
    // Null until one of the two above made it.
    nkcanvas::CanvasRenderer *backend() const;
    nkcanvas::Compositor &compositor() const;
    nkcanvas_renderer_stats &stats() const;
    // Empty when the handle is stale.
    DisplayListView display_list(nkcanvas_display_list handle) const;
    // Pre-warms every text layout referenced by `plan` into its shared glyph atlas without
    // publishing geometry or UVs, so a subsequent layout compile sees a settled atlas.
    void settle_plan_text_atlases(const nkcanvas::RenderPlan &plan,
                                  const std::array<float, 6> &device_transform,
                                  const nkcanvas_frame_info &frame_info) const;
    nkcanvas_result prepare_plan(nkcanvas::RenderPlan &plan, const nkcanvas_frame_info &frame_info,
                                 nkcanvas::FrameResources &frame_resources,
                                 nkcanvas::OwnedFrameResources &owned_resources,
                                 const PlanResourcePrepareOptions &options,
                                 PlanResourceStorage &storage);
    // Ensures the inline backend is ready, uploads glyph atlases for `text_engines`, and executes
    // `plan` on the calling thread.
    nkcanvas_result execute_inline(const nkcanvas::RenderPlan &plan,
                                   const nkcanvas::FrameResources &resources,
                                   const nkcanvas::WindowTarget &window,
                                   const std::vector<nkcanvas::TextEngine *> &text_engines,
                                   nkcanvas::RenderExecutionError *error = nullptr);
    // Hands the frame to the render thread: registers it as `out_step`, or without one queues it as
    // a standalone frame. Unlocks the scope before doing either, so nothing of it is usable after.
    nkcanvas_result submit(FrameSubmission &&submission, uint64_t acquired_at_ns,
                           uint64_t build_started_at_ns, AcquiredFrameGuard &frame_guard,
                           nk_surface_frame_step *out_step);

private:
    std::unique_lock<std::mutex> renderer_lock_;
    std::unique_lock<std::mutex> lists_lock_;
    std::unique_lock<std::mutex> resources_lock_;
    std::unique_lock<std::mutex> client_lock_;
    std::unique_lock<std::mutex> cpu_lock_;
    RendererSlot *renderer_ = nullptr;
};

// ---- Display lists ----

// Holds the display lists locked, with the caller's own state when given, to look them up and to
// keep them: a retained list is not destroyed until released.
class NKCANVAS_INTERNAL_API DisplayListScope {
public:
    DisplayListScope();
    explicit DisplayListScope(std::mutex &client_mutex);
    DisplayListScope(const DisplayListScope &) = delete;
    DisplayListScope &operator=(const DisplayListScope &) = delete;

    bool alive(nkcanvas_display_list handle) const;
    // False when the handle is stale or its count is full.
    bool retain(nkcanvas_display_list handle);
    // Ignores a stale handle.
    void release(nkcanvas_display_list handle);

private:
    std::unique_lock<std::mutex> client_lock_;
    std::unique_lock<std::mutex> lists_lock_;
};

// ---- Fonts and text ----

// The collection behind a font-collection resource; null when the handle is stale or the collection
// unusable. The result stays valid after the resource is destroyed.
NKCANVAS_INTERNAL_API std::shared_ptr<nkcanvas::FontCollection>
acquire_font_collection(nkcanvas_resource fonts);
NKCANVAS_INTERNAL_API bool text_options_from_api(const nkcanvas_text_style *text_style,
                                                 const nkcanvas_paragraph_style *paragraph_style,
                                                 nkcanvas::TextLayoutOptions &out);

} // namespace nkcanvas_api
