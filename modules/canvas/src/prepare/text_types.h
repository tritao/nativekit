#ifndef NATIVEKIT_CANVAS_TEXT_TYPES_H
#define NATIVEKIT_CANVAS_TEXT_TYPES_H

#include <cstdint>

namespace nkcanvas {

// NativeKit-owned font family selector. Concrete text engines translate this
// value to their own font collection model.
enum class FontFamily : uint8_t {
    Default = 0,
    Emoji = 1,
    Monospace = 4,
    Serif = 5,
};

enum class FontStyle : uint8_t {
    Normal = 0,
    Italic = 1,
};

enum class TextWrapMode : uint8_t {
    None = 0,
    Word,
    WordCharacter,
};

enum class TextAlignment : uint8_t {
    Start = 0,
    Center,
    End,
};

enum class TextDirection : uint8_t {
    Auto = 0,
    Ltr,
    Rtl,
};

struct TextStyle {
    bool operator==(const TextStyle &) const = default;
    FontFamily family = FontFamily::Default;
    float font_size = 16.0f;
    float letter_spacing = 0.0f;
    uint16_t font_weight = 400;
    FontStyle font_style = FontStyle::Normal;
};

struct ParagraphStyle {
    bool operator==(const ParagraphStyle &) const = default;
    TextWrapMode wrap = TextWrapMode::WordCharacter;
    TextAlignment alignment = TextAlignment::Start;
    float line_height = 0.0f;
    uint32_t tab_width = 0;
    TextDirection direction = TextDirection::Auto;
    float first_line_indent = 0.0f;
};

using TextLayoutId = uint64_t;

} // namespace nkcanvas

#endif
