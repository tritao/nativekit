// State and helpers shared by the C API translation units (api*.cpp): the handle tables, their slot
// types, and the helpers one unit defines for another. Internal to the library; nothing here is
// exported. Each unit opens the namespace with a file-scope using-directive, so unqualified lookup
// in the units is the same as inside an anonymous namespace.
#pragma once

#include "canvas_internal_api.h"
#include "nativekit_canvas.h"

#include "nativekit_graphics.h"

#include "compositor/compositor.h"
#include "display_list/display_list.h"
#include "prepare/nanovg_path.h"
#include "prepare/text_engine.h"
#include "render/frame_resources.h"
#include "render/sealed_render_plan.h"
#include "render/canvas_renderer.h"

#include <array>
#include <cstdint>
#include <deque>
#include <initializer_list>
#include <list>
#include <map>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <string>
#include <tuple>
#include <unordered_map>
#include <utility>
#include <vector>

namespace nkcanvas_api {

struct DisplayListSlot {
    std::unique_ptr<nkcanvas::DisplayList> list;
    std::vector<nkcanvas::ResourceId> resources;
    uint32_t custom_refs = 0;
    uint16_t generation = 1;
    uint64_t revision = 1;
    /** Hash of the commands last submitted, so resubmitting identical commands is not seen as a
     * change. */
    uint64_t content_hash = 0;
};

struct FontEntry {
    std::string path;
    nkcanvas::FontFamily family = nkcanvas::FontFamily::Default;
    std::shared_ptr<std::vector<uint8_t>> data{};
};

struct ResourceSlot {
    nkcanvas::ResourceKind kind{};
    uint16_t generation = 1;
    bool externally_alive = true;
    uint32_t display_refs = 0;
    std::vector<FontEntry> fonts;
    std::shared_ptr<nkcanvas::FontCollection> font_collection;
    bool system_fallbacks = false;
    // One engine per font collection, made with its first text layout and shared by all of them.
    // A font collection slot and its text layout slots point at it; resources_mutex guards it.
    std::shared_ptr<nkcanvas::TextEngine> shared_text;
    bool text_code_word_boundaries = false;
    // Shared so a frame binds it with its lifetime: the renderers release its target once it is
    // gone.
    std::shared_ptr<nkcanvas::SurfaceProducer> surface;
    nk_graphics_image graphics_image{};
    std::map<std::tuple<int32_t, uint32_t, uint32_t>, std::shared_ptr<nkcanvas::PreparedGlyphs>>
        visible_text_glyphs;
    std::map<std::pair<int32_t, uint32_t>, std::shared_ptr<const nkcanvas::PreparedGlyphs>>
        visible_line_glyphs;
    nkcanvas::PreparedGlyphs text_glyphs;
    std::unordered_map<int32_t, nkcanvas::PreparedGlyphs> scaled_text_glyphs;
    nkcanvas_color text_color{1.0f, 1.0f, 1.0f, 1.0f};
    nkcanvas::TextPaintRuns text_paint_runs;
    // A row texture is useful only when placement repeats. Moving text keeps
    // the direct glyph path instead of creating one-use render targets.
    bool row_placement_known = false;
    std::array<float, 6> row_placement{};
    // Admit only repeated row contents, not a new GPU target for every edit.
    // Track publications rather than line indices so edits can move cached rows.
    // Entries are pruned to the current visible rows (at most 96).
    std::unordered_map<uint64_t, bool> row_raster_candidates;
    uint64_t text_content_revision = 1;
    float text_width = 0.0f;
    /* The layout this text-layout resource shows, which its engine holds. */
    nkcanvas::TextLayoutId text_layout_held = 0;
    nkcanvas::TextLayoutOptions text_options{};
    std::unique_ptr<nkcanvas::NanoVGPath> path;
    nkcanvas_color color{};
    nkcanvas::PreparedPaintKind paint_kind = nkcanvas::PreparedPaintKind::Solid;
    std::array<float, 2> gradient_start{};
    std::array<float, 2> gradient_end{};
    std::vector<nkcanvas_gradient_stop> gradient_stops;
    uint32_t image_width = 0;
    uint32_t image_height = 0;
    nkcanvas_image_format image_format = NKCANVAS_IMAGE_FORMAT_INVALID;
    nkcanvas_image_filter image_filter = NKCANVAS_IMAGE_FILTER_LINEAR;
    std::vector<uint8_t> pixels;

    /* The shared engine with this text layout resource's own layout and settings selected, so
     * every access goes through here. Null for a slot without one. */
    nkcanvas::TextEngine *text() const {
        if (shared_text) {
            shared_text->activate_layout(text_layout_held);
            shared_text->set_code_word_boundaries(text_code_word_boundaries);
        }
        return shared_text.get();
    }
};

struct PathCacheKey {
    uint32_t path = 0;
    std::array<uint32_t, 6> transform{};
    uint32_t pixel_scale = 0;
    uint32_t kind = 0;
    uint32_t stroke_width = 0;
    uint32_t line_cap = 0;
    uint32_t line_join = 0;
    uint32_t miter_limit = 0;

    bool operator==(const PathCacheKey &other) const {
        return path == other.path && transform == other.transform &&
               pixel_scale == other.pixel_scale && kind == other.kind &&
               stroke_width == other.stroke_width && line_cap == other.line_cap &&
               line_join == other.line_join && miter_limit == other.miter_limit;
    }
};

struct PathCacheKeyHash {
    size_t operator()(const PathCacheKey &key) const {
        size_t hash = key.path * 0x9E3779B1u;
        for (const uint32_t value : key.transform)
            hash = (hash * 0x9E3779B1u) ^ value;
        hash = (hash * 0x9E3779B1u) ^ key.pixel_scale;
        hash = (hash * 0x9E3779B1u) ^ key.kind;
        hash = (hash * 0x9E3779B1u) ^ key.stroke_width;
        hash = (hash * 0x9E3779B1u) ^ key.line_cap;
        hash = (hash * 0x9E3779B1u) ^ key.line_join;
        return (hash * 0x9E3779B1u) ^ key.miter_limit;
    }
};

struct PreparedPathCacheEntry {
    std::list<PathCacheKey>::iterator recency;
    std::shared_ptr<const nkcanvas::PreparedGeometry> geometry;
};

struct CustomEffectRegistrationStorage {
    uint32_t registration_id = 0;
    std::string name;
    std::string glsl410_fragment;
    std::string glsl300es_fragment;
    std::string hlsl5_fragment;
    std::string metal_macos_fragment;
    uint32_t parameter_components = 0;
    uint32_t pass_count = 1;
    uint32_t sampling_inputs = 1;
    std::array<float, 4> ink_overflow{};

    nkcanvas::CustomEffectRegistration native() const {
        return {registration_id,
                name.c_str(),
                glsl410_fragment.empty() ? nullptr : glsl410_fragment.c_str(),
                glsl300es_fragment.empty() ? nullptr : glsl300es_fragment.c_str(),
                hlsl5_fragment.empty() ? nullptr : hlsl5_fragment.c_str(),
                metal_macos_fragment.empty() ? nullptr : metal_macos_fragment.c_str(),
                parameter_components,
                pass_count,
                sampling_inputs,
                ink_overflow};
    }
};

struct RendererSlot {
    std::unique_ptr<nkcanvas::CanvasRenderer> renderer;
    nk_graphics_api backend_api = 0;
    nk_graphics_device backend_device{};
    uint64_t backend_native_device = 0;
    uint64_t backend_native_context = 0;
    uint32_t backend_context_generation = 0;
    bool headless = false;
    bool active = false;
    /* Frame steps registered and not yet run, which still use the backend: destroy waits for them.
     */
    uint32_t steps_to_run = 0;
    nkcanvas::Compositor compositor;
    std::unordered_map<PathCacheKey, PreparedPathCacheEntry, PathCacheKeyHash> paths;
    std::list<PathCacheKey> path_recency;
    std::vector<CustomEffectRegistrationStorage> custom_effects;
    std::size_t registered_custom_effects = 0;
    nkcanvas::CanvasGpuStats retired_gpu{};
    nkcanvas_renderer_stats stats{};
    /* Latest backend renderer snapshot published by the render thread so
     * nkcanvas_renderer_get_stats never stalls it. */
    nkcanvas::CanvasRendererStats published_renderer_stats{};
    bool has_published_renderer_stats = false;
    /* Set by nkcanvas_renderer_set_gpu_frame_timing, and handed to each backend renderer the slot
     * gets. */
    bool gpu_frame_timing = false;
    /* The newest GPU frame time, published by the render thread after each frame so a poll never
     * waits for one. */
    uint64_t gpu_last_frame_ns = 0;
    uint64_t gpu_timed_frames = 0;
    uint16_t generation = 1;
};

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
};

extern NKCANVAS_INTERNAL_API std::mutex lists_mutex;
extern NKCANVAS_INTERNAL_API std::vector<DisplayListSlot> &lists;
extern NKCANVAS_INTERNAL_API std::mutex resources_mutex;
extern NKCANVAS_INTERNAL_API std::vector<ResourceSlot> &resources;
extern NKCANVAS_INTERNAL_API std::mutex renderers_mutex;
extern NKCANVAS_INTERNAL_API std::deque<RendererSlot> &renderers;
extern NKCANVAS_INTERNAL_API std::shared_mutex renderer_execution_mutex;
extern NKCANVAS_INTERNAL_API std::mutex renderer_cpu_mutex;

inline uint32_t make_handle(uint16_t generation, uint16_t slot) {
    return (static_cast<uint32_t>(generation) << 16) | slot;
}

inline DisplayListSlot *resolve(nkcanvas_display_list handle) {
    const uint16_t slot = static_cast<uint16_t>(handle.id);
    const uint16_t generation = static_cast<uint16_t>(handle.id >> 16);
    if (!slot || slot > lists.size())
        return nullptr;
    auto &entry = lists[slot - 1];
    return entry.list && entry.generation == generation ? &entry : nullptr;
}

inline ResourceSlot *resolve(nkcanvas_resource handle, nkcanvas::ResourceKind expected) {
    const nkcanvas::ResourceId id{handle.id};
    if (!nkcanvas::is_resource_id(id, expected))
        return nullptr;
    const uint16_t slot = static_cast<uint16_t>(handle.id);
    const uint16_t generation = static_cast<uint16_t>((handle.id >> 16) & 0x0FFF);
    if (!slot || slot > resources.size())
        return nullptr;
    auto &entry = resources[slot - 1];
    return entry.kind == expected && entry.generation == generation && entry.externally_alive
               ? &entry
               : nullptr;
}

inline ResourceSlot *resolve_retained(nkcanvas_resource handle, nkcanvas::ResourceKind expected) {
    const nkcanvas::ResourceId id{handle.id};
    if (!nkcanvas::is_resource_id(id, expected))
        return nullptr;
    const uint16_t slot = static_cast<uint16_t>(handle.id);
    const uint16_t generation = static_cast<uint16_t>((handle.id >> 16) & 0x0FFF);
    if (!slot || slot > resources.size())
        return nullptr;
    auto &entry = resources[slot - 1];
    return entry.kind == expected && entry.generation == generation ? &entry : nullptr;
}

inline RendererSlot *resolve(nkcanvas_renderer handle) {
    const uint16_t slot = static_cast<uint16_t>(handle.id);
    const uint16_t generation = static_cast<uint16_t>(handle.id >> 16);
    if (!slot || slot > renderers.size())
        return nullptr;
    auto &entry = renderers[slot - 1];
    return entry.active && entry.generation == generation ? &entry : nullptr;
}

inline uint64_t elapsed_ns(uint64_t start, uint64_t end) noexcept {
    return end >= start ? end - start : 0;
}

// api_resources.cpp
nkcanvas_result allocate_resource(nkcanvas::ResourceKind kind, nkcanvas_resource *out,
                                  ResourceSlot **out_slot);
void release_resource_slot(ResourceSlot &slot);
// What a built frame read of a mutable resource: a frame is stale once the state differs.
using ResourceDependencyState = std::array<uint64_t, 6>;
// False unless the handle names a retained text layout or render target. resources_mutex is held.
NKCANVAS_INTERNAL_API bool resource_dependency_state(nkcanvas_resource handle,
                                                     ResourceDependencyState &out);

// api_text.cpp
void tint_text_glyphs(nkcanvas::PreparedGlyphs &glyphs, const nkcanvas_color &color,
                      const nkcanvas::TextPaintRuns &runs = {});
nkcanvas::GlyphTint glyph_tint_from_color(const nkcanvas_color &color);
NKCANVAS_INTERNAL_API bool text_options_from_api(const nkcanvas_text_style *text_style,
                                                 const nkcanvas_paragraph_style *paragraph_style,
                                                 nkcanvas::TextLayoutOptions &out);

// api_render.cpp
nkcanvas_result map_surface_status(nk_result status);
NKCANVAS_INTERNAL_API nkcanvas_result
map_renderer_failure(const nkcanvas::CanvasRenderer *renderer);
void discard_stale_renderer(RendererSlot &slot, const nk_surface_frame_target &target);
nkcanvas_result register_custom_effects(RendererSlot &slot);
void retain_text_engine(const std::shared_ptr<nkcanvas::TextEngine> &engine,
                        std::vector<nkcanvas::TextEngine *> &engines,
                        std::vector<std::shared_ptr<nkcanvas::TextEngine>> &owners);
struct AcquiredFrameGuard;
// Hands a built frame to the render thread: registers it as `out_step`, or without one queues it as
// a standalone frame. Releases `locks`, which hold the renderer's slot, before doing either.
NKCANVAS_INTERNAL_API nkcanvas_result dispatch_render_submission(
    std::unique_ptr<RenderSubmission> submission, RendererSlot &renderer_slot,
    uint64_t acquired_at_ns, uint64_t build_started_at_ns,
    std::initializer_list<std::unique_lock<std::mutex> *> locks, AcquiredFrameGuard &frame_guard,
    nk_surface_frame_step *out_step);

// api_frame_prepare.cpp
nkcanvas_result text_resource_failure(nkcanvas_result fallback);
PathCacheKey path_cache_key(nkcanvas_resource path, const std::array<float, 6> &transform,
                            float pixel_scale, const nkcanvas::RenderCommand &command);
std::pair<uint32_t, uint32_t>
visible_text_line_range(ResourceSlot &layout, const nkcanvas::RenderCommand &command,
                        const std::array<float, 6> &transform, const nkcanvas_frame_info &frame,
                        const nkcanvas::RenderTargetDescriptor &target);
nkcanvas::GlyphWindow visible_text_window(const nkcanvas::RenderCommand &command,
                                          const std::array<float, 6> &transform,
                                          const nkcanvas_frame_info &frame,
                                          const nkcanvas::RenderTargetDescriptor &target);
nkcanvas::GlyphWindow row_window(nkcanvas::GlyphWindow window, float row_x);
std::shared_ptr<nkcanvas::PreparedGlyphs>
prepare_visible_text(ResourceSlot &layout, const nkcanvas::RenderCommand &command,
                     const std::array<float, 6> &transform, const nkcanvas_frame_info &frame,
                     const nkcanvas::RenderTargetDescriptor &target, int32_t scale_key,
                     float scale);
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
std::array<float, 6> tessellation_transform(const std::array<float, 6> &transform);
std::array<float, 6> placement_transform(const std::array<float, 6> &transform);
PreparedPathCacheEntry *prepare_cached_path(RendererSlot &renderer, nkcanvas_resource path_handle,
                                            const ResourceSlot &path,
                                            const std::array<float, 6> &transform,
                                            float pixel_scale,
                                            const nkcanvas::RenderCommand &command);
nkcanvas::PreparedPaint paint_color(ResourceSlot *paint, const std::array<float, 6> &tessellation);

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
// The backend renderer for a frame built and executed on this thread. A headless frame needs the
// slot to already have one.
NKCANVAS_INTERNAL_API nkcanvas_result ensure_inline_renderer(
    RendererSlot &slot, nk_surface surface, const nk_surface_frame_target *acquired_target,
    const nk_surface_frame_target &frame_target, bool headless);
NKCANVAS_INTERNAL_API nkcanvas_result ensure_inline_renderer_ready(RendererSlot &slot);
NKCANVAS_INTERNAL_API nkcanvas_result resolve_frame_step_ticket(
    nk_surface_frame frame, nk_bool load_existing, nk_surface_frame_step *out_step,
    nk_surface &out_surface, nk_surface_frame_target &out_target);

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

NKCANVAS_INTERNAL_API nkcanvas_result prepare_plan_resources(
    RendererSlot &renderer_slot, nkcanvas::RenderPlan &plan, const nkcanvas_frame_info &frame_info,
    nkcanvas::FrameResources &frame_resources, nkcanvas::OwnedFrameResources &owned_resources,
    const PlanResourcePrepareOptions &options, PlanResourceStorage &storage);

} // namespace nkcanvas_api
