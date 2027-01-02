#ifndef NATIVEKIT_CANVAS_TEXT_ENGINE_H
#define NATIVEKIT_CANVAS_TEXT_ENGINE_H

#include <cstdint>
#include <cstddef>
#include <cmath>
#include <limits>
#include <memory>
#include <string>
#include <vector>
#include <utility>

#include "canvas_internal_api.h"
#include "prepare/text_types.h"
#include "atlas_texture_id.h"

namespace nkcanvas {

/** PreparedAtlas requires a matching prepare_glyph_atlas call before publication. */
enum class GlyphPreparation { Rasterize, PreparedAtlas };

/**
 * Horizontal extent, in the coordinates of the published geometry, that a line's glyphs must cover.
 * Only very long lines honor it: their snapshot holds the glyphs of the chunks overlapping the
 * extent instead of every glyph of the line. Shorter lines ignore it and publish whole.
 */
struct GlyphWindow {
    float min_x = -std::numeric_limits<float>::infinity();
    float max_x = std::numeric_limits<float>::infinity();
    bool bounded() const { return std::isfinite(min_x) && std::isfinite(max_x) && min_x <= max_x; }
};

enum class GlyphMode : uint8_t {
    Alpha = 1,
    Sdf,
    Color,
};

enum class AtlasTextureFormat : uint8_t {
    R8Mask = 0,
    R8Sdf,
    Rgba8Premultiplied,
};

struct TextLayoutOptions {
    bool operator==(const TextLayoutOptions &) const = default;
    float font_size = 16.0f;
    float letter_spacing = 0.0f;
    float line_height = 0.0f;
    uint32_t tab_width = 0;
    uint16_t font_weight = 400;
    FontStyle font_style = FontStyle::Normal;
    FontFamily family = FontFamily::Default;
    TextWrapMode wrap = TextWrapMode::WordCharacter;
    TextAlignment alignment = TextAlignment::Start;
    TextDirection direction = TextDirection::Auto;
    float first_line_indent = 0.0f;
};

/**
 * A half-open code point range of a text shaped with its own face, size and spacing. A text's runs
 * cover it in order; the paragraph's line height, wrap, alignment, direction and tab width apply to
 * all of them.
 */
struct TextShapingRun {
    bool operator==(const TextShapingRun &) const = default;
    int32_t start = 0;
    int32_t end = 0;
    float font_size = 16.0f;
    float letter_spacing = 0.0f;
    uint16_t font_weight = 400;
    FontStyle font_style = FontStyle::Normal;
    FontFamily family = FontFamily::Default;
    /**
     * For an inline object, the box it takes in the line, both positive; zero for text. An object
     * covers one code point, the object replacement character, and sits centred on the text beside
     * it; nothing is drawn for it, its owner draws into the box the layout reports for its code
     * point.
     */
    float object_width = 0.0f;
    float object_height = 0.0f;

    bool is_object() const { return object_width > 0.0f; }
};

/** A text's shaping runs; none for a text shaped by its options alone. */
using TextShapingRuns = std::vector<TextShapingRun>;

/**
 * Checks `runs` against a text of `text_count` code points and puts them in their one form: equal
 * text neighbours merged, and a single text run folded into `options`, leaving no runs, so a text
 * of one style is laid out, cached and edited as one shaped by its options. False for runs that are
 * not nonempty, in order and covering the text, that hold an invalid size, spacing or weight, or
 * for an object run that does not cover exactly one code point or has no finite size.
 */
bool normalize_shaping_runs(int32_t text_count, TextLayoutOptions &options, TextShapingRuns &runs);

/** The number of code points in a NUL-terminated UTF-8 text. */
int32_t utf8_codepoint_count(const char *text);

struct GlyphVertex {
    float x;
    float y;
    float u;
    float v;
    uint8_t red;
    uint8_t green;
    uint8_t blue;
    uint8_t alpha;
};

struct GlyphBatch {
    AtlasTextureId atlas;
    uint32_t atlas_generation = 0;
    GlyphMode mode = GlyphMode::Alpha;
    uint32_t first_vertex = 0;
    uint32_t vertex_count = 0;
    uint32_t first_index = 0;
    uint32_t index_count = 0;
};

/** What a rendered quad draws: a glyph, or a paint run's mark under the glyphs or decoration over
 * them. */
enum class GlyphQuadKind : uint8_t { Glyph, Mark, Decoration };

/** Logical codepoint range represented by one rendered quad. */
struct GlyphSourceRange {
    uint32_t first_vertex = 0;
    uint32_t vertex_count = 0;
    int32_t start = 0;
    int32_t end = 0;
    GlyphQuadKind kind = GlyphQuadKind::Glyph;
};

struct PreparedGlyphs {
    // Positions and origins are in layout units; UVs address atlas texels.
    // pixel_scale is the canonical rasterization scale, not a baked transform.
    std::vector<GlyphVertex> vertices;
    std::vector<uint32_t> indices;
    std::vector<GlyphBatch> batches;
    std::vector<GlyphSourceRange> source_ranges;
    float origin_x = 0.0f;
    float origin_y = 0.0f;
    float pixel_scale = 1.0f;
    GlyphMode mode = GlyphMode::Alpha;
    TextLayoutId layout_id = 0;
    uint64_t layout_generation = 0;
    uint64_t grid_revision = 0;
    uint64_t line_revision = 0;
    uint64_t publication_key = 0;
    int32_t source_start = -1;
    int32_t first_line = -1;
    int32_t end_line = -1;
};

/** Opaque white is the default foreground color. */
struct GlyphTint {
    bool operator==(const GlyphTint &) const = default;
    uint8_t red = 255;
    uint8_t green = 255;
    uint8_t blue = 255;
    uint8_t alpha = 255;
};

/** What a paint run draws, as bits of TextPaintRun::flags. */
enum TextPaintFlag : uint8_t {
    /** Its glyphs take `color` instead of the text's color. */
    TextPaintColor = 1,
    TextPaintUnderline = 2,
    TextPaintStrikethrough = 4,
    /** A solid mark of `mark_color` behind its glyphs, the height of the line. */
    TextPaintMark = 8,
    /** Its decorations take `decoration_color` instead of its glyphs' color. */
    TextPaintDecorationColor = 16,
};

/**
 * A half-open code point range painted over shaped glyphs. A text's paint runs are sorted,
 * disjoint and nonempty; a cluster takes the run at its first code point. Changing them never
 * shapes the text again: colors recolor prepared glyphs, and marks and decorations are quads
 * prepared with them.
 */
struct TextPaintRun {
    bool operator==(const TextPaintRun &) const = default;
    int32_t start = 0;
    int32_t end = 0;
    uint8_t flags = 0;
    GlyphTint color{};
    GlyphTint decoration_color{};
    GlyphTint mark_color{};
};

using TextPaintRuns = std::vector<TextPaintRun>;

NKCANVAS_INTERNAL_API bool valid_paint_runs(const TextPaintRuns &runs);
/** Whether a run starts or ends inside [start, end). */
bool paint_runs_split(const TextPaintRuns &runs, int32_t start, int32_t end);
/** Whether any run draws a mark or a decoration, which glyph preparation adds as quads. */
bool paint_runs_draw_quads(const TextPaintRuns &runs);
/** Whether a glyph quad reaches past the start or end of a run, so that no one color is right for
 * it and the text must be prepared again for the runs. */
NKCANVAS_INTERNAL_API bool paint_runs_cut_glyphs(const PreparedGlyphs &glyphs,
                                                 const TextPaintRuns &runs);
/** Recolors geometry in place without shaping or rasterization. */
void apply_paint_colors(PreparedGlyphs &glyphs, GlyphTint base, const TextPaintRuns &runs);

struct TextPosition {
    int32_t offset = 0;
    uint8_t affinity = 0;
};

struct TextRange {
    int32_t start = 0;
    int32_t end = 0;
};

struct TextCaret {
    float x = 0.0f;
    float y = 0.0f;
    float ascender = 0.0f;
    float descender = 0.0f;
    float slope = 0.0f;
    uint8_t direction = 0;
};

struct TextRect {
    float x = 0.0f;
    float y = 0.0f;
    float width = 0.0f;
    float height = 0.0f;
};

struct TextIntrinsicMetrics {
    TextRect bounds{};
    /** Final insertion x, including trailing whitespace (single-line measurements). */
    float advance_x = 0.0f;
    float baseline = 0.0f;
    bool has_baseline = false;
};

struct TextLayoutLine {
    std::size_t text_offset = 0;
    std::size_t text_length = 0;
    TextRect bounds{};
};

struct TextLayoutResult {
    TextLayoutId id = 0;
    TextRect bounds{};
    float baseline = 0.0f;
    bool has_baseline = false;
    std::vector<TextLayoutLine> lines;
};

struct AtlasUpload {
    AtlasTextureId texture;
    uint8_t texture_index = 0;
    AtlasTextureFormat format = AtlasTextureFormat::R8Mask;
    uint8_t bytes_per_pixel = 0;
    int32_t texture_width = 0;
    int32_t texture_height = 0;
    int32_t row_pitch = 0;
    int32_t x = 0;
    int32_t y = 0;
    int32_t width = 0;
    int32_t height = 0;
    const uint8_t *pixels = nullptr;
    bool dirty = false;
    uint32_t generation = 0;
    uint64_t dirty_epoch = 0;
    // Tracks source lifetime for renderer cache retirement; holds the source group through upload.
    std::shared_ptr<const void> owner;
};

struct TextEngineStats {
    uint64_t scratch_allocated_bytes = 0;
    uint64_t scratch_used_bytes = 0;
    uint64_t glyph_cache_misses = 0;
    uint64_t glyphs_rasterized = 0;
    uint64_t prepared_batch_count = 0;
    uint64_t text_layout_cache_hits = 0;
    uint64_t text_layout_cache_misses = 0;
    /** Misses laid out again from a cached layout's shaping (skb_layout_create_reflowed) instead of
     * shaped. */
    uint64_t text_layout_reflows = 0;
    uint64_t incremental_ascii_edits = 0;
    uint64_t edit_layout_fallbacks = 0;
    uint64_t atlas_pages = 0;
    uint64_t atlas_bytes = 0;
    uint32_t scale_generation = 0;
};

class NKCANVAS_INTERNAL_API FontCollection {
  public:
    FontCollection();
    ~FontCollection();
    FontCollection(const FontCollection &) = delete;
    FontCollection &operator=(const FontCollection &) = delete;

    bool valid() const;
    bool add_font(const char *path, FontFamily family = FontFamily::Default);
    bool add_font_from_shared_data(const char *name,
                                   const std::shared_ptr<std::vector<uint8_t>> &data,
                                   FontFamily family = FontFamily::Default);
    bool add_system_fallbacks();
    uint64_t generation() const;
    uint32_t font_load_count() const;

  private:
    struct State;
    State *state_ = nullptr;
    friend class TextEngine;
};

/** Whether an engine's layouts can change once made: editing text in place and setting grid
 * positions change them. */
enum class TextLayoutMutability : uint8_t {
    Editable,
    /** Each layout keeps what it was made with until it is dropped, so glyphs prepared from it stay
       current while the atlas does; edits are refused. */
    Immutable,
};

class NKCANVAS_INTERNAL_API TextEngine {
  public:
    TextEngine();
    explicit TextEngine(std::shared_ptr<FontCollection> fonts,
                        TextLayoutMutability mutability = TextLayoutMutability::Editable);
    ~TextEngine();
    TextEngine(const TextEngine &) = delete;
    TextEngine &operator=(const TextEngine &) = delete;

    bool valid() const;
    bool resource_limited() const;
    TextLayoutMutability layout_mutability() const;
    /** Changes when atlas pages are created, rebuilt or evicted (in-place growth preserves texel
     * UVs and leaves this key unchanged). */
    uint64_t atlas_generation_key() const;
    /** Rasterize a layout, or one line, without publishing geometry or UVs. */
    bool prepare_glyph_atlas(TextLayoutId id, int32_t line_index, float pixel_scale,
                             GlyphMode mode);
    bool add_font(const char *path, FontFamily family = FontFamily::Default);
    bool add_font_from_data(const char *name, const void *data, std::size_t bytes,
                            FontFamily family = FontFamily::Default);
    bool add_font_from_shared_data(const char *name,
                                   const std::shared_ptr<std::vector<uint8_t>> &data,
                                   FontFamily family = FontFamily::Default);
    bool add_system_fallbacks();
    bool measure_intrinsic_utf8(const char *text, const TextLayoutOptions &options,
                                TextIntrinsicMetrics *result);
    bool measure_intrinsic_utf8(const char *text, const TextLayoutOptions &options,
                                const TextShapingRuns &runs, TextIntrinsicMetrics *result);
    bool layout_utf8(const char *text, float width, float font_size);
    bool layout_utf8(const char *text, float width, const TextLayoutOptions &options);
    bool layout_utf8(const char *text, float width, const TextLayoutOptions &options,
                     TextLayoutResult *result);
    /** Lays a text out from its shaping runs; a layout with more than one run cannot be edited. */
    bool layout_utf8(const char *text, float width, const TextLayoutOptions &options,
                     const TextShapingRuns &runs, TextLayoutResult *result);
    /** Replaces a codepoint range in the active layout, retaining its style and width. */
    bool edit_utf8(int32_t start, int32_t end, const char *replacement, TextLayoutResult *result);
    /**
     * Keeps the layout `id` while it is held. Holds are counted, so a layout two holders share
     * stays until both release it. A layout no one holds is kept, most recently used last, until
     * `trim_layout_cache` drops it.
     */
    /**
     * Makes `id` the layout that queries, edits and preparation without an id act on; 0 for none.
     * A caller sharing an engine activates its own layout before each such call.
     */
    void activate_layout(TextLayoutId id);
    /**
     * With private holds, a held layout is only reused for a request made while it is active, so
     * holders editing or re-placing their layouts never change each other's. Off by default.
     */
    void set_private_holds(bool enabled);
    void retain_layout(TextLayoutId id);
    void release_layout(TextLayoutId id);
    /**
     * Drops the layouts no one holds that were made with fonts no longer current, then the least
     * recently used of the rest beyond `max_unheld`; the active layout, which queries read, stays.
     * Costs what it drops, and a pass over the unheld layouts when the fonts changed.
     */
    void trim_layout_cache(std::size_t max_unheld);
    bool has_layout(TextLayoutId id) const;
    bool prepare_glyphs(float origin_x, float origin_y, float pixel_scale, GlyphMode mode,
                        PreparedGlyphs &output, const TextPaintRuns &paint = {});
    /** Conservative visual-line range intersecting local vertical bounds. */
    std::pair<uint32_t, uint32_t> visible_lines(float min_y, float max_y) const;
    TextRect line_bounds(uint32_t index) const;
    /** Logical line rectangles intersecting a codepoint and vertical range. */
    std::vector<TextRect> line_rects(int32_t start, int32_t end, float min_y, float max_y) const;
    bool prepare_glyphs_for_lines(uint32_t first, uint32_t end, float origin_x, float origin_y,
                                  float pixel_scale, GlyphMode mode, PreparedGlyphs &output,
                                  const TextPaintRuns &paint = {});
    std::shared_ptr<const PreparedGlyphs>
    published_glyphs_for_lines(TextLayoutId id, uint32_t first, uint32_t end, float origin_x,
                               float origin_y, float pixel_scale, GlyphMode mode,
                               GlyphTint tint = {}, const TextPaintRuns &paint = {});
    bool prepare_glyphs_for_line(uint32_t line_index, float origin_x, float origin_y,
                                 float pixel_scale, GlyphMode mode, PreparedGlyphs &output);
    bool prepare_glyphs_for_line(TextLayoutId id, uint32_t line_index, float origin_x,
                                 float origin_y, float pixel_scale, GlyphMode mode,
                                 PreparedGlyphs &output,
                                 GlyphPreparation preparation = GlyphPreparation::Rasterize,
                                 GlyphWindow window = {}, const TextPaintRuns &paint = {});
    /**
     * Returns an immutable glyph snapshot for one layout or one of its lines.
     *
     * Snapshots are shared: repeated requests with the same layout or row revision,
     * geometry, scale, mode and colors return the same object, and a snapshot stays
     * valid after later preparation passes. That makes them safe to bind into an
     * owned resource set that outlives the frame that produced it, without
     * copying glyph buffers. Returns null for an unknown layout, an out-of-range
     * line, or a non-positive scale.
     */
    std::shared_ptr<const PreparedGlyphs>
    published_glyphs(TextLayoutId id, float origin_x, float origin_y, float pixel_scale,
                     GlyphMode mode, GlyphTint tint = {}, const TextPaintRuns &paint = {},
                     GlyphPreparation preparation = GlyphPreparation::Rasterize);
    std::shared_ptr<const PreparedGlyphs> published_glyphs_for_line(
        TextLayoutId id, uint32_t line_index, float origin_x, float origin_y, float pixel_scale,
        GlyphMode mode, GlyphTint tint = {}, const TextPaintRuns &paint = {},
        GlyphPreparation preparation = GlyphPreparation::Rasterize, GlyphWindow window = {});
    bool prepared_glyphs_current(const PreparedGlyphs &glyphs) const;
    /** Optional physical x positions for every codepoint boundary of a single row. */
    bool set_grid_positions(const std::vector<float> &positions, bool *changed = nullptr);
    int32_t text_count() const;
    TextRect bounds() const;
    TextPosition hit_test(float x, float y) const;
    int32_t offset_from_position(TextPosition position) const;
    TextCaret caret(TextPosition position) const;
    void set_code_word_boundaries(bool enabled);
    TextPosition word_start(TextPosition position) const;
    TextPosition word_end(TextPosition position) const;
    int32_t next_grapheme(int32_t offset) const;
    int32_t previous_grapheme(int32_t offset) const;
    int32_t align_grapheme(int32_t offset) const;
    TextRange word_range_at(int32_t offset) const;
    TextRange line_range_at(int32_t offset) const;
    int32_t move_word(int32_t offset, int32_t direction, bool mac_style) const;
    int32_t move_paragraph(int32_t offset, int32_t direction, bool mac_style) const;
    std::vector<TextRect> selection_rects(TextPosition start, TextPosition end) const;
    /**
     * The box of the inline object at code point `offset` in the active layout, where it sits in
     * its line; false where no object is shown there, as for text or an object a truncated line
     * cuts.
     */
    bool object_rect(int32_t offset, TextRect &out) const;
    uint64_t font_collection_generation() const;
    uint64_t layout_generation() const;
    /** Identifier of the layout that prepare_glyphs() prepares; zero when none is active. */
    TextLayoutId active_layout_id() const;
    uint32_t layout_build_count() const;
    // A queued frame must still be able to upload its pages when the worker runs.
    std::shared_ptr<const void> pin_atlas() const;
    uint32_t atlas_texture_count() const;
    uint32_t scale_generation() const;
    TextEngineStats stats() const;
    std::vector<AtlasUpload> pending_atlas_uploads() const;
    std::vector<AtlasUpload> atlas_uploads(bool include_clean) const;
    bool acknowledge_atlas_upload(AtlasTextureId texture, uint64_t dirty_epoch);

    struct State;

  private:
    std::shared_ptr<const PreparedGlyphs> publish_glyphs(
        TextLayoutId id, int32_t line_index, float origin_x, float origin_y, float pixel_scale,
        GlyphMode mode, GlyphTint tint, const TextPaintRuns &paint, int32_t end_line = -1,
        GlyphPreparation preparation = GlyphPreparation::Rasterize, GlyphWindow window = {});
    bool prepare_glyphs_internal(TextLayoutId id, float origin_x, float origin_y, float pixel_scale,
                                 GlyphMode mode, PreparedGlyphs &output, int32_t line_start,
                                 int32_t line_end, float line_x, float line_y,
                                 int32_t line_index = -1, int32_t end_line = -1,
                                 GlyphPreparation preparation = GlyphPreparation::Rasterize,
                                 GlyphWindow window = {}, const TextPaintRuns &paint = {});

    State *state_ = nullptr;
};

} // namespace nkcanvas

#endif
