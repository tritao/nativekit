// Sweeps hit tests across mixed-direction lines and lists the caret stops they land on, in order. That sequence
// depends on which graphemes a line holds and in what visual order, not on how wide they are, so the Skribidi engine
// and the web canvas engine must report the same one: this program runs as a native test and as a browser page.
// Lines of more than one weight, size or slant must stop alike too, and a line's paint runs must draw the same marks and
// lines over the same ranges, one quad for each visual piece a range makes.
#include "prepare/text_engine.h"

#include <cmath>
#include <cstdio>
#include <map>
#include <memory>
#include <string>
#include <tuple>

#ifdef __EMSCRIPTEN__
#include <emscripten.h>
#endif

#ifndef NKCANVAS_TEST_FONT_DIR
#error NKCANVAS_TEST_FONT_DIR is required
#endif

using namespace nkcanvas;

namespace {

struct Case {
    const char *text;
    TextDirection direction;
    // Each stop the sweep reaches, left to right: code-point offset, affinity, then the caret's direction. A case with
    // paint runs then lists, after " |", each mark (M) or line (D) range with its number of quads.
    const char *expected;
    TextShapingRuns runs = {};
    TextPaintRuns paint = {};
};

TextShapingRun styled(int32_t start, int32_t end, float size, uint16_t weight = 400,
                      FontStyle style = FontStyle::Normal) {
    TextShapingRun run;
    run.start = start;
    run.end = end;
    run.font_size = size;
    run.font_weight = weight;
    run.font_style = style;
    return run;
}

// An inline object of `width` by `height` at code point `at`.
TextShapingRun object(int32_t at, float width, float height) {
    TextShapingRun run = styled(at, at + 1, 16.0f);
    run.object_width = width;
    run.object_height = height;
    return run;
}

TextPaintRun painted(int32_t start, int32_t end, uint8_t flags) {
    TextPaintRun run;
    run.start = start;
    run.end = end;
    run.flags = flags;
    run.color = {200, 40, 40, 255};
    run.mark_color = {255, 230, 0, 255};
    return run;
}

const Case kCases[] = {
    {"abc \u05e9\u05dc\u05d5\u05dd def", TextDirection::Auto,
     "0:3:1 0:1:1 0:2:1 1:1:1 1:2:1 2:1:1 2:2:1 3:1:1 3:2:1 7:2:2 7:1:2 6:2:2 6:1:2 5:2:2 5:1:2 4:2:2 "
     "4:1:2 8:1:1 8:2:1 9:1:1 9:2:1 10:1:1 10:2:1 11:1:1 11:2:1 11:4:1"},
    {"\u05e9\u05dc\u05d5\u05dd abc \u05e2\u05d5\u05dc\u05dd", TextDirection::Auto,
     "12:4:2 12:2:2 12:1:2 11:2:2 11:1:2 10:2:2 10:1:2 9:2:2 9:1:2 8:2:2 8:1:2 5:1:1 5:2:1 6:1:1 6:2:1 "
     "7:1:1 7:2:1 4:2:2 4:1:2 3:2:2 3:1:2 2:2:2 2:1:2 1:2:2 1:1:2 0:2:2 0:1:2 0:3:2"},
    {"\u0645\u0631\u062d\u0628\u0627 123 abc", TextDirection::Auto,
     "12:4:2 10:1:1 10:2:1 11:1:1 11:2:1 12:1:1 12:2:1 9:2:2 9:1:2 6:1:1 6:2:1 7:1:1 7:2:1 8:1:1 8:2:1 "
     "5:2:2 5:1:2 4:2:2 4:1:2 3:2:2 3:1:2 2:2:2 2:1:2 1:2:2 1:1:2 0:2:2 0:1:2 0:3:2"},
    {"Hello, \u0645\u0631\u062d\u0628\u0627 \u0628\u0627\u0644\u0639\u0627\u0644\u0645!", TextDirection::Auto,
     "0:3:1 0:1:1 0:2:1 1:1:1 1:2:1 2:1:1 2:2:1 3:1:1 3:2:1 4:1:1 4:2:1 5:1:1 5:2:1 6:1:1 6:2:1 19:2:2 "
     "19:1:2 18:2:2 18:1:2 17:2:2 17:1:2 16:2:2 16:1:2 15:2:2 15:1:2 14:2:2 14:1:2 13:2:2 13:1:2 "
     "12:2:2 12:1:2 11:2:2 11:1:2 10:2:2 10:1:2 9:2:2 9:1:2 8:2:2 8:1:2 7:2:2 7:1:2 20:1:1 20:2:1 "
     "20:4:1"},
    {"x \u2014 \u05e9\u05dc\u05d5\u05dd \u2014 \u0645\u0631\u062d\u0628\u0627 \u2014 y", TextDirection::Auto,
     "0:3:1 0:1:1 0:2:1 1:1:1 1:2:1 2:1:1 2:2:1 3:1:1 3:2:1 15:2:2 15:1:2 14:2:2 14:1:2 13:2:2 13:1:2 "
     "12:2:2 12:1:2 11:2:2 11:1:2 10:2:2 10:1:2 9:2:2 9:1:2 8:2:2 8:1:2 7:2:2 7:1:2 6:2:2 6:1:2 5:2:2 "
     "5:1:2 4:2:2 4:1:2 16:1:1 16:2:1 17:1:1 17:2:1 18:1:1 18:2:1 19:1:1 19:2:1 19:4:1"},
    {"abc def", TextDirection::Rtl,
     "6:4:2 0:1:1 0:2:1 1:1:1 1:2:1 2:1:1 2:2:1 3:1:1 3:2:1 4:1:1 4:2:1 5:1:1 5:2:1 6:1:1 6:2:1 0:3:2"},
    // A bold word between regular ones.
    {"abc def ghi", TextDirection::Auto,
     "0:3:1 0:1:1 0:2:1 1:1:1 1:2:1 2:1:1 2:2:1 3:1:1 3:2:1 4:1:1 4:2:1 5:1:1 5:2:1 6:1:1 6:2:1 7:1:1 7:2:1 "
     "8:1:1 8:2:1 9:1:1 9:2:1 10:1:1 10:2:1 10:4:1",
     {styled(0, 4, 16.0f), styled(4, 7, 16.0f, 700), styled(7, 11, 16.0f)}},
    // Sizes change at the bidi boundaries and inside the right-to-left word.
    {"Hello \u05e9\u05dc\u05d5\u05dd big", TextDirection::Auto,
     "0:3:1 0:1:1 0:2:1 1:1:1 1:2:1 2:1:1 2:2:1 3:1:1 3:2:1 4:1:1 4:2:1 5:1:1 5:2:1 9:2:2 9:1:2 8:2:2 8:1:2 "
     "7:2:2 7:1:2 6:2:2 6:1:2 10:1:1 10:2:1 11:1:1 11:2:1 12:1:1 12:2:1 13:1:1 13:2:1 13:4:1",
     {styled(0, 6, 16.0f), styled(6, 8, 24.0f), styled(8, 10, 12.0f), styled(10, 14, 20.0f)}},
    // Slant and size change inside a word.
    {"wordsplit", TextDirection::Auto,
     "0:3:1 0:1:1 0:2:1 1:1:1 1:2:1 2:1:1 2:2:1 3:1:1 3:2:1 4:1:1 4:2:1 5:1:1 5:2:1 6:1:1 6:2:1 7:1:1 7:2:1 "
     "8:1:1 8:2:1 8:4:1",
     {styled(0, 4, 16.0f), styled(4, 9, 20.0f, 400, FontStyle::Italic)}},
    // Inline objects, two side by side and one in the right-to-left word, are one grapheme each.
    {"ab\ufffc\ufffccd \u05e9\u05dc\ufffc\u05d5\u05dd", TextDirection::Auto,
     "0:3:1 0:1:1 0:2:1 1:1:1 1:2:1 2:1:1 2:2:1 3:1:1 3:2:1 4:1:1 4:2:1 5:1:1 5:2:1 6:1:1 6:2:1 11:2:2 11:1:2 "
     "10:2:2 10:1:2 9:2:2 9:1:2 8:2:2 8:1:2 7:2:2 7:1:2 11:4:1",
     {styled(0, 2, 16.0f), object(2, 20.0f, 24.0f), object(3, 12.0f, 12.0f), styled(4, 9, 16.0f),
      object(9, 16.0f, 30.0f), styled(10, 12, 16.0f)}},
    // Paint runs split a line across its bidi runs and inside words: the stops are the plain line's, and a range
    // that crosses from one run into the next makes one piece.
    {"abc \u05e9\u05dc\u05d5\u05dd def", TextDirection::Auto,
     "0:3:1 0:1:1 0:2:1 1:1:1 1:2:1 2:1:1 2:2:1 3:1:1 3:2:1 7:2:2 7:1:2 6:2:2 6:1:2 5:2:2 5:1:2 4:2:2 4:1:2 "
     "8:1:1 8:2:1 9:1:1 9:2:1 10:1:1 10:2:1 11:1:1 11:2:1 11:4:1 | D6-10x4 M2-3x1 M3-6x2",
     {},
     {painted(1, 2, TextPaintColor), painted(2, 3, TextPaintColor | TextPaintMark), painted(3, 6, TextPaintMark),
      painted(6, 10, TextPaintUnderline | TextPaintStrikethrough | TextPaintColor)}},
};

std::string sweep(TextEngine &engine, const Case &test) {
    TextLayoutOptions options;
    options.font_size = 16.0f;
    options.wrap = TextWrapMode::None;
    options.direction = test.direction;
    TextLayoutResult layout;
    if (!engine.layout_utf8(test.text, 4096.0f, options, test.runs, &layout) || layout.lines.size() != 1)
        return "no layout";
    const float y = layout.bounds.y + layout.bounds.height * 0.5f;
    std::string stops;
    TextPosition last{-1, 0};
    uint8_t last_direction = 0;
    // Steps far finer than any grapheme's half, past both ends of the line.
    for (float x = layout.bounds.x - 8.0f; x <= layout.bounds.x + layout.bounds.width + 8.0f; x += 0.25f) {
        const TextPosition position = engine.hit_test(x, y);
        const uint8_t direction = engine.caret(position).direction;
        if (position.offset == last.offset && position.affinity == last.affinity && direction == last_direction)
            continue;
        if (!stops.empty()) stops += ' ';
        stops += std::to_string(position.offset) + ':' + std::to_string(position.affinity) + ':' +
                 std::to_string(direction);
        last = position;
        last_direction = direction;
    }
    if (test.paint.empty()) return stops;
    const auto glyphs = engine.published_glyphs(layout.id, 0.0f, 0.0f, 1.0f, GlyphMode::Alpha, {}, test.paint);
    if (!glyphs) return stops + " | no glyphs";
    // Each mark and line range, with its quads, which must lie within the line.
    std::map<std::tuple<char, int32_t, int32_t>, int> quads;
    const TextRect line = layout.lines.front().bounds;
    for (const auto &source : glyphs->source_ranges) {
        if (source.kind == GlyphQuadKind::Glyph) continue;
        ++quads[{source.kind == GlyphQuadKind::Mark ? 'M' : 'D', source.start, source.end}];
        for (uint32_t i = source.first_vertex; i < source.first_vertex + source.vertex_count; ++i) {
            const float y = glyphs->vertices[i].y;
            if (y < line.y - 0.01f || y > line.y + line.height + 0.01f) return stops + " | quad outside the line";
        }
    }
    stops += " |";
    for (const auto &[range, count] : quads)
        stops += ' ' + std::string(1, std::get<0>(range)) + std::to_string(std::get<1>(range)) + '-' +
                 std::to_string(std::get<2>(range)) + 'x' + std::to_string(count);
    return stops;
}

// Marks and lines on a paragraph of two lines of different sizes, each line published by itself as the UI publishes
// rows: each line's quads must lie within it, so a line below the first is decorated where it is drawn.
std::string two_lines(TextEngine &engine) {
    const char *text = "plain first\nbig second line";
    const TextShapingRuns runs = {styled(0, 12, 16.0f), styled(12, 15, 24.0f), styled(15, 27, 16.0f)};
    const TextPaintRuns paint = {painted(6, 11, TextPaintUnderline),
                                 painted(16, 22, TextPaintUnderline | TextPaintMark),
                                 painted(23, 27, TextPaintStrikethrough)};
    TextLayoutOptions options;
    options.font_size = 16.0f;
    options.wrap = TextWrapMode::None;
    TextLayoutResult layout;
    if (!engine.layout_utf8(text, 4096.0f, options, runs, &layout) || layout.lines.size() != 2) return "no layout";
    std::string counts;
    for (uint32_t index = 0; index < layout.lines.size(); ++index) {
        const TextRect line = layout.lines[index].bounds;
        const auto glyphs =
            engine.published_glyphs_for_line(layout.id, index, 0.0f, line.y, 1.0f, GlyphMode::Alpha, {}, paint);
        if (!glyphs) return "no glyphs";
        int marks = 0, decorations = 0;
        for (const auto &source : glyphs->source_ranges) {
            if (source.kind == GlyphQuadKind::Glyph) continue;
            ++(source.kind == GlyphQuadKind::Mark ? marks : decorations);
            for (uint32_t i = source.first_vertex; i < source.first_vertex + source.vertex_count; ++i) {
                const float y = glyphs->vertices[i].y;
                if (y < line.y - 0.01f || y > line.y + line.height + 0.01f)
                    return "a quad of line " + std::to_string(index) + " lies outside it";
            }
        }
        counts += (counts.empty() ? "" : " ") + std::to_string(index) + ":M" + std::to_string(marks) + "D" +
                  std::to_string(decorations);
    }
    return counts == "0:M0D1 1:M1D2" ? "" : "quads per line: " + counts;
}

// Colors that start and end inside words, over text prepared without them: either every glyph quad lies on one side of
// each end, so recoloring does, or the prepared text reports that it must be prepared again. Prepared with the colors,
// each quad has one.
std::string partial_colors(TextEngine &engine) {
    TextLayoutOptions options;
    options.font_size = 16.0f;
    options.wrap = TextWrapMode::None;
    TextLayoutResult layout;
    if (!engine.layout_utf8("plain words", 4096.0f, options, &layout)) return "no layout";
    const TextPaintRuns whole = {painted(0, 11, TextPaintColor)};
    const TextPaintRuns part = {painted(2, 4, TextPaintColor), painted(7, 11, TextPaintColor)};
    const auto publish = [&](const TextPaintRuns &paint) {
        return engine.published_glyphs(layout.id, 0.0f, 0.0f, 1.0f, GlyphMode::Alpha, {}, paint);
    };
    const auto crosses = [&](const PreparedGlyphs &glyphs) {
        for (const auto &source : glyphs.source_ranges)
            for (const int32_t end : {2, 4, 7})
                if (source.start < end && source.end > end) return true;
        return false;
    };
    const auto plain = publish({}), all = publish(whole), colored = publish(part);
    if (!plain || !all || !colored || plain->source_ranges.empty()) return "no glyphs";
    if (paint_runs_cut_glyphs(*plain, whole) || paint_runs_cut_glyphs(*all, {})) return "a color over all of it cuts it";
    if (paint_runs_cut_glyphs(*plain, part) != crosses(*plain)) return "a cut quad is not reported";
    if (crosses(*colored) || paint_runs_cut_glyphs(*colored, part)) return "a quad has two colors";
    return "";
}

// Where inline objects sit: each one's width, its top from the baseline and its height, and then the line's height, a
// tall object raising it. Objects centre on half the cap height of the text after them, else before them.
std::string object_boxes(TextEngine &engine) {
    const char *text = "Ab\ufffc cd \ufffc\ufffc";
    const TextShapingRuns runs = {styled(0, 2, 16.0f), object(2, 20.0f, 12.0f), styled(3, 7, 24.0f),
                                  object(7, 10.0f, 40.0f), object(8, 14.0f, 14.0f)};
    TextLayoutOptions options;
    options.font_size = 16.0f;
    options.wrap = TextWrapMode::None;
    TextLayoutResult layout;
    if (!engine.layout_utf8(text, 4096.0f, options, runs, &layout) || layout.lines.size() != 1 ||
        !layout.has_baseline)
        return "no layout";
    const auto rounded = [](float value) { return std::to_string(static_cast<int>(std::lround(value * 2.0f))); };
    std::string boxes;
    for (const int32_t at : {2, 7, 8}) {
        TextRect box;
        if (!engine.object_rect(at, box)) return "no object at " + std::to_string(at);
        boxes += rounded(box.width) + ',' + rounded(box.y - layout.baseline) + ',' + rounded(box.height) + ' ';
    }
    return boxes + rounded(layout.lines.front().bounds.height);
}

void report(const char *result) {
#ifdef __EMSCRIPTEN__
    EM_ASM({ document.documentElement.dataset.nkcanvasCaretParity = UTF8ToString($0); }, result);
#endif
    std::printf("%s\n", result);
}

} // namespace

int main() {
    auto fonts = std::make_shared<FontCollection>();
    for (const char *name : {"IBMPlexSans-Regular.ttf", "IBMPlexSans-Bold.ttf", "IBMPlexSans-Italic.ttf",
                             "IBMPlexSansArabic-Regular.ttf", "IBMPlexSansHebrew-Regular.ttf"})
        if (!fonts->add_font((std::string(NKCANVAS_TEST_FONT_DIR) + "/" + name).c_str())) {
            report("failed: font");
            return 1;
        }
    TextEngine engine(fonts);
    int failures = 0;
    for (const auto &test : kCases) {
        const std::string actual = sweep(engine, test);
        if (actual == test.expected) continue;
        ++failures;
        std::fprintf(stderr, "caret stops differ for \"%s\"\n  expected: %s\n  actual:   %s\n", test.text,
                     test.expected, actual.c_str());
    }
    const std::string lines = two_lines(engine);
    if (!lines.empty()) {
        ++failures;
        std::fprintf(stderr, "two-line paint: %s\n", lines.c_str());
    }
    const std::string colors = partial_colors(engine);
    if (!colors.empty()) {
        ++failures;
        std::fprintf(stderr, "partial colors: %s\n", colors.c_str());
    }
    const std::string boxes = object_boxes(engine);
    if (boxes != "40,-29,24 20,-57,80 28,-31,28 80") {
        ++failures;
        std::fprintf(stderr, "object boxes (half pixels): %s\n", boxes.c_str());
    }
    report(failures == 0 ? "passed" : "failed");
    return failures == 0 ? 0 : 1;
}
