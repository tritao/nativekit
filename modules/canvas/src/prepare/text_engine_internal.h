#pragma once

// Private to the text engine's translation units: the font collection and engine state, and the
// helpers each part of the engine reads retained layouts through.

#include "text_engine.h"

#include "skribidi/skb_font_collection.h"
#include "skribidi/skb_image_atlas.h"
#include "skribidi/skb_layout.h"
#include "skribidi/skb_rasterizer.h"

#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <list>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace nkcanvas {

struct SystemFontFallbackState {
    std::unordered_map<std::string, skb_font_handle_t> fonts;
    std::unordered_map<uint64_t, skb_font_handle_t> codepoints;
};

// Skribidi owns the packer and all textures as a unit. Group nearby device sizes so
// zoom churn can retire whole units without discarding ordinary shared UI glyphs.
struct GlyphAtlasGroup {
    explicit GlyphAtlasGroup(int size_band);
    ~GlyphAtlasGroup();
    GlyphAtlasGroup(const GlyphAtlasGroup &) = delete;
    GlyphAtlasGroup &operator=(const GlyphAtlasGroup &) = delete;

    int band;
    skb_image_atlas_t *atlas = nullptr;
    std::vector<AtlasTextureId> texture_ids;
    uint64_t last_use = 0;
    size_t first_frame_pages = 0;
    bool identity_exhausted = false;
};

struct SharedGlyphAtlas {
    // All group access, including recency updates and retirement, holds this mutex.
    mutable std::mutex mutex;
    skb_rasterizer_t *rasterizer = nullptr;
    std::vector<std::shared_ptr<GlyphAtlasGroup>> groups;
    uint64_t clock = 0;
    uint64_t previous_upload = 0;
    uint64_t last_upload = 0;
    std::shared_ptr<const void> queued = std::make_shared<int>(0);
    bool identity_exhausted = false;

    bool needs_rebuild(const GlyphAtlasGroup &group) const;
    GlyphAtlasGroup *select(float device_size, bool rasterize);
    void trim();
    size_t page_count() const;

    SharedGlyphAtlas();
    ~SharedGlyphAtlas();
    SharedGlyphAtlas(const SharedGlyphAtlas &) = delete;
    SharedGlyphAtlas &operator=(const SharedGlyphAtlas &) = delete;

    bool valid() const { return rasterizer != nullptr; }
};

struct FontCollection::State {
    skb_font_collection_t *fonts = nullptr;
    std::shared_ptr<SharedGlyphAtlas> atlas;
    SystemFontFallbackState system_fonts;
    std::vector<std::shared_ptr<std::vector<uint8_t>>> font_data;
    uint32_t font_load_count = 0;
};

struct TextEngine::State {
    bool code_word_boundaries = false;
    bool private_holds = false;
    struct RetainedLayout {
        // Read-only generations can be retained by indexed pieces without
        // later edits mutating or freeing their native data.
        std::shared_ptr<const skb_layout_t> layout;
        std::string text;
        float width = 0.0f;
        TextLayoutOptions options{};
        // In their one form (normalize_shaping_runs): empty for text of one style.
        TextShapingRuns runs;
        uint64_t font_generation = 0;
        uint64_t last_used = 0;
        /* How many hold it; while none does, where it stands among the unheld layouts. */
        uint32_t holds = 0;
        std::list<TextLayoutId>::iterator unheld_at{};
        TextLayoutResult result{};
        // Start-aligned LTR text with no soft breaks and no tab stops has the same glyph positions
        // at every width its lines fit, in every wrap mode: line breaking ignores trailing
        // whitespace, so no line can break there.
        bool fits_any_width = false;
        float widest_line = 0.0f;
        // The width and wrap mode the native layout was built with; an edit relays lines out with
        // them.
        float native_width = 0.0f;
        TextWrapMode native_wrap = TextWrapMode::WordCharacter;

        // Places a layout that fits any width at `width` in `wrap` mode: only the bounds width
        // differs from a fresh layout's, which is the available width when wrapping and the widest
        // line otherwise.
        void place(float placed_width, TextWrapMode wrap) {
            width = placed_width;
            options.wrap = wrap;
            result.bounds.x = 0.0f;
            result.bounds.width = wrap == TextWrapMode::None ? widest_line : placed_width;
        }
        std::vector<skb_range_t> line_ranges;
        std::vector<uint64_t> line_revisions;
        std::vector<float> prefix_bottoms;
        std::vector<float> suffix_tops;
        std::vector<float> grid_positions;
        std::vector<float> grid_source_positions;
        uint64_t grid_revision = 0;
    };

    std::shared_ptr<FontCollection> font_collection;
    std::shared_ptr<SharedGlyphAtlas> atlas;
    skb_temp_alloc_t *temporary = nullptr;
    uint64_t glyph_cache_misses = 0;
    uint64_t glyphs_rasterized = 0;
    TextLayoutId next_layout_id = 1;
    TextLayoutId active_layout_id = 0;
    uint64_t layout_use_sequence = 0;
    uint64_t line_revision_sequence = 0;
    std::unordered_map<TextLayoutId, std::unique_ptr<RetainedLayout>> layouts;
    /* The layouts no one holds, least recently used first: what a trim drops from. */
    std::list<TextLayoutId> unheld;
    /* The fonts the last trim dropped older layouts for. */
    uint64_t trimmed_font_generation = 0;
    TextLayoutMutability mutability = TextLayoutMutability::Editable;

    /* Marks `layout` used now: an unheld one moves to the end of the unheld layouts. */
    void touch(RetainedLayout &layout) {
        layout.last_used = ++layout_use_sequence;
        if (!layout.holds)
            unheld.splice(unheld.end(), unheld, layout.unheld_at);
    }
    void drop(TextLayoutId id) {
        const auto found = layouts.find(id);
        if (found == layouts.end())
            return;
        unindex_layout(id, *found->second);
        layouts.erase(found);
    }
    // The cached layouts by their text, styles and fonts, so a lookup compares a few candidates
    // instead of every layout.
    std::unordered_multimap<uint64_t, TextLayoutId> layout_index;

    // Wrap mode and alignment are left out: they only place lines, and a lookup compares them per
    // candidate.
    static uint64_t layout_key(std::string_view text, const TextLayoutOptions &options,
                               const TextShapingRuns &runs, uint64_t font_generation) {
        uint64_t hash = 1469598103934665603ull;
        const auto mix = [&](const void *data, std::size_t size) {
            const auto *bytes = static_cast<const unsigned char *>(data);
            for (std::size_t index = 0; index < size; ++index) {
                hash ^= bytes[index];
                hash *= 1099511628211ull;
            }
        };
        mix(text.data(), text.size());
        mix(&options.font_size, sizeof(options.font_size));
        mix(&options.letter_spacing, sizeof(options.letter_spacing));
        mix(&options.line_height, sizeof(options.line_height));
        mix(&options.tab_width, sizeof(options.tab_width));
        mix(&options.family, sizeof(options.family));
        mix(&options.font_weight, sizeof(options.font_weight));
        mix(&options.font_style, sizeof(options.font_style));
        mix(&options.direction, sizeof(options.direction));
        mix(&options.first_line_indent, sizeof(options.first_line_indent));
        for (const TextShapingRun &run : runs) {
            mix(&run.start, sizeof(run.start));
            mix(&run.end, sizeof(run.end));
            mix(&run.font_size, sizeof(run.font_size));
            mix(&run.letter_spacing, sizeof(run.letter_spacing));
            mix(&run.font_weight, sizeof(run.font_weight));
            mix(&run.font_style, sizeof(run.font_style));
            mix(&run.family, sizeof(run.family));
            mix(&run.object_width, sizeof(run.object_width));
            mix(&run.object_height, sizeof(run.object_height));
        }
        mix(&font_generation, sizeof(font_generation));
        return hash;
    }

    void index_layout(TextLayoutId id, const RetainedLayout &layout) {
        layout_index.emplace(
            layout_key(layout.text, layout.options, layout.runs, layout.font_generation), id);
    }

    void unindex_layout(TextLayoutId id, const RetainedLayout &layout) {
        auto [first, last] = layout_index.equal_range(
            layout_key(layout.text, layout.options, layout.runs, layout.font_generation));
        for (auto entry = first; entry != last; ++entry)
            if (entry->second == id) {
                layout_index.erase(entry);
                return;
            }
    }
    // Intrinsic (unwrapped) measurements by text and style. Layout asks for every text node on
    // every frame, and shaping a paragraph to answer is most of the cost of a layout in which
    // nothing changed. Invalidated with the fonts.
    std::unordered_map<std::string, TextIntrinsicMetrics> intrinsic_cache;
    uint64_t intrinsic_cache_generation = 0;
    uint32_t layout_builds = 0;
    uint64_t prepared_batch_count = 0;
    uint64_t layout_cache_hits = 0;
    uint64_t layout_cache_misses = 0;
    uint64_t layout_reflows = 0;
    uint64_t incremental_ascii_edits = 0;
    uint64_t edit_layout_fallbacks = 0;
    uint32_t last_scale_key = 0;
    uint32_t scale_generation = 0;
    std::unordered_map<uint64_t, std::weak_ptr<const PreparedGlyphs>> published_glyphs;
    // The map above is weak, so a row nobody holds is rebuilt on its next request, which for
    // the rows of a viewport is every frame. This keeps the most recent snapshots alive.
    struct RetainedPublication {
        uint64_t key = 0;
        std::shared_ptr<const PreparedGlyphs> glyphs;
        std::size_t bytes = 0;
    };
    std::list<RetainedPublication> retained_publications;
    std::unordered_map<uint64_t, std::list<RetainedPublication>::iterator> retained_index;
    std::size_t retained_publication_bytes = 0;
    // The weak map is swept when it reaches this size, which then grows with the live entries.
    std::size_t published_sweep_size = 256;
    // The public buffer API asks for size and contents separately. Retain one
    // bounded query so neither that pair nor repeated paints rewalks the text.
    TextLayoutId selection_layout_id = 0;
    uint64_t selection_layout_generation = 0;
    TextPosition selection_start{}, selection_end{};
    std::vector<TextRect> selection_rectangles;
};

namespace text_engine_detail {

// Native layouts own their data. Scratch allocations are valid only for one
// operation, including early returns and nested fallback shaping.
class TextScratchScope {
  public:
    explicit TextScratchScope(skb_temp_alloc_t *allocator)
        : allocator_(allocator), mark_(skb_temp_alloc_save(allocator)) {}
    ~TextScratchScope() { skb_temp_alloc_restore(allocator_, mark_); }
    TextScratchScope(const TextScratchScope &) = delete;
    TextScratchScope &operator=(const TextScratchScope &) = delete;

  private:
    skb_temp_alloc_t *allocator_;
    skb_temp_alloc_mark_t mark_;
};

inline TextEngine::State::RetainedLayout *find_layout(TextEngine::State &state, TextLayoutId id) {
    const auto found = state.layouts.find(id);
    return found == state.layouts.end() ? nullptr : found->second.get();
}

inline const TextEngine::State::RetainedLayout *find_layout(const TextEngine::State &state,
                                                            TextLayoutId id) {
    const auto found = state.layouts.find(id);
    return found == state.layouts.end() ? nullptr : found->second.get();
}

inline TextEngine::State::RetainedLayout *active_layout(TextEngine::State &state) {
    return find_layout(state, state.active_layout_id);
}

inline const TextEngine::State::RetainedLayout *active_layout(const TextEngine::State &state) {
    return find_layout(state, state.active_layout_id);
}

/* Read once: append_render_glyph asks for every glyph it paints, and the CRT's getenv takes a lock
 * and scans the whole environment each time. Read per glyph it was over a quarter of the editor's
 * frame time on Windows. */
inline bool debug_glyphs() {
    static const bool enabled = std::getenv("NKCANVAS_DEBUG_GLYPHS") != nullptr;
    return enabled;
}

// Hard line breaks participate in layout and editing, never in glyph painting.
inline bool is_hard_line_break(uint32_t codepoint) {
    return codepoint == 0x0a || codepoint == 0x0d || codepoint == 0x85 || codepoint == 0x2028 ||
           codepoint == 0x2029;
}

inline bool is_line_break_glyph(const skb_layout_t *layout,
                                const skb_layout_render_glyph_t &glyph) {
    if (glyph.text_range.start < 0 || glyph.text_range.end <= glyph.text_range.start ||
        glyph.text_range.end > skb_layout_get_text_count(layout))
        return false;
    for (int32_t offset = glyph.text_range.start; offset < glyph.text_range.end; ++offset)
        if (!is_hard_line_break(skb_layout_get_text_at(layout, offset)))
            return false;
    return true;
}

// Maps NativeKit's FontFamily values to Skribidi's SKB_FONT_FAMILY_* constants.
inline uint8_t skribidi_font_family(FontFamily family) {
    switch (family) {
    case FontFamily::Monospace:
        return SKB_FONT_FAMILY_MONOSPACE;
    case FontFamily::Emoji:
        return SKB_FONT_FAMILY_EMOJI;
    case FontFamily::Serif:
        return SKB_FONT_FAMILY_SERIF;
    case FontFamily::Default:
    default:
        return SKB_FONT_FAMILY_DEFAULT;
    }
}

// Records an atlas page's identity when Skribidi creates it; defined in text_engine_glyphs.cpp.
void atlas_texture_created(skb_image_atlas_t *, uint8_t texture_index, void *context);

} // namespace text_engine_detail

} // namespace nkcanvas
