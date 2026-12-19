// Shaping runs in their one form, for both text engines.

#include "prepare/text_engine.h"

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
            static_cast<uint8_t>(run.font_style) > static_cast<uint8_t>(FontStyle::Italic))
            return false;
        next = run.end;
        TextShapingRun style = run;
        if (!merged.empty()) {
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
    if (merged.size() == 1) {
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

} // namespace nkcanvas
