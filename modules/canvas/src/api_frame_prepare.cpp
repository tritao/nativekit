// Per-frame preparation both frame builders share: visible text, cached path geometry, paints, effect cache keys and
// plan statistics.

#include "api_internal.h"

#include "nativekit_time.h"

#include "core/executor.hpp"
#include "core/frame_backend.hpp"
#include "prepare/image_pixels.h"
#include "prepare/prepared_path.h"
#include "prepare/text_raster.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <limits>
#include <unordered_set>

using namespace nkcanvas_api;

namespace {

uint32_t float_bits(float value) {
    uint32_t bits = 0;
    std::memcpy(&bits, &value, sizeof(bits));
    return bits;
}

float average_scale(const std::array<float, 6> &transform) {
    const float x_scale = std::sqrt(transform[0] * transform[0] + transform[2] * transform[2]);
    const float y_scale = std::sqrt(transform[1] * transform[1] + transform[3] * transform[3]);
    return (x_scale + y_scale) * 0.5f;
}

uint64_t geometry_memory_bytes(const nkcanvas::PreparedGeometry &geometry) {
    return static_cast<uint64_t>(geometry.paths.capacity()) * sizeof(nkcanvas::PreparedPathRange) +
           static_cast<uint64_t>(geometry.vertices.capacity()) * sizeof(nkcanvas::PreparedVertex);
}

} // namespace

namespace nkcanvas_api {

// Called with resources_mutex held after failed glyph preparation.
nkcanvas_result text_resource_failure(nkcanvas_result fallback) {
    for (const auto &slot : resources)
        if (slot.text && slot.text->resource_limited()) return NKCANVAS_ERROR_RESOURCE_LIMIT;
    return fallback;
}

void add_effect_cache_pixel_scale(nkcanvas::RenderPlan &plan, float pixel_scale) {
    const uint32_t scale = float_bits(pixel_scale);
    for (auto &pass : plan.passes) {
        if (pass.kind == nkcanvas::RenderPassKind::Raster && !pass.cache_key)
            pass.cache_key = static_cast<uint64_t>(scale) ^ UINT64_C(0xD6E8FEB86659FD93);
        if ((pass.kind != nkcanvas::RenderPassKind::Effect &&
             pass.kind != nkcanvas::RenderPassKind::Raster) ||
            !pass.cache_key)
            continue;
        pass.cache_key ^= static_cast<uint64_t>(scale) + UINT64_C(0x9E3779B97F4A7C15) +
                          (pass.cache_key << 6) + (pass.cache_key >> 2);
        if (!pass.cache_key)
            pass.cache_key = 1;
    }
}

PathCacheKey path_cache_key(nkcanvas_resource path, const std::array<float, 6> &transform,
                            float pixel_scale, const nkcanvas::RenderCommand &command) {
    PathCacheKey key{};
    key.path = path.id;
    key.pixel_scale = float_bits(pixel_scale);
    key.kind = static_cast<uint32_t>(command.kind);
    key.stroke_width = float_bits(command.stroke_width);
    key.line_cap = command.line_cap;
    key.line_join = command.line_join;
    key.miter_limit = float_bits(command.miter_limit);
    for (size_t index = 0; index < transform.size(); ++index)
        key.transform[index] = float_bits(transform[index]);
    return key;
}

// Retain bounded viewport snapshots without mutating an earlier command's range.
std::pair<uint32_t, uint32_t> visible_text_line_range(
    ResourceSlot &layout, const nkcanvas::RenderCommand &command,
    const std::array<float, 6> &transform, const nkcanvas_frame_info &frame,
    const nkcanvas::RenderTargetDescriptor &target) {
    float min_y = -INFINITY, max_y = INFINITY;
    // Rotated/skewed text keeps the full preparation path. Axis-aligned text
    // can map the framebuffer/scissor bounds back to its local vertical range.
    if (transform[1] == 0 && transform[2] == 0 && transform[3] != 0 &&
        target.origin_x == 0.0f && target.origin_y == 0.0f) {
        float top = 0;
        float bottom = target.height > 0 ? static_cast<float>(target.height)
                                         : static_cast<float>(frame.framebuffer_height);
        if (command.has_scissor) {
            top = std::max(top, command.scissor_y);
            bottom = std::min(bottom, command.scissor_y + command.scissor_height);
        }
        if (bottom < top)
            bottom = top;
        const float a = (top - transform[5]) / transform[3] - command.y;
        const float b = (bottom - transform[5]) / transform[3] - command.y;
        min_y = std::min(a, b);
        max_y = std::max(a, b);
    }
    return layout.text->visible_lines(min_y, max_y);
}

// Horizontal counterpart of visible_text_line_range, in layout units relative to
// the command origin. Very long lines publish only the glyphs inside it, so a row
// shifts it by its own offset.
nkcanvas::GlyphWindow visible_text_window(
    const nkcanvas::RenderCommand &command, const std::array<float, 6> &transform,
    const nkcanvas_frame_info &frame, const nkcanvas::RenderTargetDescriptor &target) {
    if (transform[1] != 0 || transform[2] != 0 || transform[0] == 0 ||
        target.origin_x != 0.0f || target.origin_y != 0.0f)
        return {};
    float left = 0;
    float right = target.width > 0 ? static_cast<float>(target.width)
                                  : static_cast<float>(frame.framebuffer_width);
    if (command.has_scissor) {
        left = std::max(left, command.scissor_x);
        right = std::min(right, command.scissor_x + command.scissor_width);
    }
    if (right < left)
        right = left;
    const float a = (left - transform[4]) / transform[0] - command.x;
    const float b = (right - transform[4]) / transform[0] - command.x;
    return {std::min(a, b), std::max(a, b)};
}

nkcanvas::GlyphWindow row_window(nkcanvas::GlyphWindow window, float row_x) {
    window.min_x -= row_x;
    window.max_x -= row_x;
    return window;
}

std::shared_ptr<nkcanvas::PreparedGlyphs> prepare_visible_text(
    ResourceSlot &layout, const nkcanvas::RenderCommand &command,
    const std::array<float, 6> &transform, const nkcanvas_frame_info &frame,
    const nkcanvas::RenderTargetDescriptor &target, int32_t scale_key, float scale) {
    const auto lines = visible_text_line_range(layout, command, transform, frame, target);
    const auto key = std::make_tuple(scale_key, lines.first, lines.second);
    auto found = layout.visible_text_glyphs.find(key);
    if (found == layout.visible_text_glyphs.end()) {
        if (layout.visible_text_glyphs.size() >= 16)
            layout.visible_text_glyphs.clear();
        found = layout.visible_text_glyphs.emplace(key, std::make_shared<nkcanvas::PreparedGlyphs>()).first;
    }
    auto glyphs = found->second;
    if (!layout.text->prepared_glyphs_current(*glyphs)) {
        // A sealed frame may still own the previous viewport. Rebuild into a
        // fresh buffer instead of changing glyphs that its render thread reads.
        if (found->second.use_count() > 2) {
            glyphs = std::make_shared<nkcanvas::PreparedGlyphs>();
            found->second = glyphs;
        }
        if (lines.second - lines.first <= 1) {
            layout.visible_line_glyphs.clear();
            if (!layout.text->prepare_glyphs_for_lines(lines.first, lines.second, 0, 0, scale,
                                                       nkcanvas::GlyphMode::Alpha, *glyphs))
                return {};
            tint_text_glyphs(*glyphs, layout.text_color, layout.text_color_ranges);
            return glyphs;
        }
        *glyphs = {};
        glyphs->layout_id = layout.text->active_layout_id();
        glyphs->layout_generation = layout.text->layout_generation();
        glyphs->first_line = static_cast<int32_t>(lines.first);
        glyphs->end_line = static_cast<int32_t>(lines.second);
        glyphs->pixel_scale = scale;
        glyphs->mode = nkcanvas::GlyphMode::Alpha;
        std::map<std::pair<int32_t, uint32_t>, std::shared_ptr<const nkcanvas::PreparedGlyphs>> retained_rows;
        bool complete = true;
        for (uint32_t index = lines.first; index < lines.second; ++index) {
            auto row = layout.text->published_glyphs_for_line(
                glyphs->layout_id, index, 0, 0, scale, nkcanvas::GlyphMode::Alpha,
                glyph_tint_from_color(layout.text_color), layout.text_color_ranges);
            if (!row) {
                complete = false;
                break;
            }
            retained_rows[{scale_key, index}] = row;
            const auto bounds = layout.text->line_bounds(index);
            const uint32_t vertex_base = static_cast<uint32_t>(glyphs->vertices.size());
            const uint32_t index_base = static_cast<uint32_t>(glyphs->indices.size());
            for (auto vertex : row->vertices) {
                // Row geometry stays in layout units. The draw transform
                // applies the device scale exactly once, including row offsets.
                vertex.x += bounds.x;
                vertex.y += bounds.y;
                glyphs->vertices.push_back(vertex);
            }
            for (uint32_t vertex_index : row->indices)
                glyphs->indices.push_back(vertex_index + vertex_base);
            for (auto batch : row->batches) {
                batch.first_vertex += vertex_base;
                batch.first_index += index_base;
                glyphs->batches.push_back(batch);
            }
            for (auto source : row->source_ranges) {
                source.first_vertex += vertex_base;
                glyphs->source_ranges.push_back(source);
            }
        }
        // Keep only the viewport's rows alive across the next edit. The
        // engine's row revision rejects changed geometry, colors and atlases.
        layout.visible_line_glyphs = std::move(retained_rows);
        if (!complete || !layout.text->prepared_glyphs_current(*glyphs)) {
            if (!layout.text->prepare_glyphs_for_lines(lines.first, lines.second, 0, 0, scale,
                                                       nkcanvas::GlyphMode::Alpha, *glyphs))
                return {};
            tint_text_glyphs(*glyphs, layout.text_color, layout.text_color_ranges);
        }
    }
    return glyphs;
}

// Reserve the first transient slot for the offscreen frame root. Compositor and
// layout compilation start their per-frame allocations after it when this root
// is active, so backdrop frames do not grow the target pool by one permanent ID.
constexpr uint16_t kBackdropRootTargetSlot = 0x8000;

nkcanvas::ResourceId backdrop_root_target() {
    return nkcanvas::make_resource_id(nkcanvas::ResourceKind::RenderTarget, 1, kBackdropRootTargetSlot);
}

void append_backdrop_window_composite(nkcanvas::RenderPlan &plan, nkcanvas::ResourceId root_target,
                                      nkcanvas::ResourceId window_target, bool load_existing) {
    nkcanvas::RenderPass window_pass;
    window_pass.target = window_target;
    window_pass.load_existing = load_existing;
    window_pass.commands.push_back({nkcanvas::RenderCommandKind::CompositeTarget, root_target});
    plan.passes.push_back(std::move(window_pass));
    plan.dependencies.push_back({root_target, window_target});
}

void accumulate_render_plan_stats(nkcanvas_renderer_stats &stats, const nkcanvas::RenderPlan &plan) {
    stats.compositor.isolated_layers += plan.isolated_layers;
    stats.compositor.bounded_layers += plan.bounded_layers;
    for (const auto &pass : plan.passes) {
        if (pass.kind == nkcanvas::RenderPassKind::Effect) {
            ++stats.compositor.effect_passes;
            if (pass.backdrop)
                ++stats.compositor.backdrop_passes;
        } else if (pass.kind == nkcanvas::RenderPassKind::Mask) {
            ++stats.compositor.mask_passes;
        }
    }
}

std::array<float, 6> tessellation_transform(const std::array<float, 6> &transform) {
    return {transform[0], transform[1], transform[2], transform[3], 0.0f, 0.0f};
}

std::array<float, 6> placement_transform(const std::array<float, 6> &transform) {
    return {1.0f, 0.0f, 0.0f, 1.0f, transform[4], transform[5]};
}

PreparedPathCacheEntry *prepare_cached_path(RendererSlot &renderer, nkcanvas_resource path_handle,
                                            const ResourceSlot &path,
                                            const std::array<float, 6> &transform,
                                            float pixel_scale, const nkcanvas::RenderCommand &command) {
    const PathCacheKey key = path_cache_key(path_handle, transform, pixel_scale, command);
    if (const auto found = renderer.paths.find(key); found != renderer.paths.end()) {
        ++renderer.stats.paths.cache.hits;
        renderer.path_recency.splice(renderer.path_recency.begin(), renderer.path_recency, found->second.recency);
        return &found->second;
    }
    ++renderer.stats.paths.cache.misses;
    if (!path.path || !path.path->valid())
        return nullptr;
    nkcanvas::PathPreparationParams params;
    params.device_pixel_ratio = pixel_scale;
    params.transform = transform;
    const bool stroke = command.kind == nkcanvas::RenderCommandKind::StrokePath;
    if (stroke) {
        params.stroke_width = command.stroke_width * average_scale(transform);
        params.line_cap = static_cast<nkcanvas::PathLineCap>(command.line_cap);
        params.line_join = static_cast<nkcanvas::PathLineJoin>(command.line_join);
        params.miter_limit = command.miter_limit;
    }
    nkcanvas::PreparedGeometry geometry;
    ++renderer.stats.paths.preparations;
    const auto start = std::chrono::steady_clock::now();
    const bool prepared = stroke ? nkcanvas::prepare_stroke(*path.path, params, geometry)
                                 : nkcanvas::prepare_fill(*path.path, params, geometry);
    renderer.stats.paths.tessellation_ns +=
        static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                  std::chrono::steady_clock::now() - start)
                                  .count());
    if (!prepared)
        return nullptr;
    const uint64_t geometry_bytes = geometry_memory_bytes(geometry);
    renderer.stats.paths.vertices_generated += geometry.vertices.size();
    renderer.stats.paths.geometry_bytes_allocated += geometry_bytes;
    {
        auto cached_geometry = std::make_shared<const nkcanvas::PreparedGeometry>(std::move(geometry));
        // Evict only the least recently used geometry. Clearing the entire
        // cache lets transient paths repeatedly discard frequently drawn icons.
        constexpr size_t max_cached_paths = 256;
        if (renderer.paths.size() >= max_cached_paths) {
            const auto victim = renderer.paths.find(renderer.path_recency.back());
            renderer.stats.paths.cache.bytes -= geometry_memory_bytes(*victim->second.geometry);
            renderer.paths.erase(victim);
            renderer.path_recency.pop_back();
        }
        auto [found, inserted] = renderer.paths.emplace(key, PreparedPathCacheEntry{});
        if (!inserted)
            return &found->second;
        renderer.path_recency.push_front(key);
        found->second.recency = renderer.path_recency.begin();
        found->second.geometry = std::move(cached_geometry);
        renderer.stats.paths.cache.bytes += geometry_bytes;
        renderer.stats.paths.cache.entries = renderer.paths.size();
        return &found->second;
    }
}

nkcanvas::PreparedPaint paint_color(ResourceSlot *paint, const std::array<float, 6> &tessellation) {
    nkcanvas::PreparedPaint result{};
    result.transform[0] = result.transform[3] = 1.0f;
    result.feather = 1.0f;
    const nkcanvas_color color = paint ? paint->color : nkcanvas_color{0.0f, 0.0f, 0.0f, 1.0f};
    result.inner_color = {color.red, color.green, color.blue, color.alpha};
    result.outer_color = result.inner_color;
    if (!paint || paint->paint_kind != nkcanvas::PreparedPaintKind::LinearGradient)
        return result;

    result.kind = nkcanvas::PreparedPaintKind::LinearGradient;
    const auto transform_point = [&tessellation](const std::array<float, 2> &point) {
        return std::array<float, 2>{point[0] * tessellation[0] + point[1] * tessellation[2],
                                    point[0] * tessellation[1] + point[1] * tessellation[3]};
    };
    const auto start = transform_point(paint->gradient_start);
    const auto end = transform_point(paint->gradient_end);
    result.gradient_start[0] = start[0];
    result.gradient_start[1] = start[1];
    result.gradient_end[0] = end[0];
    result.gradient_end[1] = end[1];
    result.gradient_stop_count = static_cast<uint32_t>(paint->gradient_stops.size());
    for (uint32_t index = 0; index < result.gradient_stop_count; ++index) {
        const auto &stop = paint->gradient_stops[index];
        result.gradient_stops[index].offset = stop.offset;
        result.gradient_stops[index].color = {stop.color.red, stop.color.green, stop.color.blue,
                                              stop.color.alpha};
    }
    result.inner_color = result.gradient_stops[0].color;
    result.outer_color = result.gradient_stops[result.gradient_stop_count - 1].color;
    return result;
}

bool valid_frame_info(const nkcanvas_frame_info *frame_info) {
    return frame_info && frame_info->struct_size >= sizeof(*frame_info) &&
           std::isfinite(frame_info->logical_width) && std::isfinite(frame_info->logical_height) &&
           std::isfinite(frame_info->pixel_scale) && frame_info->logical_width > 0.0f &&
           frame_info->logical_height > 0.0f && frame_info->framebuffer_width > 0 &&
           frame_info->framebuffer_height > 0 && frame_info->pixel_scale > 0.0f;
}

nkcanvas_result acquire_render_surface(nk_surface surface, const nkcanvas_frame_info *frame_info,
                                       const nk_surface_frame_target *acquired_target,
                                       bool threaded, nk_surface_frame &out_frame,
                                       nk_surface_frame_target &out_target,
                                       AcquiredFrameGuard &frame_guard,
                                       uint64_t &out_acquired_at_ns) {
    if (!acquired_target &&
        (!surface || nk_surface_set_frame_mode(surface, NK_SURFACE_FRAME_ON_DEMAND) != NK_OK))
        return NKCANVAS_ERROR_INVALID_ARGUMENT;
    out_target = {};
    out_target.struct_size = sizeof(out_target);
    if (acquired_target) {
        out_target = *acquired_target;
        if (out_target.width != frame_info->framebuffer_width ||
            out_target.height != frame_info->framebuffer_height)
            return NKCANVAS_ERROR_INVALID_ARGUMENT;
        return NKCANVAS_OK;
    }
    if (threaded) {
        nk::core::drain_standalone_frame_completions();
#if defined(__ANDROID__)
        /* The first frame can outlast the next Android frame callback. A frame still in flight on this
           surface is retryable, not a rendering failure. */
        if (nk::core::surface_has_open_frame(surface))
            return NKCANVAS_ERROR_RESOURCE_LIMIT;
#endif
        const nk_result acquire_status = nk_surface_acquire_frame(surface, &out_frame, &out_target);
        if (acquire_status != NK_OK) {
            nk::core::drain_standalone_frame_completions();
            const nk_result retry_status = nk_surface_acquire_frame(surface, &out_frame, &out_target);
            if (retry_status != NK_OK)
                return map_surface_status(retry_status);
        }
        frame_guard.frame = out_frame;
        out_acquired_at_ns = nk_time_now_ns();
        return NKCANVAS_OK;
    }
    const nk_result current_status = nk_surface_make_current(surface);
    if (current_status != NK_OK)
        return map_surface_status(current_status);
    const nk_result target_status = nk_surface_get_frame_target(surface, &out_target);
    if (target_status != NK_OK)
        return map_surface_status(target_status);
    return NKCANVAS_OK;
}

nkcanvas_result ensure_inline_renderer(RendererSlot &slot, nk_surface surface,
                                       const nk_surface_frame_target *acquired_target,
                                       const nk_surface_frame_target &frame_target) {
    discard_stale_renderer(slot, frame_target);
    if (!slot.renderer) {
        auto ui_renderer = nkcanvas::create_ui_renderer(surface, acquired_target);
        if (!ui_renderer)
            return NKCANVAS_ERROR_RENDERING;
        slot.renderer = std::move(ui_renderer);
        slot.backend_api = frame_target.api;
        slot.backend_device = frame_target.device;
        slot.backend_native_device = frame_target.native_device;
        slot.backend_native_context = frame_target.native_context;
        slot.backend_context_generation = frame_target.reserved[0];
    }
    return NKCANVAS_OK;
}

nkcanvas_result ensure_inline_renderer_ready(RendererSlot &slot) {
    const bool new_backend = !slot.renderer->valid();
    if (new_backend && !slot.renderer->initialize())
        return map_renderer_failure(slot.renderer.get());
    if (new_backend) {
        const nkcanvas_result effects_result = register_custom_effects(slot);
        if (effects_result != NKCANVAS_OK)
            return effects_result;
    }
    return NKCANVAS_OK;
}

nkcanvas_result resolve_frame_step_ticket(nk_surface_frame frame, nk_bool load_existing,
                                          nk_surface_frame_step *out_step, nk_surface &out_surface,
                                          nk_surface_frame_target &out_target) {
    if (!out_step || load_existing > 1 || !nk_executor_is_current(NK_EXECUTOR_PLATFORM))
        return NKCANVAS_ERROR_INVALID_ARGUMENT;
    nk::core::FrameTicket ticket{};
    if (!nk::core::lookup_frame_ticket(frame, &ticket) || ticket.queue_owned)
        return NKCANVAS_ERROR_INVALID_HANDLE;
    out_surface = ticket.surface;
    out_target = ticket.target;
    return NKCANVAS_OK;
}

nkcanvas_result prepare_plan_resources(
    RendererSlot &renderer_slot, nkcanvas::RenderPlan &plan,
    const nkcanvas_frame_info &frame_info, nkcanvas::FrameResources &frame_resources,
    nkcanvas::OwnedFrameResources &owned_resources, const PlanResourcePrepareOptions &options,
    PlanResourceStorage &storage) {
    const auto device_transform = [](const std::array<float, 6> &transform, float pixel_scale) {
        std::array<float, 6> result = transform;
        for (float &value : result)
            value *= pixel_scale;
        return result;
    };

    struct OwnedTextBind {
        nkcanvas::ResourceId id{};
        ResourceSlot *layout = nullptr;
        std::shared_ptr<nkcanvas::PreparedGlyphs> glyphs;
        uint64_t content_generation = 0;
    };
    struct OwnedRowBind {
        nkcanvas::ResourceId id{};
        ResourceSlot *layout = nullptr;
        std::shared_ptr<const nkcanvas::PreparedGlyphs> glyphs;
        uint32_t line_index = 0;
        float pixel_scale = 1.0f;
        uint64_t content_generation = 0;
        nkcanvas::GlyphWindow window;
    };
    std::vector<OwnedTextBind> owned_text_binds;
    std::vector<OwnedRowBind> owned_row_binds;
    std::vector<nkcanvas::RenderPass> promoted_row_rasters;
    std::vector<nkcanvas::RenderDependency> promoted_row_dependencies;
    std::unordered_set<uint32_t> occupied_row_targets;
    if (options.promote_row_rasters) {
        for (auto &existing_pass : plan.passes) {
            occupied_row_targets.insert(existing_pass.target.value);
            nkcanvas::visit_own_commands(
                existing_pass, [&](const std::vector<nkcanvas::RenderCommand> &commands) {
                    for (const auto &existing_command : commands)
                        if (existing_command.kind == nkcanvas::RenderCommandKind::CompositeTarget)
                            occupied_row_targets.insert(existing_command.resource.value);
                });
        }
    }
    uint32_t next_row_target_slot = UINT16_MAX;
    const auto allocate_row_target = [&]() -> nkcanvas::ResourceId {
        while (next_row_target_slot >= 0x8000u) {
            const auto candidate = nkcanvas::make_resource_id(
                nkcanvas::ResourceKind::RenderTarget, 1,
                static_cast<uint16_t>(next_row_target_slot--));
            if (occupied_row_targets.insert(candidate.value).second)
                return candidate;
        }
        return {};
    };

    uint32_t prepared_slot = 1;
    bool valid = true;
    storage.invalid_reason = "a frame resource could not be prepared";
    storage.frame_stage = "start";

    for (auto &pass : plan.passes) {
        if (pass.kind == nkcanvas::RenderPassKind::Mask && pass.mask.kind == nkcanvas::MaskKind::Image) {
            storage.frame_stage = "mask image";
            auto *image = resolve_retained(nkcanvas_resource{pass.mask.image.value},
                                           nkcanvas::ResourceKind::Image);
            if (!image) {
                valid = false;
                storage.invalid_reason = "a mask image resource was destroyed";
                break;
            }
            auto prepared = std::make_shared<nkcanvas::PreparedTexture>();
            if (!prepared) {
                valid = false;
                break;
            }
            prepared->token = pass.mask.image.value;
            prepared->type = nkcanvas::PreparedTextureType::Rgba;
            prepared->width = static_cast<int>(image->image_width);
            prepared->height = static_cast<int>(image->image_height);
            prepared->generation = 1;
            prepared->dirty = true;
            if (image->image_format == NKCANVAS_IMAGE_R8) {
                prepared->pixels.resize(image->pixels.size() * 4);
                for (size_t index = 0; index < image->pixels.size(); ++index) {
                    prepared->pixels[index * 4 + 0] = 255;
                    prepared->pixels[index * 4 + 1] = 255;
                    prepared->pixels[index * 4 + 2] = 255;
                    prepared->pixels[index * 4 + 3] = image->pixels[index];
                }
            } else {
                prepared->pixels = image->pixels;
            }
            auto *prepared_image = prepared.get();
            storage.images.push_back(std::move(prepared));
            if (!frame_resources.bind_image(pass.mask.image, *prepared_image,
                                            static_cast<uint64_t>(pass.mask.image.value))) {
                valid = false;
                break;
            }
            if (!owned_resources.bind_image(pass.mask.image, storage.images.back(),
                                            static_cast<uint64_t>(pass.mask.image.value)))
                storage.sealable = false;
        }

        const auto process_commands = [&](std::vector<nkcanvas::RenderCommand> &commands) {
            if (!valid)
                return;
            std::vector<size_t> dropped_commands;
            for (size_t command_index = 0; command_index < commands.size(); ++command_index) {
                auto &command = commands[command_index];
                if (options.custom_payload_only && !command.custom_payload)
                    continue;
                if (options.scale_to_device) {
                    command.scissor_x *= frame_info.pixel_scale;
                    command.scissor_y *= frame_info.pixel_scale;
                    command.scissor_width *= frame_info.pixel_scale;
                    command.scissor_height *= frame_info.pixel_scale;
                }
                if (command.kind == nkcanvas::RenderCommandKind::Path ||
                    command.kind == nkcanvas::RenderCommandKind::StrokePath) {
                    storage.frame_stage = "path: resolve resources";
                    auto *path = resolve_retained(nkcanvas_resource{command.resource.value},
                                                  nkcanvas::ResourceKind::Path);
                    auto *paint = command.paint.value
                                      ? resolve_retained(nkcanvas_resource{command.paint.value},
                                                         nkcanvas::ResourceKind::Paint)
                                      : nullptr;
                    if (!path || (command.paint.value && !paint) ||
                        prepared_slot > std::numeric_limits<uint16_t>::max()) {
                        valid = false;
                        storage.invalid_reason = !path ? "a path resource was destroyed"
                                                 : (command.paint.value && !paint)
                                                     ? "a paint resource was destroyed"
                                                     : "too many prepared resources in one frame";
                        break;
                    }
                    const auto transform = options.scale_to_device
                                               ? device_transform(command.transform, frame_info.pixel_scale)
                                               : command.transform;
                    const auto tessellation = tessellation_transform(transform);
                    const nkcanvas_resource path_handle{command.resource.value};
                    storage.frame_stage = "path: prepare cached geometry";
                    const auto cached =
                        prepare_cached_path(renderer_slot, path_handle, *path, tessellation,
                                            frame_info.pixel_scale, command);
                    auto prepared = std::make_shared<nkcanvas::PreparedPath>();
                    const auto kind = command.kind == nkcanvas::RenderCommandKind::StrokePath
                                          ? nkcanvas::PreparedPathKind::Stroke
                                          : nkcanvas::PreparedPathKind::Fill;
                    if (!prepared) {
                        valid = false;
                        storage.invalid_reason = "out of memory preparing a path";
                        break;
                    }
                    if (!cached ||
                        !prepared->set_view(kind, cached->geometry, paint_color(paint, tessellation))) {
                        if (options.skip_empty_paths) {
                            static uint32_t skipped_reports = 0;
                            if (skipped_reports < 8) {
                                ++skipped_reports;
                                std::fprintf(stderr,
                                             "UIKit render skipped a custom %s path with no drawable geometry "
                                             "(width %g, device scale %g, transform %g %g %g %g %g %g)\n",
                                             command.kind == nkcanvas::RenderCommandKind::StrokePath
                                                 ? "stroke"
                                                 : "fill",
                                             static_cast<double>(command.stroke_width),
                                             static_cast<double>(frame_info.pixel_scale),
                                             static_cast<double>(tessellation[0]),
                                             static_cast<double>(tessellation[1]),
                                             static_cast<double>(tessellation[2]),
                                             static_cast<double>(tessellation[3]),
                                             static_cast<double>(tessellation[4]),
                                             static_cast<double>(tessellation[5]));
                            }
                            dropped_commands.push_back(command_index);
                            continue;
                        }
                        valid = false;
                        break;
                    }
                    auto *prepared_path = prepared.get();
                    storage.paths.push_back(std::move(prepared));
                    const auto prepared_id = nkcanvas::make_resource_id(
                        nkcanvas::ResourceKind::Path, options.prepared_generation,
                        static_cast<uint16_t>(prepared_slot++));
                    command.resource = prepared_id;
                    command.transform = placement_transform(transform);
                    if (options.custom_payload_only) {
                        command.content_generation =
                            (static_cast<uint64_t>(PathCacheKeyHash{}(path_cache_key(
                                 path_handle, tessellation, frame_info.pixel_scale, command))) ^
                             (static_cast<uint64_t>(command.paint.value) << 32)) *
                            UINT64_C(1099511628211);
                        if (!command.content_generation)
                            command.content_generation = 1;
                    }
                    const uint64_t owned_generation =
                        options.custom_payload_only ? command.content_generation
                                                    : static_cast<uint64_t>(path_handle.id);
                    storage.frame_stage = "path: bind";
                    valid = frame_resources.bind_path(prepared_id, *prepared_path, 0,
                                                      command.content_generation);
                    if (valid && !owned_resources.bind_path(prepared_id, storage.paths.back(), 0,
                                                            owned_generation))
                        storage.sealable = false;
                } else if (command.kind == nkcanvas::RenderCommandKind::Image) {
                    const uint32_t source_resource = command.resource.value;
                    storage.frame_stage = "image: resolve resource";
                    auto *image = resolve_retained(nkcanvas_resource{command.resource.value},
                                                   nkcanvas::ResourceKind::Image);
                    if (!image || prepared_slot > std::numeric_limits<uint16_t>::max()) {
                        valid = false;
                        storage.invalid_reason = !image ? "an image resource was destroyed"
                                                        : "too many prepared resources in one frame";
                        break;
                    }
                    auto prepared = std::make_shared<nkcanvas::PreparedTexture>();
                    if (!prepared) {
                        valid = false;
                        break;
                    }
                    prepared->token = command.resource.value;
                    prepared->type = nkcanvas::PreparedTextureType::Rgba;
                    prepared->width = static_cast<int>(image->image_width);
                    prepared->height = static_cast<int>(image->image_height);
                    prepared->generation = 1;
                    prepared->dirty = true;
                    prepared->flags |= nkcanvas::PreparedImageFlags::Premultiplied;
                    if (image->image_filter == NKCANVAS_IMAGE_FILTER_NEAREST)
                        prepared->flags |= nkcanvas::PreparedImageFlags::Nearest;
                    prepared->pixels = image->image_format == NKCANVAS_IMAGE_R8
                                           ? nkcanvas::prepare_alpha8_pixels(image->pixels)
                                           : nkcanvas::prepare_rgba8_pixels(image->pixels);
                    auto *prepared_image = prepared.get();
                    storage.images.push_back(std::move(prepared));
                    const auto prepared_id = nkcanvas::make_resource_id(
                        nkcanvas::ResourceKind::Image, options.prepared_generation,
                        static_cast<uint16_t>(prepared_slot++));
                    command.resource = prepared_id;
                    if (options.scale_to_device)
                        command.transform = device_transform(command.transform, frame_info.pixel_scale);
                    storage.frame_stage = "image: bind";
                    valid = frame_resources.bind_image(prepared_id, *prepared_image,
                                                       static_cast<uint64_t>(source_resource));
                    if (valid && !owned_resources.bind_image(prepared_id, storage.images.back(),
                                                             static_cast<uint64_t>(source_resource)))
                        storage.sealable = false;
                } else if (options.scale_to_device &&
                           (command.kind == nkcanvas::RenderCommandKind::BoxShadow ||
                            command.kind == nkcanvas::RenderCommandKind::RectBorder)) {
                    command.transform = device_transform(command.transform, frame_info.pixel_scale);
                } else if (command.kind == nkcanvas::RenderCommandKind::GlyphBatch) {
                    const uint32_t source_resource = command.resource.value;
                    storage.frame_stage = "glyph batch: resolve text layout";
                    auto *layout = resolve_retained(nkcanvas_resource{command.resource.value},
                                                    nkcanvas::ResourceKind::TextLayout);
                    if (!layout || !layout->text ||
                        prepared_slot > std::numeric_limits<uint16_t>::max()) {
                        valid = false;
                        storage.invalid_reason = !layout ? "a text layout resource was destroyed"
                                                 : !layout->text ? "a text layout has no text engine"
                                                                 : "too many prepared resources in one frame";
                        break;
                    }
                    if (options.on_dependency)
                        options.on_dependency(nkcanvas_resource{command.resource.value}, *layout,
                                              options.on_dependency_user);
                    const auto transform = options.scale_to_device
                                               ? device_transform(command.transform, frame_info.pixel_scale)
                                               : command.transform;
                    const auto scale = nkcanvas::text_raster_scale_for_transform(transform.data());
                    if (!scale.key) {
                        valid = false;
                        storage.invalid_reason = "text raster scale is invalid";
                        break;
                    }
                    const int32_t raster_scale_key = scale.key;
                    const float raster_scale = scale.value;
                    const auto visible = visible_text_line_range(*layout, command, transform,
                                                                   frame_info, pass.target_descriptor);
                    const uint32_t row_count = visible.second - visible.first;
                    const auto base_window =
                        visible_text_window(command, transform, frame_info, pass.target_descriptor);

                    bool stable_placement = false;
                    if (options.promote_row_rasters) {
                        auto placement = transform;
                        const float origin_x =
                            command.x * transform[0] + command.y * transform[2] + transform[4];
                        const float origin_y =
                            command.x * transform[1] + command.y * transform[3] + transform[5];
                        placement[4] = origin_x - std::floor(origin_x);
                        placement[5] = origin_y - std::floor(origin_y);
                        stable_placement = layout->row_placement_known && layout->row_placement == placement;
                        layout->row_placement = placement;
                        layout->row_placement_known = true;
                        auto &raster_candidates = layout->row_raster_candidates;
                        if (row_count <= 1 || row_count > 96)
                            raster_candidates.clear();
                        else
                            for (auto &[publication, seen] : raster_candidates)
                                seen = false;
                    }

                    const bool use_row_path =
                        (options.always_use_row_path
                             ? (row_count >= 1)
                             : (row_count > 1 || (row_count == 1 && layout->text->text_count() > 2048))) &&
                        row_count <= std::numeric_limits<uint16_t>::max() - prepared_slot + 1;
                    if (use_row_path) {
                        std::vector<nkcanvas::RenderCommand> row_commands;
                        row_commands.reserve(row_count);
                        for (uint32_t row_index = visible.first; row_index < visible.second; ++row_index) {
                            const auto bounds = layout->text->line_bounds(row_index);
                            const auto window = row_window(base_window, bounds.x);
                            auto row = layout->text->published_glyphs_for_line(
                                layout->text->active_layout_id(), row_index, 0, 0, raster_scale,
                                nkcanvas::GlyphMode::Alpha, glyph_tint_from_color(layout->text_color),
                                layout->text_color_ranges, nkcanvas::GlyphPreparation::Rasterize, window);
                            if (!row) {
                                valid = false;
                                storage.invalid_reason = "a visible text row could not be prepared";
                                break;
                            }
                            bool stable_content = false;
                            if (options.promote_row_rasters && row_count > 1 && row_count <= 96) {
                                const auto [candidate, inserted] =
                                    layout->row_raster_candidates.try_emplace(row->publication_key, true);
                                stable_content = !inserted;
                                candidate->second = true;
                            }
                            auto row_command = command;
                            row_command.resource = nkcanvas::make_resource_id(
                                nkcanvas::ResourceKind::TextLayout, options.prepared_generation,
                                static_cast<uint16_t>(prepared_slot++));
                            const auto glyph_id = row_command.resource;
                            row_command.x += bounds.x;
                            row_command.y += bounds.y;
                            row_command.width = bounds.width;
                            row_command.height = bounds.height;
                            row_command.transform = transform;
                            const uint64_t content_generation =
                                (static_cast<uint64_t>(source_resource) << 32) ^ row->publication_key;
                            row_command.content_generation = content_generation;
                            if (options.custom_payload_only)
                                row_command.custom_payload = false;
                            valid = frame_resources.bind_text(row_command.resource, *row,
                                                              content_generation, {source_resource});
                            if (!valid)
                                break;
                            if (options.promote_row_rasters && stable_placement && stable_content &&
                                row_count > 1 && row_count <= 96 && transform[1] == 0.0f &&
                                transform[2] == 0.0f && transform[0] > 0.0f && transform[3] > 0.0f &&
                                !row->vertices.empty()) {
                                float min_y = INFINITY, max_y = -INFINITY;
                                for (const auto &vertex : row->vertices) {
                                    min_y = std::min(min_y, vertex.y);
                                    max_y = std::max(max_y, vertex.y);
                                }
                                const double top_value = std::floor(
                                    (min_y + row_command.y) * transform[3] + transform[5] - 2.0f);
                                const double bottom_value = std::ceil(
                                    (max_y + row_command.y) * transform[3] + transform[5] + 2.0f);
                                const int target_width = pass.target_descriptor.width > 0
                                                             ? pass.target_descriptor.width
                                                             : frame_info.framebuffer_width;
                                if (std::isfinite(top_value) && std::isfinite(bottom_value) &&
                                    top_value >= INT32_MIN && bottom_value <= INT32_MAX &&
                                    bottom_value > top_value &&
                                    bottom_value - top_value <= INT32_MAX && target_width > 0) {
                                    const int top = static_cast<int>(top_value);
                                    const int height = static_cast<int>(bottom_value - top_value);
                                    const auto target = allocate_row_target();
                                    if (target.value) {
                                        nkcanvas::RenderPass raster;
                                        raster.kind = nkcanvas::RenderPassKind::Raster;
                                        raster.target = target;
                                        raster.target_descriptor.width = target_width;
                                        raster.target_descriptor.height = height;
                                        raster.cache_key = row_command.content_generation;
                                        auto raster_command = row_command;
                                        raster_command.transform[5] +=
                                            raster_command.y * raster_command.transform[3] -
                                            static_cast<float>(top);
                                        raster_command.y = 0.0f;
                                        raster_command.has_scissor = false;
                                        raster_command.opacity = 1.0f;
                                        raster.commands.push_back(std::move(raster_command));
                                        promoted_row_rasters.push_back(std::move(raster));
                                        promoted_row_dependencies.push_back({target, pass.target});
                                        row_command.kind = nkcanvas::RenderCommandKind::CompositeTarget;
                                        row_command.resource = target;
                                        row_command.x = 0.0f;
                                        row_command.y = static_cast<float>(top);
                                        row_command.width = static_cast<float>(target_width);
                                        row_command.height = static_cast<float>(height);
                                        row_command.transform = {1.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f};
                                    }
                                }
                            }
                            owned_row_binds.push_back({glyph_id, layout, std::move(row), row_index,
                                                       raster_scale, content_generation, window});
                            row_commands.push_back(std::move(row_command));
                        }
                        if (options.promote_row_rasters)
                            std::erase_if(layout->row_raster_candidates,
                                          [](const auto &entry) { return !entry.second; });
                        if (!valid)
                            break;
                        retain_text_engine(layout->text, storage.text_engines,
                                           storage.text_engine_owners);
                        command = std::move(row_commands.front());
                        commands.insert(commands.begin() + command_index + 1,
                                        std::make_move_iterator(row_commands.begin() + 1),
                                        std::make_move_iterator(row_commands.end()));
                        renderer_slot.stats.compositor.render_plan_commands += row_count - 1;
                        command_index += row_count - 1;
                        continue;
                    }
                    auto viewport_glyphs =
                        prepare_visible_text(*layout, command, transform, frame_info,
                                             pass.target_descriptor, raster_scale_key, raster_scale);
                    valid = viewport_glyphs != nullptr;
                    if (!valid)
                        break;
                    auto *glyphs = viewport_glyphs.get();
                    const auto prepared_id = nkcanvas::make_resource_id(
                        nkcanvas::ResourceKind::TextLayout, options.prepared_generation,
                        static_cast<uint16_t>(prepared_slot++));
                    const uint64_t content_generation =
                        (static_cast<uint64_t>(source_resource) << 32) ^
                        layout->text->layout_generation() ^
                        (layout->text->font_collection_generation() +
                         layout->text_content_revision * UINT64_C(0x9e3779b97f4a7c15));
                    storage.frame_stage = "glyph batch: bind glyphs";
                    valid = frame_resources.bind_text(prepared_id, *glyphs, content_generation);
                    if (valid)
                        owned_text_binds.push_back(
                            {prepared_id, layout, std::move(viewport_glyphs), content_generation});
                    command.resource = prepared_id;
                    command.transform = transform;
                    retain_text_engine(layout->text, storage.text_engines,
                                       storage.text_engine_owners);
                } else if (command.kind == nkcanvas::RenderCommandKind::CompositeTarget) {
                    storage.frame_stage = "composite target: check resource id";
                    if (!nkcanvas::is_resource_id(command.resource,
                                                  nkcanvas::ResourceKind::RenderTarget)) {
                        valid = false;
                        storage.invalid_reason = "a composite target is not a render target resource";
                        break;
                    }
                    const uint16_t target_slot = static_cast<uint16_t>(command.resource.value);
                    if (target_slot < nkcanvas::kFirstTransientRenderTargetSlot &&
                        command.resource.value != options.compile_target.value) {
                        storage.frame_stage = "composite target: resolve retained render target";
                        auto *surface_slot = resolve_retained(
                            nkcanvas_resource{command.resource.value},
                            nkcanvas::ResourceKind::RenderTarget);
                        if (!surface_slot) {
                            valid = false;
                            storage.invalid_reason = "a composited render target was destroyed";
                            break;
                        }
                        if (options.on_dependency)
                            options.on_dependency(nkcanvas_resource{command.resource.value},
                                                  *surface_slot, options.on_dependency_user);
                        if (surface_slot->graphics_image.id) {
                            storage.frame_stage = "composite target: bind graphics image";
                            const uint64_t generation =
                                options.custom_payload_only
                                    ? 0
                                    : static_cast<uint64_t>(surface_slot->graphics_image.id);
                            valid = frame_resources.bind_graphics_image(
                                command.resource, surface_slot->graphics_image, generation);
                            if (valid && !owned_resources.bind_graphics_image(
                                             command.resource, surface_slot->graphics_image,
                                             generation))
                                storage.sealable = false;
                        } else if (surface_slot->surface) {
                            const nk_graphics_image published =
                                surface_slot->surface->retained_image();
                            if (published.id) {
                                const auto generation =
                                    static_cast<uint64_t>(surface_slot->surface->generation());
                                storage.frame_stage =
                                    "composite target: bind published surface image";
                                valid = frame_resources.bind_graphics_image(
                                    command.resource, published, generation);
                                if (valid && !owned_resources.bind_graphics_image(
                                                 command.resource, published, generation))
                                    storage.sealable = false;
                            } else {
                                storage.frame_stage = "composite target: bind live surface";
                                const std::weak_ptr<const void> owner = surface_slot->surface;
                                const uint64_t generation =
                                    options.custom_payload_only
                                        ? 0
                                        : static_cast<uint64_t>(surface_slot->surface->generation());
                                valid = frame_resources.bind_surface(
                                    command.resource, *surface_slot->surface, generation, owner);
                                if (valid && !owned_resources.bind_surface_snapshot(
                                                 command.resource, *surface_slot->surface, owner))
                                    storage.sealable = false;
                            }
                        } else if (!options.custom_payload_only) {
                            valid = false;
                        }
                        if (!valid)
                            break;
                    }
                    if (options.scale_to_device) {
                        if (command.width > 0.0f && command.height > 0.0f) {
                            command.transform =
                                device_transform(command.transform, frame_info.pixel_scale);
                        } else {
                            command.x *= frame_info.pixel_scale;
                            command.y *= frame_info.pixel_scale;
                            command.width *= frame_info.pixel_scale;
                            command.height *= frame_info.pixel_scale;
                        }
                    }
                }
                if (!valid)
                    break;
            }
            for (auto dropped = dropped_commands.rbegin(); dropped != dropped_commands.rend();
                 ++dropped)
                commands.erase(commands.begin() + static_cast<std::ptrdiff_t>(*dropped));
        };

        if (options.custom_payload_only)
            nkcanvas::visit_own_commands(pass, process_commands);
        else
            process_commands(pass.commands);
        if (!valid)
            break;
    }

    for (auto &row_pass : promoted_row_rasters)
        plan.passes.push_back(std::move(row_pass));
    plan.dependencies.insert(plan.dependencies.end(), promoted_row_dependencies.begin(),
                             promoted_row_dependencies.end());
    renderer_slot.stats.compositor.render_plan_commands += promoted_row_rasters.size();
    if (!valid)
        return text_resource_failure(NKCANVAS_ERROR_INVALID_HANDLE);

    for (auto &bind : owned_text_binds) {
        if (!bind.layout->text->prepared_glyphs_current(*bind.glyphs)) {
            auto refreshed = std::make_shared<nkcanvas::PreparedGlyphs>();
            const auto &old = *bind.glyphs;
            valid = bind.layout->text->prepare_glyphs_for_lines(
                old.first_line, old.end_line, old.origin_x, old.origin_y, old.pixel_scale,
                old.mode, *refreshed);
            if (!valid)
                break;
            tint_text_glyphs(*refreshed, bind.layout->text_color, bind.layout->text_color_ranges);
            bind.glyphs = std::move(refreshed);
            valid = frame_resources.bind_text(bind.id, *bind.glyphs, bind.content_generation);
            if (!valid)
                break;
        }
    }
    if (!valid)
        return text_resource_failure(NKCANVAS_ERROR_RENDERING);

    for (auto &bind : owned_row_binds) {
        if (!bind.layout->text->prepared_glyphs_current(*bind.glyphs)) {
            bind.glyphs = bind.layout->text->published_glyphs_for_line(
                bind.layout->text->active_layout_id(), bind.line_index, 0, 0, bind.pixel_scale,
                nkcanvas::GlyphMode::Alpha, glyph_tint_from_color(bind.layout->text_color),
                bind.layout->text_color_ranges, nkcanvas::GlyphPreparation::Rasterize, bind.window);
            if (!bind.glyphs ||
                !frame_resources.bind_text(bind.id, *bind.glyphs, bind.content_generation,
                                           frame_resources.source_identity(bind.id)))
                return NKCANVAS_ERROR_RENDERING;
        }
    }

    for (auto &bind : owned_text_binds) {
        storage.text_owners.push_back(bind.glyphs);
        if (storage.sealable &&
            !owned_resources.bind_text(bind.id, bind.glyphs, bind.content_generation,
                                       frame_resources.source_identity(bind.id)))
            storage.sealable = false;
    }
    for (auto &bind : owned_row_binds) {
        storage.row_owners.push_back(bind.glyphs);
        if (storage.sealable &&
            !owned_resources.bind_text(bind.id, bind.glyphs, bind.content_generation,
                                       frame_resources.source_identity(bind.id)))
            storage.sealable = false;
    }
    return NKCANVAS_OK;
}

} // namespace nkcanvas_api
