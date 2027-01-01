// Text engine glyphs: rasterization, glyph publication, glyph colors and atlas uploads.

#include "text_engine_internal.h"
#include "text_raster.h"

#include "skribidi/skb_attributes.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <limits>
#include <map>

namespace nkcanvas {

using namespace text_engine_detail;

namespace {

skb_rasterize_alpha_mode_t raster_mode(GlyphMode mode) {
    return mode == GlyphMode::Sdf ? SKB_RASTERIZE_ALPHA_SDF : SKB_RASTERIZE_ALPHA_MASK;
}

GlyphMode quad_mode(const skb_quad_t &quad, GlyphMode requested) {
    if (quad.flags & SKB_QUAD_IS_COLOR)
        return GlyphMode::Color;
    if (quad.flags & SKB_QUAD_IS_SDF)
        return GlyphMode::Sdf;
    return requested == GlyphMode::Color ? GlyphMode::Alpha : requested;
}

AtlasTextureFormat atlas_format(skb_image_atlas_texture_format_t format) {
    switch (format) {
    case SKB_IMAGE_ATLAS_FORMAT_R8_SDF:
        return AtlasTextureFormat::R8Sdf;
    case SKB_IMAGE_ATLAS_FORMAT_RGBA8_PREMULTIPLIED:
        return AtlasTextureFormat::Rgba8Premultiplied;
    case SKB_IMAGE_ATLAS_FORMAT_R8_MASK:
    default:
        return AtlasTextureFormat::R8Mask;
    }
}

void append_quad(const skb_quad_t &quad, PreparedGlyphs &output) {
    // Store texel coordinates so in-place atlas page growth keeps existing UVs and GPU meshes valid.
    // The glyph fragment shader normalizes by the live texture dimensions.
    const float u0 = quad.texture.x + quad.pattern.x * quad.texture.width;
    const float v0 = quad.texture.y + quad.pattern.y * quad.texture.height;
    const float u1 = u0 + quad.pattern.width * quad.texture.width;
    const float v1 = v0 + quad.pattern.height * quad.texture.height;
    const uint32_t base = static_cast<uint32_t>(output.vertices.size());
    // A color glyph keeps its own colors: its tint is only an opacity, premultiplied like its
    // texels.
    const bool color = quad.flags & SKB_QUAD_IS_COLOR;
    const uint8_t red = color ? quad.color.a : quad.color.r;
    const uint8_t green = color ? quad.color.a : quad.color.g;
    const uint8_t blue = color ? quad.color.a : quad.color.b;
    const auto vertex = [&quad, red, green, blue](float x, float y, float u, float v) {
        return GlyphVertex{x, y, u, v, red, green, blue, quad.color.a};
    };
    output.vertices.push_back(vertex(quad.geom.x, quad.geom.y, u0, v0));
    output.vertices.push_back(vertex(quad.geom.x + quad.geom.width, quad.geom.y, u1, v0));
    output.vertices.push_back(
        vertex(quad.geom.x + quad.geom.width, quad.geom.y + quad.geom.height, u1, v1));
    output.vertices.push_back(vertex(quad.geom.x, quad.geom.y + quad.geom.height, u0, v1));
    const uint32_t indices[] = {base, base + 1, base + 2, base, base + 2, base + 3};
    output.indices.insert(output.indices.end(), std::begin(indices), std::end(indices));
}

struct RenderGlyphContext {
    GlyphAtlasGroup *group = nullptr;
    skb_font_collection_t *font_collection = nullptr;
    const skb_layout_t *layout = nullptr;
    float origin_x = 0.0f;
    float origin_y = 0.0f;
    float pixel_scale = 1.0f;
    GlyphMode requested_mode = GlyphMode::Alpha;
    PreparedGlyphs *output = nullptr;
    int32_t line_start = -1;
    int32_t line_end = -1;
    const std::vector<float> *grid_positions = nullptr;
    const std::vector<float> *grid_source_positions = nullptr;
    GlyphWindow window;
    // Decorated paint runs, and per line and run what their glyphs' faces say about the line.
    const TextPaintRuns *paint = nullptr;
    const std::vector<skb_range_t> *line_ranges = nullptr;
    struct DecorationMetrics {
        float baseline = 0.0f;
        float underline = -std::numeric_limits<float>::infinity();
        float underline_size = 0.0f;
        float strikeout = 0.0f;
        float strikeout_size = 0.0f;
        int32_t faces = 0;
    };
    std::map<std::pair<int32_t, std::size_t>, DecorationMetrics> decorations{};
};

// The thickness the solid pattern is rasterized at. Marks and solid decorations are quads that
// sample its fully covered middle, so they are drawn with the glyphs, in their batches.
constexpr float kSolidPatternThickness = 4.0f;

skb_quad_t solid_pattern_quad(skb_image_atlas_t *atlas, float pixel_scale, GlyphMode mode) {
    return skb_image_atlas_get_decoration_quad(
        atlas, 0.0f, 0.0f, pixel_scale, SKB_DECORATION_LINE_UNDER, SKB_DECORATION_STYLE_SOLID,
        kSolidPatternThickness * 4.0f, 0.0f, kSolidPatternThickness, skb_rgba(255, 255, 255, 255),
        raster_mode(mode));
}

// A native Skribidi AtlasTextureId only ever grows in place, preserving all existing glyph texel
// coordinates; its content generation stays 1 for the lifetime of the page ID. True eviction or
// rebuild allocates a fresh AtlasTextureId.
constexpr uint32_t kNativeAtlasContentGeneration = 1;

// The batch a quad is drawn in: the last one when it shares its atlas page and mode.
// Caller must hold the collection atlas mutex.
GlyphBatch *batch_for_quad(RenderGlyphContext &render, const skb_quad_t &quad) {
    const GlyphMode actual_mode = quad_mode(quad, render.requested_mode);
    const GlyphAtlasGroup &shared = *render.group;
    if (quad.texture_idx >= shared.texture_ids.size())
        return nullptr;
    const AtlasTextureId atlas_id = shared.texture_ids[quad.texture_idx];
    if (!atlas_id.value)
        return nullptr;
    if (render.output->batches.empty() ||
        render.output->batches.back().atlas.value != atlas_id.value ||
        render.output->batches.back().atlas_generation != kNativeAtlasContentGeneration ||
        render.output->batches.back().mode != actual_mode) {
        render.output->batches.push_back({atlas_id, kNativeAtlasContentGeneration, actual_mode,
                                          static_cast<uint32_t>(render.output->vertices.size()), 0,
                                          static_cast<uint32_t>(render.output->indices.size()), 0});
    }
    return &render.output->batches.back();
}

// A solid rectangle in layout coordinates, as a quad over the solid pattern's middle texel.
// Caller must hold the collection atlas mutex.
bool append_solid_quad(RenderGlyphContext &render, float x, float y, float width, float height,
                       GlyphQuadKind kind, int32_t start, int32_t end) {
    if (!(width > 0.0f) || !(height > 0.0f))
        return true;
    skb_image_atlas_t *const shared_atlas = render.group->atlas;
    skb_quad_t solid = solid_pattern_quad(shared_atlas, render.pixel_scale, render.requested_mode);
    if (solid.flags & SKB_QUAD_IS_EMPTY)
        return false;
    // Skribidi marks every decoration quad as colored, but the pattern is a coverage mask on a mask
    // page: it is tinted like a glyph.
    solid.flags &= ~SKB_QUAD_IS_COLOR;
    GlyphBatch *batch = batch_for_quad(render, solid);
    const skb_image_t *atlas = skb_image_atlas_get_texture(shared_atlas, solid.texture_idx);
    if (!batch || !atlas)
        return false;
    const float u = solid.texture.x + solid.texture.width * 0.5f;
    const float v = solid.texture.y + solid.texture.height * 0.5f;
    const uint32_t base = static_cast<uint32_t>(render.output->vertices.size());
    render.output->source_ranges.push_back({base, 4, start, end, kind});
    const float left = render.origin_x + x;
    const float top = render.origin_y + y;
    for (const auto &[vx, vy] :
         {std::pair{left, top}, std::pair{left + width, top}, std::pair{left + width, top + height},
          std::pair{left, top + height}})
        render.output->vertices.push_back({vx, vy, u, v, 255, 255, 255, 255});
    const uint32_t indices[] = {base, base + 1, base + 2, base, base + 2, base + 3};
    render.output->indices.insert(render.output->indices.end(), std::begin(indices),
                                  std::end(indices));
    batch->vertex_count += 4;
    batch->index_count += 6;
    return true;
}

// The paint run holding code point `offset`, or null.
const TextPaintRun *paint_run_at(const TextPaintRuns &runs, int32_t offset, std::size_t *index) {
    auto run = std::upper_bound(
        runs.begin(), runs.end(), offset,
        [](int32_t value, const TextPaintRun &candidate) { return value < candidate.start; });
    if (run == runs.begin() || offset >= std::prev(run)->end)
        return nullptr;
    if (index)
        *index = static_cast<std::size_t>(std::prev(run) - runs.begin());
    return &*std::prev(run);
}

// Calls `piece(x, y, width, height)` for each visual piece of a code point range on one line: one
// per bidi run, or the projected cells of a grid row.
template <typename Piece>
void for_each_piece(const RenderGlyphContext &render, int32_t line, int32_t start, int32_t end,
                    Piece piece) {
    const skb_layout_line_t layout_line = skb_layout_get_line_at(render.layout, line);
    if (render.grid_positions && !render.grid_positions->empty()) {
        const auto &target = *render.grid_positions;
        if (static_cast<std::size_t>(end) < target.size())
            piece(target[start] - (render.output->origin_x - render.origin_x), layout_line.bounds.y,
                  target[end] - target[start], layout_line.bounds.height);
        return;
    }
    struct Context {
        Piece *piece;
    } context{&piece};
    // Skribidi's trailing edge of a code point is the one before it and its leading edge the one
    // after, so the last code point's leading edge ends the range on its own line.
    const skb_text_range_t range{{start, SKB_AFFINITY_TRAILING}, {end - 1, SKB_AFFINITY_LEADING}};
    skb_layout_iterate_text_range_bounds(
        render.layout, range,
        [](skb_rect2_t rect, void *data) {
            (*static_cast<Context *>(data)->piece)(rect.x, rect.y, rect.width, rect.height);
        },
        &context);
}

// The code point ranges where a line meets the paint runs with any of `flags`.
template <typename Visit>
void for_each_painted_range(const RenderGlyphContext &render, int32_t line, uint8_t flags,
                            Visit visit) {
    const skb_range_t line_range = (*render.line_ranges)[static_cast<std::size_t>(line)];
    int32_t first = line_range.start;
    int32_t last = line_range.end;
    if (render.line_start >= 0) {
        first = std::max(first, render.line_start);
        last = std::min(last, render.line_end);
    }
    const TextPaintRuns &runs = *render.paint;
    auto run = std::partition_point(runs.begin(), runs.end(), [first](const TextPaintRun &value) {
        return value.end <= first;
    });
    for (; run != runs.end() && run->start < last; ++run) {
        if (!(run->flags & flags))
            continue;
        const int32_t start = std::max(run->start, first);
        const int32_t end = std::min(run->end, last);
        if (start < end)
            visit(static_cast<std::size_t>(run - runs.begin()), *run, start, end);
    }
}

// The line a code point is on.
int32_t line_of(const std::vector<skb_range_t> &lines, int32_t offset) {
    auto line =
        std::partition_point(lines.begin(), lines.end(),
                             [offset](const skb_range_t &range) { return range.end <= offset; });
    return line == lines.end() ? -1 : static_cast<int32_t>(line - lines.begin());
}

// Lines longer than this publish only the horizontal chunks a caller asks for.
constexpr int32_t kWindowedLineCodepoints = 1024;

// Windows snap outward to multiples of this, so small scrolls reuse a snapshot.
constexpr float kGlyphWindowChunk = 1024.0f;

// Slack around a window, in font sizes, for glyphs that overhang their advance.
constexpr float kGlyphWindowSlackEm = 2.0f;

// Snaps a requested extent to whole chunks. Returns false when it is not usable.
bool quantize_glyph_window(GlyphWindow &window) {
    if (!window.bounded())
        return false;
    window.min_x = std::floor(window.min_x / kGlyphWindowChunk) * kGlyphWindowChunk;
    window.max_x = std::ceil(window.max_x / kGlyphWindowChunk) * kGlyphWindowChunk;
    if (window.max_x <= window.min_x)
        window.max_x = window.min_x + kGlyphWindowChunk;
    return true;
}

bool append_render_glyph(const skb_layout_render_glyph_t *glyph, void *context) {
    auto &render = *static_cast<RenderGlyphContext *>(context);
    if (is_line_break_glyph(render.layout, *glyph))
        return true;
    if (render.line_start >= 0 &&
        (glyph->text_range.end <= render.line_start || glyph->text_range.start >= render.line_end))
        return true;
    if (render.window.bounded()) {
        const float slack = glyph->font_size * kGlyphWindowSlackEm;
        const float x = render.origin_x + glyph->offset_x;
        if (x + glyph->advance_x + slack < render.window.min_x || x - slack > render.window.max_x)
            return true;
    }
    if (debug_glyphs()) {
        const uint32_t script = skb_script_to_iso15924_tag(glyph->script);
        std::fprintf(
            stderr, "glyph %c%c%c%c size=%.1f font=%u gid=%u range=%d..%d cp=%x offset=%.1f,%.1f\n",
            static_cast<char>(script >> 24), static_cast<char>(script >> 16),
            static_cast<char>(script >> 8), static_cast<char>(script), glyph->font_size,
            static_cast<unsigned>(glyph->font_handle), static_cast<unsigned>(glyph->glyph_id),
            glyph->text_range.start, glyph->text_range.end,
            glyph->text_range.start >= 0 &&
                    glyph->text_range.start < skb_layout_get_text_count(render.layout)
                ? skb_layout_get_text_at(render.layout, glyph->text_range.start)
                : 0u,
            glyph->offset_x, glyph->offset_y);
    }
    skb_image_atlas_t *const shared_atlas = render.group->atlas;
    skb_quad_t quad = skb_image_atlas_get_glyph_quad(
        shared_atlas, render.origin_x + glyph->offset_x, render.origin_y + glyph->offset_y,
        render.pixel_scale, render.font_collection, glyph->font_handle, glyph->glyph_id,
        glyph->font_size, glyph->color, raster_mode(render.requested_mode));
    if (quad.flags & SKB_QUAD_IS_EMPTY)
        return true;

    if (render.grid_positions && !render.grid_positions->empty()) {
        const auto start = static_cast<size_t>(glyph->text_range.start);
        const auto end = static_cast<size_t>(glyph->text_range.end);
        if (end < render.grid_positions->size() && start < end) {
            const auto &target = *render.grid_positions;
            const auto &source = *render.grid_source_positions;
            const float left = std::min(source[start], source[end]);
            const float advance = std::abs(source[end] - source[start]);
            const float width = target[end] - target[start];
            const float scale = advance > width && advance > 0 ? width / advance : 1.0f;
            const float inset = std::max(0.0f, (width - advance * scale) * 0.5f);
            quad.geom.x = render.output->origin_x + target[start] + inset +
                          (quad.geom.x - render.origin_x - left) * scale;
            quad.geom.width *= scale;
        }
    }

    GlyphBatch *batch = batch_for_quad(render, quad);
    const skb_image_t *atlas = skb_image_atlas_get_texture(shared_atlas, quad.texture_idx);
    if (!batch || !atlas)
        return false;
    render.output->source_ranges.push_back({static_cast<uint32_t>(render.output->vertices.size()),
                                            4, glyph->text_range.start, glyph->text_range.end});
    append_quad(quad, *render.output);
    batch->vertex_count += 4;
    batch->index_count += 6;
    return true;
}

// Notes what a decorated glyph's face says about its line: the underline below the lowest face's
// and the strikeout through the faces' average, each as thick as the faces' average, as Skribidi
// places decorations.
void note_decoration_face(RenderGlyphContext &render, const skb_layout_render_glyph_t &glyph) {
    std::size_t run_index = 0;
    const TextPaintRun *run = paint_run_at(*render.paint, glyph.text_range.start, &run_index);
    if (!run || !(run->flags & (TextPaintUnderline | TextPaintStrikethrough)))
        return;
    const int32_t line = line_of(*render.line_ranges, glyph.text_range.start);
    if (line < 0)
        return;
    const skb_font_metrics_t metrics =
        skb_font_get_metrics(render.font_collection, glyph.font_handle);
    auto &noted = render.decorations[{line, run_index}];
    if (noted.faces == 0)
        noted.baseline = glyph.offset_y;
    const float shift = glyph.offset_y - noted.baseline;
    noted.underline = std::max(noted.underline, shift + metrics.underline_offset * glyph.font_size);
    noted.underline_size += metrics.underline_size * glyph.font_size;
    noted.strikeout += shift + metrics.strikeout_offset * glyph.font_size;
    noted.strikeout_size += metrics.strikeout_size * glyph.font_size;
    ++noted.faces;
}

bool append_decorated_glyph(const skb_layout_render_glyph_t *glyph, void *context) {
    auto &render = *static_cast<RenderGlyphContext *>(context);
    if (!is_line_break_glyph(render.layout, *glyph) &&
        (render.line_start < 0 ||
         (glyph->text_range.end > render.line_start && glyph->text_range.start < render.line_end)))
        note_decoration_face(render, *glyph);
    return append_render_glyph(glyph, context);
}

// Shared across engines, including standalone layout and compiler engines.
AtlasTextureIdSequence atlas_texture_ids;

// Newest snapshots stay alive between frames, within a count and memory budget.
constexpr std::size_t kRetainedPublicationCount = 1024;

constexpr std::size_t kRetainedPublicationBytes = 48u * 1024u * 1024u;

// Keeps a snapshot alive and marks it newest; a snapshot over the whole budget is not kept.
void retain_publication(TextEngine::State &state, uint64_t key,
                        const std::shared_ptr<const PreparedGlyphs> &snapshot) {
    const std::size_t bytes = snapshot->vertices.size() * sizeof(GlyphVertex) +
                              snapshot->indices.size() * sizeof(uint32_t) +
                              snapshot->source_ranges.size() * sizeof(GlyphSourceRange);
    if (const auto found = state.retained_index.find(key); found != state.retained_index.end()) {
        state.retained_publication_bytes -= found->second->bytes;
        state.retained_publications.erase(found->second);
        state.retained_index.erase(found);
    }
    if (bytes > kRetainedPublicationBytes)
        return;
    state.retained_publications.push_back({key, snapshot, bytes});
    state.retained_index[key] = std::prev(state.retained_publications.end());
    state.retained_publication_bytes += bytes;
    while (state.retained_publications.size() > kRetainedPublicationCount ||
           state.retained_publication_bytes > kRetainedPublicationBytes) {
        const auto &oldest = state.retained_publications.front();
        state.retained_publication_bytes -= oldest.bytes;
        state.retained_index.erase(oldest.key);
        state.retained_publications.pop_front();
    }
}

struct AtlasStatsDelta {
    TextEngine::State &engine;
    const GlyphAtlasGroup &shared;
    skb_image_atlas_stats_t before;

    AtlasStatsDelta(TextEngine::State &engine_state, const GlyphAtlasGroup &shared_atlas)
        : engine(engine_state), shared(shared_atlas),
          before(skb_image_atlas_get_stats(shared_atlas.atlas)) {}

    ~AtlasStatsDelta() {
        const skb_image_atlas_stats_t after = skb_image_atlas_get_stats(shared.atlas);
        if (after.glyph_cache_misses >= before.glyph_cache_misses)
            engine.glyph_cache_misses += after.glyph_cache_misses - before.glyph_cache_misses;
        if (after.glyphs_rasterized >= before.glyphs_rasterized)
            engine.glyphs_rasterized += after.glyphs_rasterized - before.glyphs_rasterized;
    }

    AtlasStatsDelta(const AtlasStatsDelta &) = delete;
    AtlasStatsDelta &operator=(const AtlasStatsDelta &) = delete;
};

} // namespace

namespace text_engine_detail {

void atlas_texture_created(skb_image_atlas_t *, uint8_t texture_index, void *context) {
    auto &shared = *static_cast<GlyphAtlasGroup *>(context);
    if (shared.texture_ids.size() <= texture_index)
        shared.texture_ids.resize(static_cast<size_t>(texture_index) + 1);
    const auto id = atlas_texture_ids.allocate();
    shared.texture_ids[texture_index] = id;
    if (!id.value)
        shared.identity_exhausted = true;
}

} // namespace text_engine_detail

// A frame can legitimately draw more than the cache budget. Only reclaim groups
// untouched since the previous frame began, so a stable large scene stays hot.
static constexpr size_t kAtlasPageBudget = 8;

size_t SharedGlyphAtlas::page_count() const {
    size_t pages = 0;
    for (const auto &group : groups)
        pages += group->texture_ids.size();
    return pages;
}

void SharedGlyphAtlas::trim() {
    if (queued.use_count() > 1)
        return;
    size_t pages = page_count();
    while (pages > kAtlasPageBudget) {
        const auto oldest = std::min_element(groups.begin(), groups.end(),
            [](const auto &a, const auto &b) { return a->last_use < b->last_use; });
        if (oldest == groups.end() || (*oldest)->last_use > previous_upload)
            break;
        pages -= (*oldest)->texture_ids.size();
        groups.erase(oldest);
    }
}

bool SharedGlyphAtlas::needs_rebuild(const GlyphAtlasGroup &group) const {
    // A single band can also fill up (e.g. scrolling through CJK). Rebuild it on
    // the next preparation after it grows past budget. Allow the initial frame's
    // footprint so a large, stable scene never rebuilds on every frame.
    return group.texture_ids.size() > std::max(kAtlasPageBudget, group.first_frame_pages) &&
           group.last_use <= last_upload && queued.use_count() == 1;
}

GlyphAtlasGroup *SharedGlyphAtlas::select(float device_size, bool rasterize) {
    // Match Skribidi's size ceiling. Keep common text together, then use 8px bands.
    const int band = static_cast<int>(std::clamp(device_size, 32.0f, 256.0f)) / 8;
    auto found = std::find_if(groups.begin(), groups.end(),
                              [band](const auto &group) { return group->band == band; });
    if (rasterize && found != groups.end() && needs_rebuild(**found)) {
        groups.erase(found);
        found = groups.end();
    }
    if (found == groups.end()) {
        if (!rasterize)
            return nullptr;
        auto group = std::make_shared<GlyphAtlasGroup>(band);
        if (!group->atlas)
            return nullptr;
        groups.push_back(std::move(group));
        found = std::prev(groups.end());
    }
    (*found)->last_use = ++clock;
    return found->get();
}

std::shared_ptr<const void> TextEngine::pin_atlas() const {
    return state_->atlas ? state_->atlas->queued : nullptr;
}

bool TextEngine::prepare_glyphs(float origin_x, float origin_y, float pixel_scale, GlyphMode mode,
                                PreparedGlyphs &output, const TextPaintRuns &paint) {
    if (!valid_paint_runs(paint))
        return false;
    return prepare_glyphs_internal(state_->active_layout_id, origin_x, origin_y, pixel_scale, mode,
                                   output, -1, -1, 0.0f, 0.0f, -1, -1, GlyphPreparation::Rasterize,
                                   {}, paint);
}

bool TextEngine::prepare_glyphs_for_lines(uint32_t first, uint32_t end, float origin_x,
                                          float origin_y, float pixel_scale, GlyphMode mode,
                                          PreparedGlyphs &output, const TextPaintRuns &paint) {
    const auto *layout = active_layout(*state_);
    if (!layout || first > end || end > layout->result.lines.size() || !valid_paint_runs(paint))
        return false;
    return prepare_glyphs_internal(state_->active_layout_id, origin_x, origin_y, pixel_scale, mode,
                                   output, -1, -1, 0, 0, static_cast<int32_t>(first),
                                   static_cast<int32_t>(end), GlyphPreparation::Rasterize, {},
                                   paint);
}

std::shared_ptr<const PreparedGlyphs> TextEngine::published_glyphs_for_lines(
    TextLayoutId id, uint32_t first, uint32_t end, float origin_x, float origin_y,
    float pixel_scale, GlyphMode mode, GlyphTint tint, const TextPaintRuns &ranges) {
    const auto *layout = find_layout(*state_, id);
    if (!layout || first > end || end > layout->result.lines.size())
        return {};
    return publish_glyphs(id, static_cast<int32_t>(first), origin_x, origin_y, pixel_scale, mode,
                          tint, ranges, static_cast<int32_t>(end));
}

bool TextEngine::prepare_glyphs_for_line(uint32_t line_index, float origin_x, float origin_y,
                                         float pixel_scale, GlyphMode mode,
                                         PreparedGlyphs &output) {
    return prepare_glyphs_for_line(state_->active_layout_id, line_index, origin_x, origin_y,
                                   pixel_scale, mode, output);
}

bool TextEngine::prepare_glyphs_for_line(TextLayoutId id, uint32_t line_index, float origin_x,
                                         float origin_y, float pixel_scale, GlyphMode mode,
                                         PreparedGlyphs &output, GlyphPreparation preparation,
                                         GlyphWindow window, const TextPaintRuns &paint) {
    const auto *layout = find_layout(*state_, id);
    if (!layout || line_index >= layout->result.lines.size() ||
        line_index >= layout->line_ranges.size())
        return false;
    const auto &line = layout->result.lines[line_index];
    const auto range = layout->line_ranges[line_index];
    return prepare_glyphs_internal(
        id, origin_x, origin_y, pixel_scale, mode, output, range.start, range.end, line.bounds.x,
        line.bounds.y, static_cast<int32_t>(line_index), -1, preparation, window, paint);
}

std::shared_ptr<const PreparedGlyphs>
TextEngine::published_glyphs(TextLayoutId id, float origin_x, float origin_y, float pixel_scale,
                             GlyphMode mode, GlyphTint tint, const TextPaintRuns &ranges,
                             GlyphPreparation preparation) {
    return publish_glyphs(id, -1, origin_x, origin_y, pixel_scale, mode, tint, ranges, -1,
                          preparation);
}

std::shared_ptr<const PreparedGlyphs>
TextEngine::published_glyphs_for_line(TextLayoutId id, uint32_t line_index, float origin_x,
                                      float origin_y, float pixel_scale, GlyphMode mode,
                                      GlyphTint tint, const TextPaintRuns &ranges,
                                      GlyphPreparation preparation, GlyphWindow window) {
    return publish_glyphs(id, static_cast<int32_t>(line_index), origin_x, origin_y, pixel_scale,
                          mode, tint, ranges, -1, preparation, window);
}

std::shared_ptr<const PreparedGlyphs>
TextEngine::publish_glyphs(TextLayoutId id, int32_t line_index, float origin_x, float origin_y,
                           float pixel_scale, GlyphMode mode, GlyphTint tint,
                           const TextPaintRuns &ranges, int32_t end_line,
                           GlyphPreparation preparation, GlyphWindow window) {
    const auto *layout = find_layout(*state_, id);
    const auto raster_scale = text_raster_scale(pixel_scale);
    if (!layout || !raster_scale.key || !std::isfinite(origin_x) || !std::isfinite(origin_y))
        return {};
    // The ranges of a whole document are sorted and disjoint; a row only needs to
    // see its own, so rows check just that slice instead of every range per call.
    const bool row_request = line_index >= 0;
    if (!row_request && !valid_paint_runs(ranges))
        return {};
    pixel_scale = raster_scale.value;
    if (line_index >= 0 && end_line < 0 &&
        static_cast<std::size_t>(line_index) >= layout->result.lines.size())
        return {};

    TextScratchScope scratch(state_->temporary);
    const bool single_line = line_index >= 0 && end_line < 0 &&
                             static_cast<std::size_t>(line_index) < layout->line_revisions.size();
    // Row revisions are unique within this engine and may survive a fresh
    // Unicode layout. Keep their paint identity independent of layout IDs.
    auto key = single_line ? uint64_t{0} : static_cast<uint64_t>(id);
    const auto mix = [&key](uint64_t value) {
        key ^= value + 0x9e3779b97f4a7c15ull + (key << 6) + (key >> 2);
    };
    mix(single_line ? 1u : 0u);
    mix(single_line ? layout->line_revisions[line_index]
                    : skb_layout_get_generation(layout->layout.get()));
    mix(font_collection_generation());
    mix(layout->grid_revision);
    mix(raster_scale.key);
    mix(static_cast<uint64_t>(mode));
    // Only a very long single line is windowed; its snapshot then depends on the chunks it holds.
    const bool windowed =
        single_line &&
        layout->line_ranges[line_index].end - layout->line_ranges[line_index].start >
            kWindowedLineCodepoints &&
        quantize_glyph_window(window);
    if (!windowed)
        window = {};
    else {
        uint32_t bits = 0;
        std::memcpy(&bits, &window.min_x, sizeof(bits));
        mix(bits);
        std::memcpy(&bits, &window.max_x, sizeof(bits));
        mix(bits);
    }
    if (!single_line) {
        mix(static_cast<uint64_t>(line_index + 1));
        mix(static_cast<uint64_t>(end_line + 1));
    }
    // Origins remain unrounded in geometry, so their cache identity must too.
    const auto mix_origin = [&mix](float origin) {
        uint32_t bits = 0;
        if (origin != 0.0f) // Normalize positive and negative zero.
            std::memcpy(&bits, &origin, sizeof(bits));
        mix(bits);
    };
    mix_origin(origin_x);
    mix_origin(origin_y);
    mix(static_cast<uint64_t>(tint.red) << 24 | static_cast<uint64_t>(tint.green) << 16 |
        static_cast<uint64_t>(tint.blue) << 8 | static_cast<uint64_t>(tint.alpha));

    TextPaintRuns relevant_ranges;
    // The span a row request covers; an empty span has no rows to color or look up.
    const bool empty_span = row_request && end_line == line_index;
    skb_range_t span{0, 0};
    auto first_range = ranges.begin();
    if (row_request && !empty_span) {
        span = end_line < 0 ? layout->line_ranges[line_index]
                            : skb_range_t{layout->line_ranges[line_index].start,
                                          layout->line_ranges[end_line - 1].end};
        // Skip the ranges that end before the span starts.
        first_range = std::partition_point(
            ranges.begin(), ranges.end(),
            [&span](const TextPaintRun &candidate) { return candidate.end <= span.start; });
    }
    for (auto range_it = empty_span ? ranges.end() : first_range; range_it != ranges.end();
         ++range_it) {
        auto range = *range_it;
        if (row_request) {
            if (range.start >= span.end)
                break;
            range.start = std::max(range.start, span.start);
            range.end = std::min(range.end, span.end);
            if (range.start >= range.end)
                continue;
        }
        relevant_ranges.push_back(range);
        const int32_t color_origin = single_line ? layout->line_ranges[line_index].start : 0;
        mix(static_cast<uint64_t>(range.start - color_origin));
        mix(static_cast<uint64_t>(range.end - color_origin));
        const auto tint_bits = [](GlyphTint value) {
            return static_cast<uint64_t>(value.red) << 24 |
                   static_cast<uint64_t>(value.green) << 16 |
                   static_cast<uint64_t>(value.blue) << 8 | value.alpha;
        };
        mix(range.flags);
        mix(tint_bits(range.color));
        mix(tint_bits(range.decoration_color));
        mix(tint_bits(range.mark_color));
    }

    if (const auto found = state_->published_glyphs.find(key);
        found != state_->published_glyphs.end()) {
        if (auto cached = found->second.lock()) {
            if (single_line && cached->source_start >= 0 &&
                (cached->layout_id != id || cached->first_line != line_index ||
                 cached->source_start != layout->line_ranges[line_index].start) &&
                cached->line_revision == layout->line_revisions[line_index]) {
                const int32_t delta = layout->line_ranges[line_index].start - cached->source_start;
                auto rebased = std::make_shared<PreparedGlyphs>(*cached);
                rebased->layout_id = id;
                rebased->layout_generation = skb_layout_get_generation(layout->layout.get());
                rebased->first_line = line_index;
                rebased->end_line = line_index + 1;
                rebased->source_start += delta;
                for (auto &source : rebased->source_ranges) {
                    source.start += delta;
                    source.end += delta;
                }
                if (prepared_glyphs_current(*rebased)) {
                    state_->published_glyphs[key] = rebased;
                    retain_publication(*state_, key, rebased);
                    return rebased;
                }
            }
            if (prepared_glyphs_current(*cached)) {
                retain_publication(*state_, key, cached);
                return cached;
            }
        }
    }

    auto snapshot = std::make_shared<PreparedGlyphs>();
    if (!snapshot)
        return {};
    const bool prepared =
        end_line >= 0
            ? prepare_glyphs_internal(id, origin_x, origin_y, pixel_scale, mode, *snapshot, -1, -1,
                                      0, 0, line_index, end_line, preparation, {}, relevant_ranges)
        : line_index < 0
            ? prepare_glyphs_internal(id, origin_x, origin_y, pixel_scale, mode, *snapshot, -1, -1,
                                      0.0f, 0.0f, -1, -1, preparation, {}, relevant_ranges)
            : prepare_glyphs_for_line(id, static_cast<uint32_t>(line_index), origin_x, origin_y,
                                      pixel_scale, mode, *snapshot, preparation, window,
                                      relevant_ranges);
    if (!prepared)
        return {};

    /* Color only the newly built snapshot, before publishing it. */
    apply_paint_colors(*snapshot, tint, relevant_ranges);
    snapshot->publication_key = key;

    /* Weak entries keep live snapshots shared and let the rest expire. */
    if (state_->published_glyphs.size() >= state_->published_sweep_size) {
        for (auto entry = state_->published_glyphs.begin();
             entry != state_->published_glyphs.end();) {
            if (entry->second.expired())
                entry = state_->published_glyphs.erase(entry);
            else
                ++entry;
        }
        state_->published_sweep_size =
            std::max<std::size_t>(256, state_->published_glyphs.size() * 2);
    }
    state_->published_glyphs[key] = snapshot;
    retain_publication(*state_, key, snapshot);
    return snapshot;
}

bool TextEngine::prepare_glyphs_internal(TextLayoutId id, float origin_x, float origin_y,
                                         float pixel_scale, GlyphMode mode, PreparedGlyphs &output,
                                         int32_t line_start, int32_t line_end, float line_x,
                                         float line_y, int32_t line_index, int32_t end_line,
                                         GlyphPreparation preparation, GlyphWindow window,
                                         const TextPaintRuns &paint) {
    const auto *retained = find_layout(*state_, id);
    const auto raster_scale = text_raster_scale(pixel_scale);
    if (!retained || !raster_scale.key || !std::isfinite(origin_x) || !std::isfinite(origin_y))
        return false;
    pixel_scale = raster_scale.value;
    TextScratchScope scratch(state_->temporary);
    const uint32_t scale_key = static_cast<uint32_t>(raster_scale.key);
    if (state_->last_scale_key != scale_key) {
        state_->last_scale_key = scale_key;
        ++state_->scale_generation;
        if (!state_->scale_generation)
            ++state_->scale_generation;
    }
    output = {};
    output.origin_x = origin_x;
    output.origin_y = origin_y;
    output.pixel_scale = pixel_scale;
    output.mode = mode;
    output.layout_id = id;
    output.first_line = line_index;
    output.end_line = end_line < 0 ? line_index + 1 : end_line;
    output.layout_generation = skb_layout_get_generation(retained->layout.get());
    output.grid_revision = retained->grid_revision;
    output.line_revision =
        line_index >= 0 && end_line < 0 &&
                static_cast<std::size_t>(line_index) < retained->line_revisions.size()
            ? retained->line_revisions[line_index]
            : 0;
    if (output.line_revision)
        output.source_start = retained->line_ranges[line_index].start;
    if (!state_->atlas || !state_->atlas->valid() || !state_->font_collection ||
        !state_->font_collection->state_ || !state_->font_collection->state_->fonts)
        return false;
    SharedGlyphAtlas &shared = *state_->atlas;
    std::lock_guard<std::mutex> atlas_lock(shared.mutex);
    auto *group = shared.select(retained->options.font_size * pixel_scale,
                                preparation == GlyphPreparation::Rasterize);
    if (!group)
        return false;
    AtlasStatsDelta stats_delta(*state_, *group);
    const skb_range_t lines =
        line_index < 0 ? skb_range_t{0, skb_layout_get_lines_count(retained->layout.get())}
                       : skb_range_t{line_index, end_line < 0 ? line_index + 1 : end_line};
    if (preparation == GlyphPreparation::Rasterize)
        solid_pattern_quad(group->atlas, pixel_scale, mode);
    if (preparation == GlyphPreparation::Rasterize &&
        !skb_layout_prepare_glyphs_range(retained->layout.get(), lines, group->atlas,
                                         state_->temporary, shared.rasterizer, pixel_scale,
                                         raster_mode(mode)))
        return false;
    shared.identity_exhausted |= group->identity_exhausted;
    if (preparation == GlyphPreparation::Rasterize)
        shared.trim();
    if (debug_glyphs() && retained->options.font_size == 18.0f) {
        const int32_t count = skb_layout_get_text_count(retained->layout.get());
        std::fprintf(stderr, "text properties:");
        for (int32_t i = 0; i < count; ++i) {
            const uint32_t script = skb_script_to_iso15924_tag(
                skb_layout_get_text_property_at(retained->layout.get(), i).script);
            std::fprintf(stderr, " %x/%c%c%c%c", skb_layout_get_text_at(retained->layout.get(), i),
                         static_cast<char>(script >> 24), static_cast<char>(script >> 16),
                         static_cast<char>(script >> 8), static_cast<char>(script));
        }
        std::fprintf(stderr, "\n");
    }
    RenderGlyphContext render{group,
                              state_->font_collection->state_->fonts,
                              retained->layout.get(),
                              origin_x - line_x,
                              origin_y - line_y,
                              pixel_scale,
                              mode,
                              &output,
                              line_start,
                              line_end,
                              &retained->grid_positions,
                              &retained->grid_source_positions,
                              window,
                              &paint,
                              &retained->line_ranges};
    const bool draws_quads = paint_runs_draw_quads(paint);
    // Marks go under every glyph, decorations over them.
    if (draws_quads) {
        bool marked = true;
        for (int32_t line = lines.start; line < lines.end && marked; ++line)
            for_each_painted_range(
                render, line, TextPaintMark,
                [&](std::size_t, const TextPaintRun &, int32_t start, int32_t end) {
                    for_each_piece(
                        render, line, start, end, [&](float x, float y, float w, float h) {
                            marked = marked && append_solid_quad(render, x, y, w, h,
                                                                 GlyphQuadKind::Mark, start, end);
                        });
                });
        if (!marked)
            return false;
    }
    if (!skb_layout_iterate_render_glyphs_range(
            retained->layout.get(), lines,
            draws_quads ? append_decorated_glyph : append_render_glyph, &render))
        return false;
    if (draws_quads) {
        // A line at least a device pixel thick, on whole device pixels.
        const auto snap = [&](float value) {
            return std::round(value * pixel_scale) / pixel_scale;
        };
        const auto thick = [&](float value) {
            return std::max(1.0f, std::round(value * pixel_scale)) / pixel_scale;
        };
        bool decorated = true;
        for (int32_t line = lines.start; line < lines.end && decorated; ++line)
            for_each_painted_range(
                render, line, TextPaintUnderline | TextPaintStrikethrough,
                [&](std::size_t index, const TextPaintRun &run, int32_t start, int32_t end) {
                    const auto noted = render.decorations.find({line, index});
                    if (noted == render.decorations.end() || noted->second.faces == 0)
                        return;
                    const auto &face = noted->second;
                    const float faces = static_cast<float>(face.faces);
                    // Glyph offsets are in the layout's coordinates, as the pieces' bounds are.
                    const float baseline = face.baseline;
                    for_each_piece(render, line, start, end, [&](float x, float, float w, float) {
                        if (run.flags & TextPaintUnderline) {
                            const float size = thick(face.underline_size / faces);
                            decorated =
                                decorated &&
                                append_solid_quad(render, x, snap(baseline + face.underline), w,
                                                  size, GlyphQuadKind::Decoration, start, end);
                        }
                        if (run.flags & TextPaintStrikethrough) {
                            const float size = thick(face.strikeout_size / faces);
                            decorated = decorated &&
                                        append_solid_quad(
                                            render, x,
                                            snap(baseline + face.strikeout / faces - size * 0.5f),
                                            w, size, GlyphQuadKind::Decoration, start, end);
                        }
                    });
                });
        if (!decorated)
            return false;
    }
    if (shared.identity_exhausted)
        return false;
    state_->prepared_batch_count += output.batches.size();
    return true;
}

bool TextEngine::prepared_glyphs_current(const PreparedGlyphs &glyphs) const {
    const auto *layout = find_layout(*state_, glyphs.layout_id);
    if (!state_->atlas || !state_->atlas->valid() || !layout ||
        glyphs.grid_revision != layout->grid_revision)
        return false;
    if (glyphs.line_revision != 0) {
        if (glyphs.first_line < 0 || glyphs.end_line != glyphs.first_line + 1 ||
            static_cast<std::size_t>(glyphs.first_line) >= layout->line_revisions.size() ||
            glyphs.line_revision != layout->line_revisions[glyphs.first_line] ||
            glyphs.source_start != layout->line_ranges[glyphs.first_line].start)
            return false;
    } else if (glyphs.layout_generation != skb_layout_get_generation(layout->layout.get()))
        return false;
    SharedGlyphAtlas &shared = *state_->atlas;
    std::lock_guard<std::mutex> atlas_lock(shared.mutex);
    for (const auto &batch : glyphs.batches) {
        bool found = false;
        for (const auto &group : shared.groups) {
            for (size_t i = 0; i < group->texture_ids.size(); ++i) {
                if (group->texture_ids[i].value != batch.atlas.value)
                    continue;
                // Skribidi only bumps texture generation on in-place page expansion, which
                // preserves every existing glyph's texel coordinates. True eviction/rebuild
                // replaces the AtlasTextureId.
                if (shared.needs_rebuild(*group))
                    return false;
                group->last_use = ++shared.clock;
                found = true;
                break;
            }
            if (found)
                break;
        }
        if (!found)
            return false;
    }
    return true;
}

uint32_t TextEngine::atlas_texture_count() const {
    if (!state_->atlas || !state_->atlas->valid())
        return 0;
    std::lock_guard<std::mutex> atlas_lock(state_->atlas->mutex);
    return static_cast<uint32_t>(state_->atlas->page_count());
}

uint32_t TextEngine::scale_generation() const {
    return state_->scale_generation;
}

std::vector<AtlasUpload> TextEngine::pending_atlas_uploads() const {
    return atlas_uploads(false);
}

uint64_t TextEngine::atlas_generation_key() const {
    uint64_t key = 0;
    if (!state_->atlas || !state_->atlas->valid())
        return key;
    const SharedGlyphAtlas &shared = *state_->atlas;
    std::lock_guard<std::mutex> atlas_lock(shared.mutex);
    for (const auto &group : shared.groups) {
        const int count = skb_image_atlas_get_texture_count(group->atlas);
        for (int index = 0; index < count; ++index) {
            if (static_cast<std::size_t>(index) >= group->texture_ids.size())
                continue;
            key = key * UINT64_C(1099511628211) ^ group->texture_ids[index].value;
        }
    }
    return key;
}

bool TextEngine::prepare_glyph_atlas(TextLayoutId id, int32_t line_index, float pixel_scale,
                                     GlyphMode mode) {
    const auto *layout = find_layout(*state_, id);
    const auto raster_scale = text_raster_scale(pixel_scale);
    if (!state_->atlas || !state_->atlas->valid() || !layout || !raster_scale.key ||
        line_index < -1 ||
        (line_index >= 0 && static_cast<std::size_t>(line_index) >= layout->result.lines.size()))
        return false;
    TextScratchScope scratch(state_->temporary);
    const skb_range_t lines = line_index < 0
                                  ? skb_range_t{0, skb_layout_get_lines_count(layout->layout.get())}
                                  : skb_range_t{line_index, line_index + 1};
    SharedGlyphAtlas &shared = *state_->atlas;
    std::lock_guard<std::mutex> atlas_lock(shared.mutex);
    auto *group = shared.select(layout->options.font_size * raster_scale.value, true);
    if (!group)
        return false;
    AtlasStatsDelta stats_delta(*state_, *group);
    // Kept resident with every rasterization, so a later publication of marks and decorations
    // finds its pixels.
    solid_pattern_quad(group->atlas, raster_scale.value, mode);
    const bool prepared = skb_layout_prepare_glyphs_range(
        layout->layout.get(), lines, group->atlas, state_->temporary, shared.rasterizer,
        raster_scale.value, raster_mode(mode));
    shared.identity_exhausted |= group->identity_exhausted;
    shared.trim();
    return prepared && !shared.identity_exhausted;
}

std::vector<AtlasUpload> TextEngine::atlas_uploads(bool include_clean) const {
    std::vector<AtlasUpload> uploads;
    if (!state_->atlas || !state_->atlas->valid())
        return uploads;
    SharedGlyphAtlas &shared = *state_->atlas;
    std::lock_guard<std::mutex> atlas_lock(shared.mutex);
    for (const auto &group : shared.groups) {
        if (!group->first_frame_pages)
            group->first_frame_pages = group->texture_ids.size();
        const int count = skb_image_atlas_get_texture_count(group->atlas);
        for (int index = 0; index < count; ++index) {
            if (static_cast<std::size_t>(index) >= group->texture_ids.size())
                continue;
            const auto snapshot = skb_image_atlas_peek_texture_dirty(group->atlas, index);
            const skb_rect2i_t dirty = snapshot.dirty;
            const bool is_dirty = !skb_rect2i_is_empty(dirty);
            if (!is_dirty && !include_clean)
                continue;
            const AtlasTextureId texture = group->texture_ids[index];
            if (!snapshot.pixels || !texture.value)
                continue;
            const uint8_t bytes_per_pixel =
                snapshot.format == SKB_IMAGE_ATLAS_FORMAT_RGBA8_PREMULTIPLIED ? 4 : 1;
            uploads.push_back({texture, static_cast<uint8_t>(index), atlas_format(snapshot.format),
                               bytes_per_pixel, snapshot.width, snapshot.height, snapshot.stride_bytes,
                               is_dirty ? dirty.x : 0, is_dirty ? dirty.y : 0,
                               is_dirty ? dirty.width : snapshot.width,
                               is_dirty ? dirty.height : snapshot.height, snapshot.pixels, is_dirty,
                               kNativeAtlasContentGeneration, snapshot.epoch, group});
        }
    }
    // Several engines in one submission can upload the same collection.
    if (shared.last_upload != shared.clock) {
        shared.previous_upload = shared.last_upload;
        shared.last_upload = shared.clock;
    }
    return uploads;
}

bool TextEngine::acknowledge_atlas_upload(AtlasTextureId texture, uint64_t dirty_epoch) {
    if (!state_->atlas || !state_->atlas->valid() || !texture.value || !dirty_epoch)
        return false;
    const SharedGlyphAtlas &shared = *state_->atlas;
    std::lock_guard<std::mutex> atlas_lock(shared.mutex);
    for (const auto &group : shared.groups) {
        const int count = skb_image_atlas_get_texture_count(group->atlas);
        for (int index = 0; index < count; ++index) {
            if (static_cast<std::size_t>(index) >= group->texture_ids.size() ||
                group->texture_ids[index].value != texture.value)
                continue;
            return skb_image_atlas_ack_texture_dirty(group->atlas, index, dirty_epoch);
        }
    }
    return false;
}

} // namespace nkcanvas
