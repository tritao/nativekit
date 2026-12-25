// Shaping runs in their one form, for both text engines.

#include "prepare/text_engine.h"

#include <algorithm>
#include <cmath>
#include <utility>

namespace nkcanvas {

int32_t utf8_codepoint_count(const char *text) {
    int32_t count = 0;
    for (const unsigned char *cursor = reinterpret_cast<const unsigned char *>(text); *cursor;
         ++cursor)
        count += (*cursor & 0xC0u) != 0x80u;
    return count;
}

bool normalize_shaping_runs(int32_t text_count, TextLayoutOptions &options, TextShapingRuns &runs) {
    if (runs.empty())
        return true;
    int32_t next = 0;
    TextShapingRuns merged;
    merged.reserve(runs.size());
    for (const TextShapingRun &run : runs) {
        if (run.start != next || run.end <= run.start || run.end > text_count ||
            !std::isfinite(run.font_size) || run.font_size <= 0.0f ||
            !std::isfinite(run.letter_spacing) || run.font_weight < 100 || run.font_weight > 900 ||
            static_cast<uint8_t>(run.font_style) > static_cast<uint8_t>(FontStyle::Italic) ||
            !std::isfinite(run.object_width) || !std::isfinite(run.object_height) ||
            run.object_width < 0.0f || run.object_height < 0.0f ||
            (run.object_width > 0.0f) != (run.object_height > 0.0f) ||
            (run.is_object() && run.end != run.start + 1))
            return false;
        next = run.end;
        TextShapingRun style = run;
        // Each object is its own run: two side by side are two boxes.
        if (!merged.empty() && !run.is_object()) {
            TextShapingRun &last = merged.back();
            style.start = last.start;
            style.end = last.end;
            if (style == last) {
                last.end = run.end;
                continue;
            }
        }
        merged.push_back(run);
    }
    if (next != text_count)
        return false;
    if (merged.size() == 1 && !merged.front().is_object()) {
        const TextShapingRun &only = merged.front();
        options.font_size = only.font_size;
        options.letter_spacing = only.letter_spacing;
        options.font_weight = only.font_weight;
        options.font_style = only.font_style;
        options.family = only.family;
        merged.clear();
    }
    runs = std::move(merged);
    return true;
}

bool valid_paint_runs(const TextPaintRuns &runs) {
    int32_t previous_end = 0;
    for (const TextPaintRun &run : runs) {
        if (run.start < previous_end || run.end <= run.start ||
            (run.flags & ~(TextPaintColor | TextPaintUnderline | TextPaintStrikethrough |
                           TextPaintMark | TextPaintDecorationColor)) != 0)
            return false;
        previous_end = run.end;
    }
    return true;
}

bool paint_runs_split(const TextPaintRuns &runs, int32_t start, int32_t end) {
    auto run = std::partition_point(runs.begin(), runs.end(),
                                    [&](const TextPaintRun &value) { return value.end <= start; });
    return run != runs.end() && run->start < end && (run->start > start || run->end < end);
}

bool paint_runs_draw_quads(const TextPaintRuns &runs) {
    return std::any_of(runs.begin(), runs.end(), [](const TextPaintRun &run) {
        return (run.flags & (TextPaintUnderline | TextPaintStrikethrough | TextPaintMark)) != 0;
    });
}

bool paint_runs_cut_glyphs(const PreparedGlyphs &glyphs, const TextPaintRuns &runs) {
    return std::any_of(glyphs.source_ranges.begin(), glyphs.source_ranges.end(),
                       [&](const GlyphSourceRange &source) {
                           return source.kind == GlyphQuadKind::Glyph &&
                                  paint_runs_split(runs, source.start, source.end);
                       });
}

void apply_paint_colors(PreparedGlyphs &glyphs, GlyphTint base, const TextPaintRuns &runs) {
    const auto paint = [](GlyphVertex &vertex, GlyphTint tint) {
        vertex.red = tint.red;
        vertex.green = tint.green;
        vertex.blue = tint.blue;
        vertex.alpha = tint.alpha;
    };
    for (auto &vertex : glyphs.vertices)
        paint(vertex, base);
    for (const auto &source : glyphs.source_ranges) {
        auto run = std::upper_bound(
            runs.begin(), runs.end(), source.start,
            [](int32_t offset, const TextPaintRun &candidate) { return offset < candidate.start; });
        const TextPaintRun *found = nullptr;
        if (run != runs.begin() && source.start < std::prev(run)->end)
            found = &*std::prev(run);
        if (!found)
            continue;
        GlyphTint tint = found->flags & TextPaintColor ? found->color : base;
        if (source.kind == GlyphQuadKind::Mark)
            tint = found->mark_color;
        else if (source.kind == GlyphQuadKind::Decoration &&
                 (found->flags & TextPaintDecorationColor))
            tint = found->decoration_color;
        for (uint32_t index = source.first_vertex;
             index < source.first_vertex + source.vertex_count; ++index)
            paint(glyphs.vertices[index], tint);
    }
    // A color glyph keeps its own colors: the tint is only an opacity, premultiplied like its
    // texels.
    for (const auto &batch : glyphs.batches) {
        if (batch.mode != GlyphMode::Color)
            continue;
        for (uint32_t index = batch.first_vertex; index < batch.first_vertex + batch.vertex_count;
             ++index) {
            auto &vertex = glyphs.vertices[index];
            vertex.red = vertex.green = vertex.blue = vertex.alpha;
        }
    }
}

} // namespace nkcanvas
