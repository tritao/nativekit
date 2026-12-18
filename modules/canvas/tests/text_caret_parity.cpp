// Sweeps hit tests across mixed-direction lines and lists the caret stops they land on, in order. That sequence
// depends on which graphemes a line holds and in what visual order, not on how wide they are, so the Skribidi engine
// and the web canvas engine must report the same one: this program runs as a native test and as a browser page.
#include "prepare/text_engine.h"

#include <cstdio>
#include <memory>
#include <string>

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
    // Each stop the sweep reaches, left to right: code-point offset, affinity, then the caret's direction.
    const char *expected;
};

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
};

std::string sweep(TextEngine &engine, const Case &test) {
    TextLayoutOptions options;
    options.font_size = 16.0f;
    options.wrap = TextWrapMode::None;
    options.direction = test.direction;
    TextLayoutResult layout;
    if (!engine.layout_utf8(test.text, 4096.0f, options, &layout) || layout.lines.size() != 1) return "no layout";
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
    return stops;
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
    for (const char *name : {"IBMPlexSans-Regular.ttf", "IBMPlexSansArabic-Regular.ttf",
                             "IBMPlexSansHebrew-Regular.ttf"})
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
    report(failures == 0 ? "passed" : "failed");
    return failures == 0 ? 0 : 1;
}
