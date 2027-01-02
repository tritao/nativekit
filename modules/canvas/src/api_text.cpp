// nkcanvas_text_layout_*: shaped text layouts, their styling, measurement, hit testing and caret
// navigation.

#include "api_internal.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>

using namespace nkcanvas_api;

namespace nkcanvas_api {

void tint_text_glyphs(nkcanvas::PreparedGlyphs &glyphs, const nkcanvas_color &color,
                      const nkcanvas::TextPaintRuns &runs) {
    const nkcanvas::GlyphTint tint{static_cast<uint8_t>(std::lround(color.red * 255.0f)),
                                   static_cast<uint8_t>(std::lround(color.green * 255.0f)),
                                   static_cast<uint8_t>(std::lround(color.blue * 255.0f)),
                                   static_cast<uint8_t>(std::lround(color.alpha * 255.0f))};
    nkcanvas::apply_paint_colors(glyphs, tint, runs);
}

/**
 * Converts a resource's text color into the tint TextEngine::published_glyphs expects.
 *
 * A default-constructed GlyphTint is opaque white, so a published/owned glyph
 * snapshot silently renders untinted unless the caller threads the layout's
 * current color through explicitly.
 */
nkcanvas::GlyphTint glyph_tint_from_color(const nkcanvas_color &color) {
    return nkcanvas::GlyphTint{static_cast<uint8_t>(std::lround(color.red * 255.0f)),
                               static_cast<uint8_t>(std::lround(color.green * 255.0f)),
                               static_cast<uint8_t>(std::lround(color.blue * 255.0f)),
                               static_cast<uint8_t>(std::lround(color.alpha * 255.0f))};
}

bool text_options_from_api(const nkcanvas_text_style *text_style,
                           const nkcanvas_paragraph_style *paragraph_style,
                           nkcanvas::TextLayoutOptions &out) {
    if (!text_style || !paragraph_style || text_style->struct_size < sizeof(*text_style) ||
        paragraph_style->struct_size < offsetof(nkcanvas_paragraph_style, tab_width))
        return false;
    const uint32_t tab_width =
        paragraph_style->struct_size >=
                offsetof(nkcanvas_paragraph_style, tab_width) + sizeof(paragraph_style->tab_width)
            ? paragraph_style->tab_width
            : 0;
    const float first_line_indent =
        paragraph_style->struct_size >=
                offsetof(nkcanvas_paragraph_style, first_line_indent) +
                    sizeof(paragraph_style->first_line_indent)
            ? paragraph_style->first_line_indent
            : 0.0f;
    if (text_style->family < NKCANVAS_FONT_FAMILY_DEFAULT ||
        (text_style->family != NKCANVAS_FONT_FAMILY_DEFAULT &&
         text_style->family != NKCANVAS_FONT_FAMILY_EMOJI &&
         text_style->family != NKCANVAS_FONT_FAMILY_MONOSPACE &&
         text_style->family != NKCANVAS_FONT_FAMILY_SERIF) ||
        paragraph_style->wrap < NKCANVAS_TEXT_WRAP_NONE ||
        paragraph_style->wrap > NKCANVAS_TEXT_WRAP_WORD_CHARACTER ||
        paragraph_style->alignment < NKCANVAS_TEXT_ALIGN_START ||
        paragraph_style->alignment > NKCANVAS_TEXT_ALIGN_END ||
        paragraph_style->direction < NKCANVAS_TEXT_DIRECTION_AUTO ||
        paragraph_style->direction > NKCANVAS_TEXT_DIRECTION_RTL ||
        !std::isfinite(text_style->font_size) || text_style->font_size <= 0.0f ||
        !std::isfinite(text_style->letter_spacing) || text_style->font_weight < 100 ||
        text_style->font_weight > 900 || text_style->font_style > NKCANVAS_FONT_STYLE_ITALIC ||
        !std::isfinite(paragraph_style->line_height) || paragraph_style->line_height < 0.0f ||
        !std::isfinite(first_line_indent))
        return false;
    out.family = static_cast<nkcanvas::FontFamily>(text_style->family);
    out.font_size = text_style->font_size;
    out.letter_spacing = text_style->letter_spacing;
    out.font_weight = static_cast<uint16_t>(text_style->font_weight);
    out.font_style = static_cast<nkcanvas::FontStyle>(text_style->font_style);
    out.line_height = paragraph_style->line_height;
    out.tab_width = tab_width;
    out.wrap = static_cast<nkcanvas::TextWrapMode>(paragraph_style->wrap);
    out.alignment = static_cast<nkcanvas::TextAlignment>(paragraph_style->alignment);
    out.direction = static_cast<nkcanvas::TextDirection>(paragraph_style->direction);
    out.first_line_indent = first_line_indent;
    return true;
}

} // namespace nkcanvas_api

namespace {

bool valid_text_color(const nkcanvas_color &color) {
    return std::isfinite(color.red) && std::isfinite(color.green) && std::isfinite(color.blue) &&
           std::isfinite(color.alpha) && color.red >= 0.0f && color.red <= 1.0f &&
           color.green >= 0.0f && color.green <= 1.0f && color.blue >= 0.0f && color.blue <= 1.0f &&
           color.alpha >= 0.0f && color.alpha <= 1.0f;
}

// Opt-in developer diagnostics. Keep failing inputs and native resources alive
// for a debugger/core dump instead of returning into managed exception cleanup.
nkcanvas_result text_layout_failure(nkcanvas_result status, const char *stage,
                                    nkcanvas_resource fonts, float width,
                                    const nkcanvas::TextLayoutOptions &options,
                                    uint32_t layout_id = 0) {
    const char *dump = std::getenv("NKCANVAS_DUMP_ON_TEXT_LAYOUT_FAILURE");
    if (dump && std::strcmp(dump, "1") == 0) {
        std::fprintf(stderr,
                     "NativeKit UI text layout failure: stage=%s status=%d "
                     "fonts=%u layout=%u slot=%u width=%g font_size=%g "
                     "letter_spacing=%g line_height=%g tab_width=%u\n",
                     stage, static_cast<int>(status), fonts.id, layout_id, layout_id & 0xFFFF,
                     width, options.font_size, options.letter_spacing, options.line_height,
                     options.tab_width);
        std::fflush(stderr);
        std::abort();
    }
    return status;
}

// Converts API runs to the engine's: `options` takes the paragraph style and the first run's style,
// and `out_runs` the runs, which the engine checks against the text.
bool text_runs_from_api(const char *text, const nkcanvas_text_run *runs, uint32_t run_count,
                        const nkcanvas_paragraph_style *paragraph_style,
                        nkcanvas::TextLayoutOptions &options, nkcanvas::TextShapingRuns &out_runs) {
    if (!runs || run_count == 0 || !text_options_from_api(&runs[0].style, paragraph_style, options))
        return false;
    out_runs.clear();
    if (!text || !*text)
        return run_count == 1 && runs[0].start == 0 && runs[0].end == 0;
    out_runs.reserve(run_count);
    for (uint32_t index = 0; index < run_count; ++index) {
        nkcanvas::TextLayoutOptions run_options;
        if (!text_options_from_api(&runs[index].style, paragraph_style, run_options))
            return false;
        out_runs.push_back({runs[index].start, runs[index].end, run_options.font_size,
                            run_options.letter_spacing, run_options.font_weight,
                            run_options.font_style, run_options.family, runs[index].object_width,
                            runs[index].object_height});
    }
    return true;
}

void show_text_layout(ResourceSlot &slot, nkcanvas::TextLayoutId id) {
    slot.shared_text->retain_layout(id);
    if (slot.text_layout_held)
        slot.shared_text->release_layout(slot.text_layout_held);
    slot.text_layout_held = id;
    slot.shared_text->trim_layout_cache(0);
}

nkcanvas_result create_text_layout_locked(nkcanvas_resource fonts, const char *text, float width,
                                          const nkcanvas::TextLayoutOptions &options,
                                          nkcanvas_resource *out_layout,
                                          const nkcanvas::TextShapingRuns &runs = {}) {
    auto *font_slot = resolve(fonts, nkcanvas::ResourceKind::FontCollection);
    if (!font_slot || (font_slot->fonts.empty() && !font_slot->system_fallbacks))
        return text_layout_failure(NKCANVAS_ERROR_INVALID_HANDLE, "font-collection", fonts, width,
                                   options);
    if (!font_slot->font_collection || !font_slot->font_collection->valid())
        return text_layout_failure(NKCANVAS_ERROR_INVALID_HANDLE, "font-collection", fonts, width,
                                   options);
    if (!font_slot->shared_text) {
        auto engine = std::make_shared<nkcanvas::TextEngine>(font_slot->font_collection);
        if (!engine->valid())
            return text_layout_failure(NKCANVAS_ERROR_INVALID_ARGUMENT, "text-engine", fonts, width,
                                       options);
        engine->set_private_holds(true);
        font_slot->shared_text = std::move(engine);
    }
    // Allocating a resource can move the slots, font_slot among them.
    const auto engine = font_slot->shared_text;
    ResourceSlot *layout_slot = nullptr;
    const nkcanvas_result allocated =
        allocate_resource(nkcanvas::ResourceKind::TextLayout, out_layout, &layout_slot);
    if (allocated != NKCANVAS_OK)
        return text_layout_failure(allocated, "resource-allocation", fonts, width, options);
    layout_slot->shared_text = engine;
    nkcanvas::TextLayoutResult shaped;
    // Measurement and caret queries do not need rasterized glyphs. Prepare
    // them only when a render command references this layout.
    if (!layout_slot->text()->layout_utf8(text, width, options, runs, &shaped)) {
        const auto status = text_layout_failure(NKCANVAS_ERROR_INVALID_ARGUMENT, "text-shaping",
                                                fonts, width, options, out_layout->id);
        release_resource_slot(*layout_slot);
        out_layout->id = 0;
        return status;
    }
    show_text_layout(*layout_slot, shaped.id);
    // A cached layout no one held may still carry its last holder's grid.
    layout_slot->text()->set_grid_positions({});
    layout_slot->text_width = width;
    layout_slot->text_options = options;
    tint_text_glyphs(layout_slot->text_glyphs, layout_slot->text_color);
    return NKCANVAS_OK;
}

} // namespace

extern "C" nkcanvas_result nkcanvas_text_layout_create(nkcanvas_resource fonts, const char *text,
                                                       float width, float font_size,
                                                       nkcanvas_resource *out_layout) {
    if (!out_layout || !std::isfinite(width) || !std::isfinite(font_size) || width <= 0.0f ||
        font_size <= 0.0f) {
        nkcanvas::TextLayoutOptions invalid;
        invalid.font_size = font_size;
        return text_layout_failure(NKCANVAS_ERROR_INVALID_ARGUMENT, "arguments", fonts, width,
                                   invalid);
    }
    std::lock_guard<std::mutex> lock(resources_mutex);
    nkcanvas::TextLayoutOptions options;
    options.font_size = font_size;
    return create_text_layout_locked(fonts, text ? text : "", width, options, out_layout);
}

extern "C" nkcanvas_result nkcanvas_text_layout_create_styled(
    nkcanvas_resource fonts, const char *text, float width, const nkcanvas_text_style *text_style,
    const nkcanvas_paragraph_style *paragraph_style, nkcanvas_resource *out_layout) {
    nkcanvas::TextLayoutOptions options;
    if (!out_layout || !std::isfinite(width) || width <= 0.0f)
        return text_layout_failure(NKCANVAS_ERROR_INVALID_ARGUMENT, "arguments", fonts, width,
                                   options);
    if (!text_options_from_api(text_style, paragraph_style, options))
        return text_layout_failure(NKCANVAS_ERROR_INVALID_ARGUMENT, "styles", fonts, width,
                                   options);
    std::lock_guard<std::mutex> lock(resources_mutex);
    return create_text_layout_locked(fonts, text ? text : "", width, options, out_layout);
}

extern "C" nkcanvas_result
nkcanvas_text_layout_create_runs(nkcanvas_resource fonts, const char *text, float width,
                                 const nkcanvas_text_run *runs, uint32_t run_count,
                                 const nkcanvas_paragraph_style *paragraph_style,
                                 nkcanvas_resource *out_layout) {
    nkcanvas::TextLayoutOptions options;
    nkcanvas::TextShapingRuns shaping_runs;
    if (!out_layout || !std::isfinite(width) || width <= 0.0f)
        return text_layout_failure(NKCANVAS_ERROR_INVALID_ARGUMENT, "arguments", fonts, width,
                                   options);
    if (!text_runs_from_api(text, runs, run_count, paragraph_style, options, shaping_runs))
        return text_layout_failure(NKCANVAS_ERROR_INVALID_ARGUMENT, "styles", fonts, width,
                                   options);
    std::lock_guard<std::mutex> lock(resources_mutex);
    return create_text_layout_locked(fonts, text ? text : "", width, options, out_layout,
                                     shaping_runs);
}

namespace {

nkcanvas_result update_text_layout(nkcanvas_resource layout, const char *text, float width,
                                   const nkcanvas::TextLayoutOptions &options,
                                   const nkcanvas::TextShapingRuns &runs) {
    std::lock_guard<std::mutex> lock(resources_mutex);
    auto *slot = resolve(layout, nkcanvas::ResourceKind::TextLayout);
    if (!slot || !slot->shared_text)
        return NKCANVAS_ERROR_INVALID_HANDLE;
    nkcanvas::TextLayoutResult shaped;
    if (!slot->text()->layout_utf8(text ? text : "", width, options, runs, &shaped))
        return NKCANVAS_ERROR_INVALID_ARGUMENT;
    slot->text_width = width;
    slot->text_options = options;
    show_text_layout(*slot, shaped.id);
    slot->text()->set_grid_positions({});
    slot->text_paint_runs.clear();
    ++slot->text_content_revision;
    slot->text_glyphs = {};
    slot->scaled_text_glyphs.clear();
    slot->visible_text_glyphs.clear();
    slot->visible_line_glyphs.clear();
    return NKCANVAS_OK;
}

} // namespace

extern "C" nkcanvas_result
nkcanvas_text_layout_update(nkcanvas_resource layout, const char *text, float width,
                            const nkcanvas_text_style *text_style,
                            const nkcanvas_paragraph_style *paragraph_style) {
    if (!std::isfinite(width) || width <= 0.0f)
        return NKCANVAS_ERROR_INVALID_ARGUMENT;
    nkcanvas::TextLayoutOptions options;
    if (!text_options_from_api(text_style, paragraph_style, options))
        return NKCANVAS_ERROR_INVALID_ARGUMENT;
    return update_text_layout(layout, text, width, options, {});
}

extern "C" nkcanvas_result
nkcanvas_text_layout_update_runs(nkcanvas_resource layout, const char *text, float width,
                                 const nkcanvas_text_run *runs, uint32_t run_count,
                                 const nkcanvas_paragraph_style *paragraph_style) {
    if (!std::isfinite(width) || width <= 0.0f)
        return NKCANVAS_ERROR_INVALID_ARGUMENT;
    nkcanvas::TextLayoutOptions options;
    nkcanvas::TextShapingRuns shaping_runs;
    if (!text_runs_from_api(text, runs, run_count, paragraph_style, options, shaping_runs))
        return NKCANVAS_ERROR_INVALID_ARGUMENT;
    return update_text_layout(layout, text, width, options, shaping_runs);
}

extern "C" nkcanvas_result nkcanvas_text_layout_set_text(nkcanvas_resource layout,
                                                         const char *text) {
    std::lock_guard<std::mutex> lock(resources_mutex);
    auto *slot = resolve(layout, nkcanvas::ResourceKind::TextLayout);
    if (!slot || !slot->shared_text || slot->text_width <= 0.0f)
        return NKCANVAS_ERROR_INVALID_HANDLE;
    nkcanvas::TextLayoutResult shaped;
    if (!slot->text()->layout_utf8(text ? text : "", slot->text_width, slot->text_options, &shaped))
        return NKCANVAS_ERROR_INVALID_ARGUMENT;
    show_text_layout(*slot, shaped.id);
    slot->text()->set_grid_positions({});
    slot->text_paint_runs.clear();
    ++slot->text_content_revision;
    slot->text_glyphs = {};
    slot->scaled_text_glyphs.clear();
    slot->visible_text_glyphs.clear();
    slot->visible_line_glyphs.clear();
    return NKCANVAS_OK;
}

extern "C" nkcanvas_result nkcanvas_text_layout_edit(nkcanvas_resource layout, int32_t start,
                                                     int32_t end, const char *replacement) {
    std::lock_guard<std::mutex> lock(resources_mutex);
    auto *slot = resolve(layout, nkcanvas::ResourceKind::TextLayout);
    if (!slot || !slot->shared_text || slot->text_width <= 0.0f)
        return NKCANVAS_ERROR_INVALID_HANDLE;
    nkcanvas::TextLayoutResult shaped;
    if (!slot->text()->edit_utf8(start, end, replacement ? replacement : "", &shaped))
        return NKCANVAS_ERROR_INVALID_ARGUMENT;
    show_text_layout(*slot, shaped.id);
    slot->text()->set_grid_positions({});
    slot->text_paint_runs.clear();
    ++slot->text_content_revision;
    slot->text_glyphs = {};
    slot->scaled_text_glyphs.clear();
    slot->visible_text_glyphs.clear();
    return NKCANVAS_OK;
}

extern "C" nkcanvas_result nkcanvas_text_layout_set_paint_runs(nkcanvas_resource layout,
                                                               const nkcanvas_text_paint_run *runs,
                                                               uint32_t count) {
    if ((!runs && count) || count > 1048576)
        return NKCANVAS_ERROR_INVALID_ARGUMENT;
    std::lock_guard<std::mutex> lock(resources_mutex);
    auto *slot = resolve(layout, nkcanvas::ResourceKind::TextLayout);
    if (!slot || !slot->shared_text)
        return NKCANVAS_ERROR_INVALID_HANDLE;
    nkcanvas::TextPaintRuns paint;
    paint.reserve(count);
    for (uint32_t index = 0; index < count; ++index) {
        const auto &run = runs[index];
        const bool decorated =
            run.flags & (NKCANVAS_TEXT_PAINT_UNDERLINE | NKCANVAS_TEXT_PAINT_STRIKETHROUGH);
        if (run.flags > 0xFF || run.end > slot->text()->text_count() ||
            ((run.flags & NKCANVAS_TEXT_PAINT_COLOR) && !valid_text_color(run.color)) ||
            (decorated && (run.flags & NKCANVAS_TEXT_PAINT_DECORATION_COLOR) &&
             !valid_text_color(run.decoration_color)) ||
            ((run.flags & NKCANVAS_TEXT_PAINT_MARK) && !valid_text_color(run.mark_color)))
            return NKCANVAS_ERROR_INVALID_ARGUMENT;
        nkcanvas::TextPaintRun converted;
        converted.start = run.start;
        converted.end = run.end;
        converted.flags = static_cast<uint8_t>(run.flags);
        // Unused colors stay at their defaults, so equal runs compare equal.
        if (run.flags & NKCANVAS_TEXT_PAINT_COLOR)
            converted.color = glyph_tint_from_color(run.color);
        if (decorated && (run.flags & NKCANVAS_TEXT_PAINT_DECORATION_COLOR))
            converted.decoration_color = glyph_tint_from_color(run.decoration_color);
        if (run.flags & NKCANVAS_TEXT_PAINT_MARK)
            converted.mark_color = glyph_tint_from_color(run.mark_color);
        paint.push_back(converted);
    }
    if (!nkcanvas::valid_paint_runs(paint))
        return NKCANVAS_ERROR_INVALID_ARGUMENT;
    if (paint == slot->text_paint_runs)
        return NKCANVAS_OK;
    ++slot->text_content_revision;
    // Marks and lines are geometry, prepared again, and so are quads a color covers only part of;
    // other colors recolor what is prepared.
    const bool geometry =
        nkcanvas::paint_runs_draw_quads(paint) ||
        nkcanvas::paint_runs_draw_quads(slot->text_paint_runs) ||
        nkcanvas::paint_runs_cut_glyphs(slot->text_glyphs, paint) ||
        std::any_of(slot->scaled_text_glyphs.begin(), slot->scaled_text_glyphs.end(),
                    [&](const auto &entry) {
                        return nkcanvas::paint_runs_cut_glyphs(entry.second, paint);
                    });
    slot->text_paint_runs = std::move(paint);
    slot->visible_text_glyphs.clear();
    if (geometry) {
        slot->text_glyphs = {};
        slot->scaled_text_glyphs.clear();
        slot->visible_line_glyphs.clear();
        return NKCANVAS_OK;
    }
    tint_text_glyphs(slot->text_glyphs, slot->text_color, slot->text_paint_runs);
    for (auto &[_, glyphs] : slot->scaled_text_glyphs)
        tint_text_glyphs(glyphs, slot->text_color, slot->text_paint_runs);
    return NKCANVAS_OK;
}

extern "C" nkcanvas_result nkcanvas_text_layout_set_grid_positions(nkcanvas_resource layout,
                                                                   const uint8_t *positions,
                                                                   uint32_t position_bytes) {
    if ((!positions && position_bytes) || position_bytes % 4 || position_bytes > 4 * 1048576)
        return NKCANVAS_ERROR_INVALID_ARGUMENT;
    std::lock_guard<std::mutex> lock(resources_mutex);
    auto *slot = resolve(layout, nkcanvas::ResourceKind::TextLayout);
    if (!slot || !slot->shared_text)
        return NKCANVAS_ERROR_INVALID_HANDLE;
    std::vector<float> grid;
    grid.reserve(position_bytes / 4);
    for (uint32_t index = 0; index < position_bytes; index += 4) {
        uint32_t bits = static_cast<uint32_t>(positions[index]) |
                        (static_cast<uint32_t>(positions[index + 1]) << 8) |
                        (static_cast<uint32_t>(positions[index + 2]) << 16) |
                        (static_cast<uint32_t>(positions[index + 3]) << 24);
        float x;
        std::memcpy(&x, &bits, sizeof(x));
        grid.push_back(x);
    }
    bool changed = false;
    if (!slot->text()->set_grid_positions(grid, &changed))
        return NKCANVAS_ERROR_INVALID_ARGUMENT;
    if (changed) {
        ++slot->text_content_revision;
        slot->text_glyphs = {};
        slot->scaled_text_glyphs.clear();
        slot->visible_text_glyphs.clear();
        slot->visible_line_glyphs.clear();
    }
    return NKCANVAS_OK;
}

extern "C" nkcanvas_result nkcanvas_text_layout_set_color(nkcanvas_resource layout,
                                                          nkcanvas_color color) {
    if (!valid_text_color(color))
        return NKCANVAS_ERROR_INVALID_ARGUMENT;
    std::lock_guard<std::mutex> lock(resources_mutex);
    auto *slot = resolve(layout, nkcanvas::ResourceKind::TextLayout);
    if (!slot || !slot->shared_text)
        return NKCANVAS_ERROR_INVALID_HANDLE;
    if (slot->text_color.red == color.red && slot->text_color.green == color.green &&
        slot->text_color.blue == color.blue && slot->text_color.alpha == color.alpha)
        return NKCANVAS_OK;
    ++slot->text_content_revision;
    slot->text_color = color;
    slot->visible_text_glyphs.clear();
    tint_text_glyphs(slot->text_glyphs, color, slot->text_paint_runs);
    for (auto &[_, glyphs] : slot->scaled_text_glyphs)
        tint_text_glyphs(glyphs, color, slot->text_paint_runs);
    return NKCANVAS_OK;
}

extern "C" nkcanvas_result nkcanvas_text_layout_measure(nkcanvas_resource layout,
                                                        nkcanvas_text_metrics *out_metrics) {
    if (!out_metrics)
        return NKCANVAS_ERROR_INVALID_ARGUMENT;
    std::lock_guard<std::mutex> lock(resources_mutex);
    auto *slot = resolve(layout, nkcanvas::ResourceKind::TextLayout);
    if (!slot || !slot->shared_text)
        return NKCANVAS_ERROR_INVALID_HANDLE;
    const auto bounds = slot->text()->bounds();
    *out_metrics = {sizeof(*out_metrics), bounds.x, bounds.y, bounds.width, bounds.height};
    return NKCANVAS_OK;
}

extern "C" nkcanvas_result nkcanvas_text_layout_hit_test(nkcanvas_resource layout, float x, float y,
                                                         nkcanvas_text_position *out_position) {
    if (!out_position || !std::isfinite(x) || !std::isfinite(y))
        return NKCANVAS_ERROR_INVALID_ARGUMENT;
    std::lock_guard<std::mutex> lock(resources_mutex);
    auto *slot = resolve(layout, nkcanvas::ResourceKind::TextLayout);
    if (!slot || !slot->shared_text)
        return NKCANVAS_ERROR_INVALID_HANDLE;
    const auto position = slot->text()->hit_test(x, y);
    *out_position = {position.offset, position.affinity};
    return NKCANVAS_OK;
}

extern "C" nkcanvas_result nkcanvas_text_layout_position_offset(nkcanvas_resource layout,
                                                                nkcanvas_text_position position,
                                                                int32_t *out_offset) {
    if (!out_offset || position.offset < 0 || position.affinity > 4u)
        return NKCANVAS_ERROR_INVALID_ARGUMENT;
    std::lock_guard<std::mutex> lock(resources_mutex);
    auto *slot = resolve(layout, nkcanvas::ResourceKind::TextLayout);
    if (!slot || !slot->shared_text)
        return NKCANVAS_ERROR_INVALID_HANDLE;
    *out_offset = slot->text()->offset_from_position(
        {position.offset, static_cast<uint8_t>(position.affinity)});
    return NKCANVAS_OK;
}

extern "C" nkcanvas_result nkcanvas_text_layout_caret(nkcanvas_resource layout,
                                                      nkcanvas_text_position position,
                                                      nkcanvas_text_caret *out_caret) {
    if (!out_caret || position.offset < 0 || position.affinity > 4)
        return NKCANVAS_ERROR_INVALID_ARGUMENT;
    std::lock_guard<std::mutex> lock(resources_mutex);
    auto *slot = resolve(layout, nkcanvas::ResourceKind::TextLayout);
    if (!slot || !slot->shared_text)
        return NKCANVAS_ERROR_INVALID_HANDLE;
    const auto caret =
        slot->text()->caret({position.offset, static_cast<uint8_t>(position.affinity)});
    *out_caret = {sizeof(*out_caret), caret.x,     caret.y,        caret.ascender,
                  caret.descender,    caret.slope, caret.direction};
    return NKCANVAS_OK;
}

extern "C" nkcanvas_result nkcanvas_text_layout_get_selection_rects(nkcanvas_resource layout,
                                                                    nkcanvas_text_position start,
                                                                    nkcanvas_text_position end,
                                                                    uint8_t *out_buffer,
                                                                    uint32_t *inout_bytes) {
    if (!inout_bytes || start.offset < 0 || end.offset < 0 || start.affinity > 4 ||
        end.affinity > 4)
        return NKCANVAS_ERROR_INVALID_ARGUMENT;
    std::lock_guard<std::mutex> lock(resources_mutex);
    auto *slot = resolve(layout, nkcanvas::ResourceKind::TextLayout);
    if (!slot || !slot->shared_text)
        return NKCANVAS_ERROR_INVALID_HANDLE;
    std::vector<nkcanvas::TextRect> rectangles;
    rectangles = slot->text()->selection_rects({start.offset, static_cast<uint8_t>(start.affinity)},
                                             {end.offset, static_cast<uint8_t>(end.affinity)});
    if (rectangles.size() > std::numeric_limits<uint32_t>::max() / sizeof(nkcanvas_text_rect))
        return NKCANVAS_ERROR_OUT_OF_MEMORY;
    const uint32_t required = static_cast<uint32_t>(rectangles.size() * sizeof(nkcanvas_text_rect));
    if (!out_buffer) {
        *inout_bytes = required;
        return NKCANVAS_OK;
    }
    if (*inout_bytes < required) {
        *inout_bytes = required;
        return NKCANVAS_ERROR_BUFFER_TOO_SMALL;
    }
    for (std::size_t index = 0; index < rectangles.size(); ++index) {
        const auto &rect = rectangles[index];
        if (!std::isfinite(rect.x) || !std::isfinite(rect.y) || !std::isfinite(rect.width) ||
            !std::isfinite(rect.height))
            return NKCANVAS_ERROR_RENDERING;
        const nkcanvas_text_rect result{sizeof(nkcanvas_text_rect), rect.x, rect.y, rect.width,
                                        rect.height};
        std::memcpy(out_buffer + index * sizeof(result), &result, sizeof(result));
    }
    *inout_bytes = required;
    return NKCANVAS_OK;
}

extern "C" nkcanvas_result nkcanvas_text_layout_get_line_rects(nkcanvas_resource layout,
                                                               int32_t start, int32_t end,
                                                               float min_y, float max_y,
                                                               uint8_t *out_buffer,
                                                               uint32_t *inout_bytes) {
    if (!inout_bytes || start < 0 || end < start || !std::isfinite(min_y) ||
        !std::isfinite(max_y) || max_y < min_y)
        return NKCANVAS_ERROR_INVALID_ARGUMENT;
    std::lock_guard<std::mutex> lock(resources_mutex);
    auto *slot = resolve(layout, nkcanvas::ResourceKind::TextLayout);
    if (!slot || !slot->shared_text)
        return NKCANVAS_ERROR_INVALID_HANDLE;
    if (end > slot->text()->text_count())
        return NKCANVAS_ERROR_INVALID_ARGUMENT;
    const auto rectangles = slot->text()->line_rects(start, end, min_y, max_y);
    if (rectangles.size() > std::numeric_limits<uint32_t>::max() / sizeof(nkcanvas_text_rect))
        return NKCANVAS_ERROR_OUT_OF_MEMORY;
    const uint32_t required = static_cast<uint32_t>(rectangles.size() * sizeof(nkcanvas_text_rect));
    if (!out_buffer) {
        *inout_bytes = required;
        return NKCANVAS_OK;
    }
    if (*inout_bytes < required) {
        *inout_bytes = required;
        return NKCANVAS_ERROR_BUFFER_TOO_SMALL;
    }
    for (std::size_t index = 0; index < rectangles.size(); ++index) {
        const auto &rect = rectangles[index];
        if (!std::isfinite(rect.x) || !std::isfinite(rect.y) || !std::isfinite(rect.width) ||
            !std::isfinite(rect.height))
            return NKCANVAS_ERROR_RENDERING;
        const nkcanvas_text_rect packed{sizeof(nkcanvas_text_rect), rect.x, rect.y, rect.width,
                                        rect.height};
        std::memcpy(out_buffer + index * sizeof(packed), &packed, sizeof(packed));
    }
    *inout_bytes = required;
    return NKCANVAS_OK;
}

extern "C" nkcanvas_result nkcanvas_text_layout_next_grapheme(nkcanvas_resource layout,
                                                              int32_t offset, int32_t *out_offset) {
    if (!out_offset || offset < 0)
        return NKCANVAS_ERROR_INVALID_ARGUMENT;
    std::lock_guard<std::mutex> lock(resources_mutex);
    auto *slot = resolve(layout, nkcanvas::ResourceKind::TextLayout);
    if (!slot || !slot->shared_text)
        return NKCANVAS_ERROR_INVALID_HANDLE;
    *out_offset = slot->text()->next_grapheme(offset);
    return NKCANVAS_OK;
}

extern "C" nkcanvas_result nkcanvas_text_layout_previous_grapheme(nkcanvas_resource layout,
                                                                  int32_t offset,
                                                                  int32_t *out_offset) {
    if (!out_offset || offset < 0)
        return NKCANVAS_ERROR_INVALID_ARGUMENT;
    std::lock_guard<std::mutex> lock(resources_mutex);
    auto *slot = resolve(layout, nkcanvas::ResourceKind::TextLayout);
    if (!slot || !slot->shared_text)
        return NKCANVAS_ERROR_INVALID_HANDLE;
    *out_offset = slot->text()->previous_grapheme(offset);
    return NKCANVAS_OK;
}

extern "C" nkcanvas_result
nkcanvas_text_layout_align_grapheme(nkcanvas_resource layout, int32_t offset, int32_t *out_offset) {
    if (!out_offset || offset < 0)
        return NKCANVAS_ERROR_INVALID_ARGUMENT;
    std::lock_guard<std::mutex> lock(resources_mutex);
    auto *slot = resolve(layout, nkcanvas::ResourceKind::TextLayout);
    if (!slot || !slot->shared_text)
        return NKCANVAS_ERROR_INVALID_HANDLE;
    *out_offset = slot->text()->align_grapheme(offset);
    return NKCANVAS_OK;
}

extern "C" nkcanvas_result nkcanvas_text_layout_word_range_at(nkcanvas_resource layout,
                                                              int32_t offset, int32_t *out_start,
                                                              int32_t *out_end) {
    if (!out_start || !out_end || offset < 0)
        return NKCANVAS_ERROR_INVALID_ARGUMENT;
    std::lock_guard<std::mutex> lock(resources_mutex);
    auto *slot = resolve(layout, nkcanvas::ResourceKind::TextLayout);
    if (!slot || !slot->shared_text)
        return NKCANVAS_ERROR_INVALID_HANDLE;
    const auto range = slot->text()->word_range_at(offset);
    *out_start = range.start;
    *out_end = range.end;
    return NKCANVAS_OK;
}

extern "C" nkcanvas_result nkcanvas_text_layout_line_range_at(nkcanvas_resource layout,
                                                              int32_t offset, int32_t *out_start,
                                                              int32_t *out_end) {
    if (!out_start || !out_end || offset < 0)
        return NKCANVAS_ERROR_INVALID_ARGUMENT;
    std::lock_guard<std::mutex> lock(resources_mutex);
    auto *slot = resolve(layout, nkcanvas::ResourceKind::TextLayout);
    if (!slot || !slot->shared_text)
        return NKCANVAS_ERROR_INVALID_HANDLE;
    const auto range = slot->text()->line_range_at(offset);
    *out_start = range.start;
    *out_end = range.end;
    return NKCANVAS_OK;
}

extern "C" nkcanvas_result
nkcanvas_text_layout_move_word(nkcanvas_resource layout, int32_t offset, int32_t direction,
                               nkcanvas_text_navigation_behavior behavior, int32_t *out_offset) {
    if (!out_offset || offset < 0 || (direction != -1 && direction != 1) ||
        behavior > NKCANVAS_TEXT_NAVIGATION_BEHAVIOR_MACOS)
        return NKCANVAS_ERROR_INVALID_ARGUMENT;
    std::lock_guard<std::mutex> lock(resources_mutex);
    auto *slot = resolve(layout, nkcanvas::ResourceKind::TextLayout);
    if (!slot || !slot->shared_text)
        return NKCANVAS_ERROR_INVALID_HANDLE;
    *out_offset = slot->text()->move_word(offset, direction,
                                        behavior == NKCANVAS_TEXT_NAVIGATION_BEHAVIOR_MACOS);
    return NKCANVAS_OK;
}

extern "C" nkcanvas_result
nkcanvas_text_layout_move_paragraph(nkcanvas_resource layout, int32_t offset, int32_t direction,
                                    nkcanvas_text_navigation_behavior behavior,
                                    int32_t *out_offset) {
    if (!out_offset || offset < 0 || (direction != -1 && direction != 1) ||
        behavior > NKCANVAS_TEXT_NAVIGATION_BEHAVIOR_MACOS)
        return NKCANVAS_ERROR_INVALID_ARGUMENT;
    std::lock_guard<std::mutex> lock(resources_mutex);
    auto *slot = resolve(layout, nkcanvas::ResourceKind::TextLayout);
    if (!slot || !slot->shared_text)
        return NKCANVAS_ERROR_INVALID_HANDLE;
    *out_offset = slot->text()->move_paragraph(offset, direction,
                                             behavior == NKCANVAS_TEXT_NAVIGATION_BEHAVIOR_MACOS);
    return NKCANVAS_OK;
}

extern "C" nkcanvas_result nkcanvas_text_layout_set_code_word_boundaries(nkcanvas_resource layout,
                                                                         uint8_t enabled) {
    if (enabled > 1)
        return NKCANVAS_ERROR_INVALID_ARGUMENT;
    std::lock_guard<std::mutex> lock(resources_mutex);
    auto *slot = resolve(layout, nkcanvas::ResourceKind::TextLayout);
    if (!slot || !slot->shared_text)
        return NKCANVAS_ERROR_INVALID_HANDLE;
    slot->text_code_word_boundaries = enabled != 0;
    return NKCANVAS_OK;
}

extern "C" nkcanvas_result nkcanvas_text_layout_word_range(nkcanvas_resource layout,
                                                           nkcanvas_text_position position,
                                                           int32_t *out_start, int32_t *out_end) {
    if (!out_start || !out_end || position.offset < 0 || position.affinity > 4u)
        return NKCANVAS_ERROR_INVALID_ARGUMENT;
    std::lock_guard<std::mutex> lock(resources_mutex);
    auto *slot = resolve(layout, nkcanvas::ResourceKind::TextLayout);
    if (!slot || !slot->shared_text)
        return NKCANVAS_ERROR_INVALID_HANDLE;
    const nkcanvas::TextPosition input{position.offset, static_cast<uint8_t>(position.affinity)};
    *out_start = slot->text()->offset_from_position(slot->text()->word_start(input));
    *out_end = slot->text()->offset_from_position(slot->text()->word_end(input));
    return NKCANVAS_OK;
}
