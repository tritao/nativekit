#ifndef NATIVEKIT_CANVAS_SYSTEM_FONTS_H
#define NATIVEKIT_CANVAS_SYSTEM_FONTS_H

#include <cstdint>
#include <string>
#include <vector>

namespace nkcanvas {

struct SystemFontFallback {
    std::string path;
    bool emoji = false;
    uint32_t script_tag = 0;
    // True when the font uses the COLR/CPAL color format supported by
    // Skribidi's color-glyph rasterizer. Fontconfig's generic color flag also
    // includes bitmap-only formats such as CBDT/CBLC.
    bool color = false;
    bool serif = false;
};

const std::vector<SystemFontFallback> &system_font_fallbacks();

/**
 * The files of the bold, italic and bold italic faces of the family the font at `path` belongs to,
 * those the platform has, so a weight or slant asked of a system family finds a real face. Empty
 * where the platform's candidates already hold a family's styles (Windows) or offers none.
 */
std::vector<std::string> system_font_styles(const std::string &path);

/** Ask the platform for fonts covering this scalar, in preference order. */
std::vector<SystemFontFallback> system_font_fallbacks_for_codepoint(uint32_t codepoint,
                                                                    bool monospace, bool emoji,
                                                                    bool serif = false);

} // namespace nkcanvas

#endif
