// Browser Canvas 2D text backend for Emscripten (NKCANVAS_WEB_CANVAS_TEXT).
// Replaces HarfBuzz/Skribidi/libunibreak with CanvasRenderingContext2D measurement and run-level
// R8Mask rasterization into a shelf-packed atlas consumed by CanvasRenderer. SheenBidi resolves
// each line's runs into visual order, and carets follow Skribidi's positions, so both engines
// answer the same hit tests.

#include "prepare/text_engine.h"
#include "prepare/text_raster.h"

#include <SheenBidi/SheenBidi.h>
#include <emscripten/em_js.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <list>
#include <memory>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace {

// The browser side is JavaScript, which ClangFormat would read as C++.
// clang-format off
EM_JS(void, nkcanvas_canvas_register_font,
      (const char *family_ptr, int family_len, const uint8_t *data_ptr, int byte_len, int weight,
       int italic), {
          // A worker has its own font set, which its OffscreenCanvas draws with.
          var fonts = typeof document !== "undefined" ? document.fonts : globalThis.fonts;
          if (typeof FontFace === "undefined" || !fonts) return;
          var state = Module._nkuiText || (Module._nkuiText = {});
          if (!state.td) state.td = new TextDecoder("utf-8");
          var family = state.td.decode(HEAPU8.subarray(family_ptr, family_ptr + family_len));
          var copy = HEAPU8.slice(data_ptr, data_ptr + byte_len);
          try {
              var face = new FontFace(family, copy.buffer,
                                      {weight: String(weight), style: italic ? "italic" : "normal"});
              fonts.add(face);
              face.load().then(function() {
                  Module._nkuiFontEpoch = ((Module._nkuiFontEpoch || 0) + 1) | 0;
                  if (typeof Module["haxeonWake"] === "function") Module["haxeonWake"]();
              }).catch(function() {});
          } catch (e) {}
      });

EM_JS(uint32_t, nkcanvas_canvas_font_epoch, (), {
    return (Module._nkuiFontEpoch || 0) >>> 0;
});

// Writes the code point offset of each grapheme's start; -1 when the browser cannot segment.
EM_JS(int, nkcanvas_canvas_grapheme_starts, (const char *utf8_ptr, int utf8_len, int32_t *out, int max_count), {
    if (typeof Intl === "undefined" || typeof Intl.Segmenter !== "function") return -1;
    var state = Module._nkuiText || (Module._nkuiText = {});
    if (!state.td) state.td = new TextDecoder("utf-8");
    if (!state.graphemeSeg) state.graphemeSeg = new Intl.Segmenter(undefined, {granularity: "grapheme"});
    var text = state.td.decode(HEAPU8.subarray(utf8_ptr, utf8_ptr + utf8_len));
    var cp = 0;
    var count = 0;
    for (var seg of state.graphemeSeg.segment(text)) {
        if (count < max_count) HEAP32[(out >> 2) + count] = cp;
        ++count;
        for (var _ of seg.segment) ++cp;
    }
    return count;
});

// Writes each grapheme's left and right edge from the run's left and returns the run's width. With a document the run
// is laid out in a hidden span, in the run's direction: the browser's own shaped positions, which measuring prefixes
// cannot give once letters join. A worker has no layout, so there the edges come from measureText: a long
// left-to-right run of Latin-1 adds up cached character advances, scaled so it ends at the run's measured width, which
// is linear in its length; other runs take differences of measured prefix widths, which is quadratic but sees shaping.
// Returns a negative value when neither is available.
EM_JS(float, nkcanvas_canvas_grapheme_edges,
      (const char *font_ptr, int font_len, float letter_spacing, const char *text_ptr, int text_len, int rtl,
       const int32_t *starts, int count, float *out_left, float *out_right),
      {
          var dom = typeof document !== "undefined";
          if (dom ? !document.body : typeof OffscreenCanvas === "undefined") return -1;
          var state = Module._nkuiText || (Module._nkuiText = {});
          if (!state.td) state.td = new TextDecoder("utf-8");
          var font = state.td.decode(HEAPU8.subarray(font_ptr, font_ptr + font_len));
          var text = state.td.decode(HEAPU8.subarray(text_ptr, text_ptr + text_len));
          // Canvas2D draws HT/LF/FF/CR as U+0020; CSS white-space:pre would expand tabs to 8 spaces
          // and skew grapheme edges against the painted run.
          if (!state.wsRe) state.wsRe = new RegExp("[" + String.fromCharCode(9, 10, 12, 13) + "]", "g");
          var painted = text.replace(state.wsRe, " ");
          var units = [0];
          for (var ch of text) units.push(units[units.length - 1] + ch.length);
          if (!dom) {
              if (!state.ctx) {
                  state.canvas = new OffscreenCanvas(4, 4);
                  state.ctx = state.canvas.getContext("2d", {willReadFrequently: true});
                  state.font = "";
                  state.ls = 0;
              }
              var ctx = state.ctx;
              if (state.font !== font) {
                  ctx.font = font;
                  state.font = font;
              }
              if (state.ls !== letter_spacing) {
                  if ("letterSpacing" in ctx) ctx.letterSpacing = letter_spacing + "px";
                  state.ls = letter_spacing;
              }
              ctx.direction = rtl ? "rtl" : "ltr";
              var total = ctx.measureText(painted).width;
              // Printable Latin-1 neither joins, combines nor reorders, so its advances add up apart from kerning
              // and ligatures. The soft hyphen is left out: it paints only at a line break.
              var simple = !rtl && count > 64;
              for (var u = 0; simple && u < painted.length; ++u) {
                  var code = painted.charCodeAt(u);
                  simple = (code >= 32 && code < 127) || (code >= 160 && code < 256 && code !== 173);
              }
              if (simple) {
                  // A font that finishes loading changes what the same font string measures.
                  var epoch = Module._nkuiFontEpoch || 0;
                  if (!state.advances || state.advanceEpoch !== epoch || state.advances.size >= 64) {
                      state.advances = new Map();
                      state.advanceEpoch = epoch;
                  }
                  var key = letter_spacing + " " + font;
                  var cache = state.advances.get(key);
                  if (!cache) {
                      cache = new Float64Array(256).fill(-1);
                      state.advances.set(key, cache);
                  }
                  var ends = new Float64Array(count);
                  var sum = 0;
                  var at = 0;
                  for (var e = 0; e < count; ++e) {
                      var stop = units[e + 1 < count ? HEAP32[(starts >> 2) + e + 1] : units.length - 1];
                      for (; at < stop; ++at) {
                          var c = painted.charCodeAt(at);
                          // Tight letter spacing must not move an edge backwards.
                          if (cache[c] < 0) cache[c] = Math.max(0, ctx.measureText(painted.charAt(at)).width);
                          sum += cache[c];
                      }
                      ends[e] = sum;
                  }
                  var scale = sum > 0 ? total / sum : 0;
                  var left = 0;
                  for (var k = 0; k < count; ++k) {
                      var right = k + 1 < count ? ends[k] * scale : total;
                      HEAPF32[(out_left >> 2) + k] = left;
                      HEAPF32[(out_right >> 2) + k] = right;
                      left = right;
                  }
                  return total;
              }
              var before = 0;
              for (var g = 0; g < count; ++g) {
                  var end = g + 1 < count ? HEAP32[(starts >> 2) + g + 1] : units.length - 1;
                  // Joining or kerning can make a longer prefix narrower; edges stay ordered.
                  var after = g + 1 < count
                                  ? Math.max(before, ctx.measureText(painted.substring(0, units[end])).width)
                                  : Math.max(before, total);
                  HEAPF32[(out_left >> 2) + g] = rtl ? total - after : before;
                  HEAPF32[(out_right >> 2) + g] = rtl ? total - before : after;
                  before = after;
              }
              return total;
          }
          if (!state.edgeSpan) {
              var span = document.createElement("span");
              span.setAttribute("aria-hidden", "true");
              var style = span.style;
              style.position = "absolute";
              style.left = "-100000px";
              style.top = "0";
              style.visibility = "hidden";
              style.pointerEvents = "none";
              style.whiteSpace = "pre";
              style.unicodeBidi = "bidi-override";
              span.appendChild(document.createTextNode(""));
              document.body.appendChild(span);
              state.edgeSpan = span;
              state.edgeRange = document.createRange();
          }
          var span = state.edgeSpan;
          var node = span.firstChild;
          span.style.font = font;
          span.style.letterSpacing = letter_spacing + "px";
          span.style.direction = rtl ? "rtl" : "ltr";
          node.data = painted;
          var base = span.getBoundingClientRect();
          var range = state.edgeRange;
          for (var i = 0; i < count; ++i) {
              var a = HEAP32[(starts >> 2) + i];
              var b = i + 1 < count ? HEAP32[(starts >> 2) + i + 1] : units.length - 1;
              range.setStart(node, units[a]);
              range.setEnd(node, units[b]);
              var r = range.getBoundingClientRect();
              HEAPF32[(out_left >> 2) + i] = r.left - base.left;
              HEAPF32[(out_right >> 2) + i] = r.right - base.left;
          }
          return base.width;
      });

EM_JS(int, nkcanvas_canvas_word_range,
      (const char *utf8_ptr, int utf8_len, int cp_offset, int *out_start, int *out_end), {
          if (typeof Intl === "undefined" || typeof Intl.Segmenter !== "function") return 0;
          var state = Module._nkuiText || (Module._nkuiText = {});
          if (!state.td) state.td = new TextDecoder("utf-8");
          if (!state.wordSeg) state.wordSeg = new Intl.Segmenter(undefined, {granularity: "word"});
          var text = state.td.decode(HEAPU8.subarray(utf8_ptr, utf8_ptr + utf8_len));
          var cp = 0;
          for (var seg of state.wordSeg.segment(text)) {
              var len = 0;
              for (var _ of seg.segment) ++len;
              var next = cp + len;
              if (cp_offset < next) {
                  HEAP32[out_start >> 2] = cp;
                  HEAP32[out_end >> 2] = next;
                  return 1;
              }
              cp = next;
          }
          HEAP32[out_start >> 2] = cp;
          HEAP32[out_end >> 2] = cp;
          return 1;
      });

EM_JS(void, nkcanvas_canvas_measure_run,
      (const char *font_ptr, int font_len, float letter_spacing, const char *text_ptr, int text_len,
       float *out_width, float *out_ascent, float *out_descent),
      {
          var state = Module._nkuiText || (Module._nkuiText = {});
          if (!state.ctx) {
              var c = typeof document !== "undefined" ? document.createElement("canvas")
                                                      : new OffscreenCanvas(4, 4);
              c.width = 4;
              c.height = 4;
              state.canvas = c;
              state.ctx = c.getContext("2d", {willReadFrequently: true});
              state.font = "";
              state.ls = 0;
              state.td = new TextDecoder("utf-8");
          }
          var ctx = state.ctx;
          var font = state.td.decode(HEAPU8.subarray(font_ptr, font_ptr + font_len));
          if (state.font !== font) {
              ctx.font = font;
              state.font = font;
          }
          if (state.ls !== letter_spacing) {
              if ("letterSpacing" in ctx) ctx.letterSpacing = letter_spacing + "px";
              state.ls = letter_spacing;
          }
          var text = text_len > 0 ? state.td.decode(HEAPU8.subarray(text_ptr, text_ptr + text_len)) : "M";
          var m = ctx.measureText(text);
          var w = text_len > 0 ? m.width : 0;
          var asc = m.fontBoundingBoxAscent;
          var desc = m.fontBoundingBoxDescent;
          if (!(asc > 0)) asc = m.actualBoundingBoxAscent > 0 ? m.actualBoundingBoxAscent : 12;
          if (!(desc >= 0)) desc = m.actualBoundingBoxDescent >= 0 ? m.actualBoundingBoxDescent : 4;
          HEAPF32[out_width >> 2] = w;
          HEAPF32[out_ascent >> 2] = asc;
          HEAPF32[out_descent >> 2] = desc;
      });

EM_JS(int, nkcanvas_canvas_rasterize_run,
      (const char *font_ptr, int font_len, float letter_spacing, const char *text_ptr, int text_len, int rtl,
       float scale, int pad, uint8_t *out_alpha, int max_bytes, int *out_w, int *out_h,
       float *out_ox, float *out_oy),
      {
          var state = Module._nkuiText || (Module._nkuiText = {});
          if (!state.ctx) {
              var c = typeof document !== "undefined" ? document.createElement("canvas")
                                                      : new OffscreenCanvas(4, 4);
              c.width = 4;
              c.height = 4;
              state.canvas = c;
              state.ctx = c.getContext("2d", {willReadFrequently: true});
              state.font = "";
              state.ls = 0;
              state.td = new TextDecoder("utf-8");
          }
          var canvas = state.canvas;
          var ctx = state.ctx;
          var font = state.td.decode(HEAPU8.subarray(font_ptr, font_ptr + font_len));
          var text = state.td.decode(HEAPU8.subarray(text_ptr, text_ptr + text_len));
          ctx.setTransform(1, 0, 0, 1, 0, 0);
          if (state.font !== font) {
              ctx.font = font;
              state.font = font;
          }
          if (state.ls !== letter_spacing) {
              if ("letterSpacing" in ctx) ctx.letterSpacing = letter_spacing + "px";
              state.ls = letter_spacing;
          }
          // A run is one bidi level, drawn in its own direction from its left edge.
          ctx.direction = rtl ? "rtl" : "ltr";
          ctx.textAlign = "left";
          var m = ctx.measureText(text);
          var leftPx = Math.ceil(Math.max(0, (m.actualBoundingBoxLeft || 0) * scale)) + pad;
          var rightPx = Math.ceil(Math.max(m.width, m.actualBoundingBoxRight || m.width) * scale) + pad;
          var ascVal = Math.max(m.actualBoundingBoxAscent || 0, m.fontBoundingBoxAscent || 0);
          var descVal = Math.max(m.actualBoundingBoxDescent || 0, m.fontBoundingBoxDescent || 0);
          if (!(ascVal > 0)) ascVal = 14;
          if (!(descVal >= 0)) descVal = 4;
          var ascPx = Math.ceil(ascVal * scale) + pad;
          var descPx = Math.ceil(descVal * scale) + pad;
          var w = Math.max(1, leftPx + rightPx);
          var h = Math.max(1, ascPx + descPx);
          if (w * h > max_bytes) {
              w = Math.min(w, Math.floor(max_bytes / Math.max(1, h)));
              if (w < 1) return 0;
          }
          if (canvas.width < w || canvas.height < h) {
              canvas.width = Math.max(canvas.width, w);
              canvas.height = Math.max(canvas.height, h);
              // Resizing resets canvas context state.
              ctx.font = font;
              state.font = font;
              if ("letterSpacing" in ctx) ctx.letterSpacing = letter_spacing + "px";
              state.ls = letter_spacing;
          }
          ctx.setTransform(1, 0, 0, 1, 0, 0);
          ctx.clearRect(0, 0, w, h);
          ctx.setTransform(scale, 0, 0, scale, leftPx, ascPx);
          ctx.fillStyle = "#fff";
          ctx.direction = rtl ? "rtl" : "ltr";
          ctx.textAlign = "left";
          ctx.textBaseline = "alphabetic";
          ctx.fillText(text, 0, 0);
          var data = ctx.getImageData(0, 0, w, h).data;
          var n = w * h;
          for (var i = 0; i < n; ++i) {
              HEAPU8[out_alpha + i] = data[(i << 2) + 3];
          }
          HEAP32[out_w >> 2] = w;
          HEAP32[out_h >> 2] = h;
          HEAPF32[out_ox >> 2] = -leftPx / scale;
          HEAPF32[out_oy >> 2] = -ascPx / scale;
          return 1;
      });
// clang-format on

constexpr int32_t kAtlasSize = 1024;
constexpr int32_t kMaxAtlasPages = 8;
constexpr int32_t kAtlasPad = 1;
constexpr int32_t kRunScratchBytes = 1024 * 256;
constexpr std::size_t kMaxMeasureCache = 4096;
// The side of the block of full coverage that marks and lines sample.
constexpr int32_t kSolidBlock = 4;

struct Utf8Text {
    std::string utf8;
    std::vector<uint32_t> codepoints;
    std::vector<std::size_t> byte_offsets; // size = codepoints.size() + 1

    void set(const char *text) {
        utf8 = text ? text : "";
        codepoints.clear();
        byte_offsets.clear();
        const std::size_t n = utf8.size();
        std::size_t i = 0;
        while (i < n) {
            byte_offsets.push_back(i);
            const uint8_t c = static_cast<uint8_t>(utf8[i]);
            uint32_t cp = c;
            std::size_t len = 1;
            if ((c & 0x80u) == 0) {
                cp = c;
            } else if ((c & 0xE0u) == 0xC0u && i + 1 < n) {
                cp = ((c & 0x1Fu) << 6) | (static_cast<uint8_t>(utf8[i + 1]) & 0x3Fu);
                len = 2;
            } else if ((c & 0xF0u) == 0xE0u && i + 2 < n) {
                cp = ((c & 0x0Fu) << 12) | ((static_cast<uint8_t>(utf8[i + 1]) & 0x3Fu) << 6) |
                     (static_cast<uint8_t>(utf8[i + 2]) & 0x3Fu);
                len = 3;
            } else if ((c & 0xF8u) == 0xF0u && i + 3 < n) {
                cp = ((c & 0x07u) << 18) | ((static_cast<uint8_t>(utf8[i + 1]) & 0x3Fu) << 12) |
                     ((static_cast<uint8_t>(utf8[i + 2]) & 0x3Fu) << 6) |
                     (static_cast<uint8_t>(utf8[i + 3]) & 0x3Fu);
                len = 4;
            }
            codepoints.push_back(cp);
            i += len;
        }
        byte_offsets.push_back(n);
    }

    int32_t count() const { return static_cast<int32_t>(codepoints.size()); }

    std::size_t byte_at(int32_t cp_index) const {
        if (cp_index <= 0)
            return 0;
        if (cp_index >= count())
            return utf8.size();
        return byte_offsets[static_cast<std::size_t>(cp_index)];
    }
};

bool is_whitespace_cp(uint32_t cp) {
    return cp == ' ' || cp == '\t' || cp == '\n' || cp == '\r' || cp == 0x00A0u;
}

bool is_word_cp(uint32_t cp) {
    return (cp >= '0' && cp <= '9') || (cp >= 'A' && cp <= 'Z') || (cp >= 'a' && cp <= 'z') ||
           cp == '_' || cp >= 0x00C0u;
}

bool is_hard_break_cp(uint32_t cp) {
    return cp == '\n' || cp == '\r';
}

uint16_t read16(const uint8_t *p) {
    return static_cast<uint16_t>((p[0] << 8) | p[1]);
}
uint32_t read32(const uint8_t *p) {
    return (static_cast<uint32_t>(p[0]) << 24) | (static_cast<uint32_t>(p[1]) << 16) |
           (static_cast<uint32_t>(p[2]) << 8) | p[3];
}

// The offset of the table `tag` in a font file (the first font of a collection), or 0.
std::size_t font_table(const std::vector<uint8_t> &font, uint32_t tag) {
    const uint8_t *d = font.data();
    const std::size_t n = font.size();
    const auto fits = [n](std::size_t offset, std::size_t length) {
        return offset <= n && length <= n - offset;
    };
    std::size_t base = 0;
    if (fits(0, 16) && read32(d) == 0x74746366u)
        base = read32(d + 12); // 'ttcf': its first font
    if (!fits(base, 12))
        return 0;
    for (uint16_t i = 0, count = read16(d + base + 4); i < count; ++i) {
        const std::size_t record = base + 12 + 16u * i;
        if (!fits(record, 16))
            return 0;
        if (read32(d + record) == tag)
            return read32(d + record + 8);
    }
    return 0;
}

// Where a face draws its lines, in ems, positive downward from the baseline, as Skribidi reads them
// through HarfBuzz; a line's offset is its top edge, a strikeout's its middle.
struct DecorationMetrics {
    float underline_offset = 0.1f;
    float underline_size = 0.05f;
    float strikeout_offset = -0.3f;
    float strikeout_size = 0.05f;
};

// What a face declares about itself, as Skribidi reads it: its family name, weight, slant and
// lines.
struct FaceTraits {
    std::string family;
    uint16_t weight = 400;
    bool italic = false;
    DecorationMetrics decoration;
    // The height of its capitals in ems, which inline objects centre on half of; HarfBuzz's
    // fallback without one.
    float cap_height = 0.7f;
};

FaceTraits font_traits(const std::vector<uint8_t> &font) {
    FaceTraits traits;
    const uint8_t *d = font.data();
    const std::size_t n = font.size();
    const auto fits = [n](std::size_t offset, std::size_t length) {
        return offset <= n && length <= n - offset;
    };
    const auto signed16 = [](const uint8_t *p) {
        return static_cast<float>(static_cast<int16_t>(read16(p)));
    };
    float upem = 0.0f;
    if (const std::size_t head = font_table(font, 0x68656164u); head && fits(head, 20)) // 'head'
        upem = static_cast<float>(read16(d + head + 18));
    if (const std::size_t os2 = font_table(font, 0x4F532F32u); os2 && fits(os2, 64)) { // 'OS/2'
        const uint16_t weight = read16(d + os2 + 4);
        if (weight >= 1 && weight <= 1000)
            traits.weight = weight;
        traits.italic = (read16(d + os2 + 62) & 0x0201u) != 0; // ITALIC or OBLIQUE
        if (upem > 0.0f) {
            traits.decoration.strikeout_size = signed16(d + os2 + 26) / upem;
            traits.decoration.strikeout_offset = -signed16(d + os2 + 28) / upem;
            // sCapHeight, from version 2 of the table on.
            if (read16(d + os2) >= 2 && fits(os2, 90) && signed16(d + os2 + 88) > 0.0f)
                traits.cap_height = signed16(d + os2 + 88) / upem;
        }
    } else if (const std::size_t head = font_table(font, 0x68656164u); head && fits(head, 46)) {
        traits.italic = (read16(d + head + 44) & 0x2u) != 0; // macStyle italic
    }
    if (const std::size_t post = font_table(font, 0x706F7374u);
        post && fits(post, 12) && upem > 0.0f) { // 'post'
        traits.decoration.underline_offset = -signed16(d + post + 8) / upem;
        traits.decoration.underline_size = signed16(d + post + 10) / upem;
    }
    // The typographic family (name 16) groups a family's weights; else the legacy family (1).
    const std::size_t name = font_table(font, 0x6E616D65u); // 'name'
    if (!name || !fits(name, 6))
        return traits;
    const std::size_t strings = name + read16(d + name + 4);
    for (const uint16_t wanted : {uint16_t{16}, uint16_t{1}}) {
        for (uint16_t i = 0, count = read16(d + name + 2); i < count; ++i) {
            const std::size_t record = name + 6 + 12u * i;
            if (!fits(record, 12))
                break;
            const uint16_t platform = read16(d + record), id = read16(d + record + 6);
            const uint16_t length = read16(d + record + 8);
            const std::size_t text = strings + read16(d + record + 10);
            if (id != wanted || !fits(text, length) ||
                (platform != 3 && platform != 0 && platform != 1))
                continue;
            std::string family;
            if (platform == 1) {
                family.assign(reinterpret_cast<const char *>(d + text), length);
            } else {
                for (std::size_t at = 0; at + 1 < length; at += 2) {
                    const uint16_t unit = read16(d + text + at);
                    if (unit < 0x80)
                        family.push_back(static_cast<char>(unit));
                    else
                        family.push_back('_'); // a CSS family name only needs to group faces
                }
            }
            if (!family.empty()) {
                traits.family = std::move(family);
                return traits;
            }
        }
    }
    return traits;
}

// The code point ranges a font's character map covers, sorted and merged; empty when it has no
// readable Unicode map.
std::vector<std::pair<uint32_t, uint32_t>> font_coverage(const std::vector<uint8_t> &font) {
    std::vector<std::pair<uint32_t, uint32_t>> ranges;
    const uint8_t *d = font.data();
    const std::size_t n = font.size();
    const auto fits = [n](std::size_t offset, std::size_t length) {
        return offset <= n && length <= n - offset;
    };
    const std::size_t cmap = font_table(font, 0x636D6170u); // 'cmap'
    if (!cmap || !fits(cmap, 4))
        return ranges;
    std::size_t best = 0;
    int best_rank = 0;
    for (uint16_t i = 0, count = read16(d + cmap + 2); i < count; ++i) {
        const std::size_t record = cmap + 4 + 8u * i;
        if (!fits(record, 8))
            break;
        const uint16_t platform = read16(d + record), encoding = read16(d + record + 2);
        const std::size_t table = cmap + read32(d + record + 4);
        if (!fits(table, 2))
            continue;
        const uint16_t format = read16(d + table);
        const bool unicode = platform == 0 || (platform == 3 && (encoding == 1 || encoding == 10));
        const int rank = !unicode ? 0 : format == 12 ? 2 : format == 4 ? 1 : 0;
        if (rank > best_rank) {
            best_rank = rank;
            best = table;
        }
    }
    if (best_rank == 2 && fits(best, 16)) {
        for (uint32_t g = 0, groups = read32(d + best + 12); g < groups; ++g) {
            const std::size_t group = best + 16 + 12u * g;
            if (!fits(group, 12))
                break;
            ranges.emplace_back(read32(d + group), read32(d + group + 4));
        }
    } else if (best_rank == 1 && fits(best, 14)) {
        const std::size_t segments = read16(d + best + 6) / 2u;
        const std::size_t ends = best + 14, starts = ends + 2 * segments + 2;
        if (!fits(starts, 2 * segments))
            return ranges;
        for (std::size_t i = 0; i < segments; ++i) {
            const uint16_t start = read16(d + starts + 2 * i), end = read16(d + ends + 2 * i);
            if (start != 0xFFFFu && start <= end)
                ranges.emplace_back(start, end);
        }
    }
    std::sort(ranges.begin(), ranges.end());
    std::vector<std::pair<uint32_t, uint32_t>> merged;
    for (const auto &range : ranges) {
        if (!merged.empty() && range.first <= merged.back().second + 1)
            merged.back().second = std::max(merged.back().second, range.second);
        else
            merged.push_back(range);
    }
    return merged;
}

uint64_t mix64(uint64_t seed, uint64_t value) {
    return seed ^ (value + 0x9e3779b97f4a7c15ull + (seed << 6) + (seed >> 2));
}

nkcanvas::AtlasTextureIdSequence &atlas_id_sequence() {
    static nkcanvas::AtlasTextureIdSequence seq;
    return seq;
}

struct CachedMeasure {
    float width = 0.0f;
    float ascent = 12.0f;
    float descent = 4.0f;
};

struct AtlasPage {
    nkcanvas::AtlasTextureId id;
    uint32_t generation = 1;
    uint64_t dirty_epoch = 0;
    std::shared_ptr<const void> owner;
    std::vector<uint8_t> pixels;
    int32_t cursor_x = 0;
    int32_t cursor_y = 0;
    int32_t shelf_h = 0;
    bool dirty = false;
    int32_t dirty_x0 = kAtlasSize;
    int32_t dirty_y0 = kAtlasSize;
    int32_t dirty_x1 = 0;
    int32_t dirty_y1 = 0;

    void init() {
        id = atlas_id_sequence().allocate();
        generation = 1;
        dirty_epoch = 1;
        owner = std::make_shared<int>(1);
        pixels.assign(static_cast<std::size_t>(kAtlasSize) * kAtlasSize, 0);
        reset_packer();
        dirty = true;
        dirty_x0 = 0;
        dirty_y0 = 0;
        dirty_x1 = kAtlasSize;
        dirty_y1 = kAtlasSize;
    }

    void reset_packer() {
        cursor_x = 1;
        cursor_y = 1;
        shelf_h = 0;
    }

    bool allocate(int32_t w, int32_t h, int32_t &out_x, int32_t &out_y) {
        if (w + 2 > kAtlasSize || h + 2 > kAtlasSize)
            return false;
        if (cursor_x + w + 1 > kAtlasSize) {
            cursor_x = 1;
            cursor_y += shelf_h + 1;
            shelf_h = 0;
        }
        if (cursor_y + h + 1 > kAtlasSize)
            return false;
        out_x = cursor_x;
        out_y = cursor_y;
        cursor_x += w + 1;
        if (h > shelf_h)
            shelf_h = h;
        return true;
    }

    void mark_dirty(int32_t x, int32_t y, int32_t w, int32_t h) {
        if (!dirty) {
            dirty = true;
            dirty_x0 = x;
            dirty_y0 = y;
            dirty_x1 = x + w;
            dirty_y1 = y + h;
        } else {
            dirty_x0 = std::min(dirty_x0, x);
            dirty_y0 = std::min(dirty_y0, y);
            dirty_x1 = std::max(dirty_x1, x + w);
            dirty_y1 = std::max(dirty_y1, y + h);
        }
        ++dirty_epoch;
    }
};

// A run's raster, w by h texels, in the atlas as columns of at most one page's width: a run wider
// than a page (a long line at a high device pixel ratio) is cut into slices, each on a page of its
// own or beside others.
struct RunSlice {
    uint8_t page_index = 0;
    uint32_t generation = 0;
    int32_t column = 0; // the slice's first column in the run's raster
    int32_t x = 0;
    int32_t y = 0;
    int32_t w = 0;
};

struct CachedRun {
    std::vector<RunSlice> slices;
    int32_t w = 0;
    int32_t h = 0;
    float ox = 0.0f;
    float oy = 0.0f;

    bool on_page(std::size_t index) const {
        return std::any_of(slices.begin(), slices.end(),
                           [&](const RunSlice &slice) { return slice.page_index == index; });
    }
};

// Shared across all TextEngine instances using a FontCollection so separate layouts share atlas
// pages, run/measure caches, and the rasterization scratch buffer.
struct SharedWebAtlas {
    uint32_t observed_font_epoch = 0;
    uint64_t atlas_generation_key = 1;
    std::vector<AtlasPage> pages;
    std::unordered_map<std::string, CachedRun> run_cache;
    std::unordered_map<std::string, CachedMeasure> measure_cache;
    // Allocated lazily on the first rasterize_or_get() so unused font collections pay 0 bytes.
    std::vector<uint8_t> scratch_alpha;
    std::size_t next_recycle_page = 0;

    SharedWebAtlas() : observed_font_epoch(nkcanvas_canvas_font_epoch()) {}

    void sync_font_epoch() {
        const uint32_t epoch = nkcanvas_canvas_font_epoch();
        if (epoch == observed_font_epoch)
            return;
        observed_font_epoch = epoch;
        measure_cache.clear();
        run_cache.clear();
        next_recycle_page = 0;
        for (auto &page : pages) {
            ++page.generation;
            std::fill(page.pixels.begin(), page.pixels.end(), 0);
            page.reset_packer();
            page.dirty = false;
            page.mark_dirty(0, 0, kAtlasSize, kAtlasSize);
        }
        ++atlas_generation_key;
    }

    CachedMeasure measure(const std::string &font_css, float letter_spacing, const char *utf8_ptr,
                          std::size_t utf8_len) {
        sync_font_epoch();
        std::string key;
        key.reserve(font_css.size() + utf8_len + 12);
        key.append(font_css);
        key.push_back('\0');
        const int32_t ls_key = static_cast<int32_t>(std::lround(letter_spacing * 64.0f));
        key.append(reinterpret_cast<const char *>(&ls_key), sizeof(ls_key));
        key.append(utf8_ptr, utf8_len);
        auto it = measure_cache.find(key);
        if (it != measure_cache.end())
            return it->second;
        if (measure_cache.size() >= kMaxMeasureCache)
            measure_cache.clear();
        CachedMeasure m{};
        nkcanvas_canvas_measure_run(font_css.c_str(), static_cast<int>(font_css.size()),
                                    letter_spacing, utf8_ptr, static_cast<int>(utf8_len), &m.width,
                                    &m.ascent, &m.descent);
        measure_cache.emplace(std::move(key), m);
        return m;
    }

    // Finds room for the slice, h texels tall (each at most a page's size less its padding): on a
    // page with room, else on a new page while there may be more, else on the next page in
    // round-robin order recycled with a new generation, which drops the runs on it.
    bool place(RunSlice &slice, int32_t h) {
        for (std::size_t i = 0; i < pages.size(); ++i)
            if (pages[i].allocate(slice.w, h, slice.x, slice.y)) {
                slice.page_index = static_cast<uint8_t>(i);
                slice.generation = pages[i].generation;
                return true;
            }
        std::size_t index = 0;
        if (static_cast<int32_t>(pages.size()) < kMaxAtlasPages) {
            pages.emplace_back();
            pages.back().init();
            index = pages.size() - 1;
        } else {
            index = next_recycle_page % pages.size();
            next_recycle_page = (index + 1) % pages.size();
            auto &page = pages[index];
            ++page.generation;
            std::fill(page.pixels.begin(), page.pixels.end(), 0);
            page.reset_packer();
            page.dirty = false;
            page.mark_dirty(0, 0, kAtlasSize, kAtlasSize);
            for (auto it = run_cache.begin(); it != run_cache.end();) {
                if (it->second.on_page(index))
                    it = run_cache.erase(it);
                else
                    ++it;
            }
        }
        ++atlas_generation_key;
        if (!pages[index].allocate(slice.w, h, slice.x, slice.y))
            return false;
        slice.page_index = static_cast<uint8_t>(index);
        slice.generation = pages[index].generation;
        return true;
    }

    const CachedRun *rasterize_or_get(const std::string &font_css, float letter_spacing,
                                      const char *utf8_ptr, std::size_t utf8_len, bool rtl,
                                      nkcanvas::TextRasterScale scale,
                                      bool *out_cache_miss = nullptr,
                                      bool *out_rasterized = nullptr) {
        if (out_cache_miss)
            *out_cache_miss = false;
        if (out_rasterized)
            *out_rasterized = false;
        sync_font_epoch();
        if (utf8_len == 0)
            return nullptr;
        std::string key;
        key.reserve(font_css.size() + utf8_len + 16);
        key.append(font_css);
        key.push_back('\0');
        const int32_t ls_key = static_cast<int32_t>(std::lround(letter_spacing * 64.0f));
        key.append(reinterpret_cast<const char *>(&ls_key), sizeof(ls_key));
        key.append(reinterpret_cast<const char *>(&scale.key), sizeof(scale.key));
        key.push_back(rtl ? 'r' : 'l');
        key.append(utf8_ptr, utf8_len);
        auto found = run_cache.find(key);
        if (found != run_cache.end()) {
            const auto &run = found->second;
            if (std::all_of(run.slices.begin(), run.slices.end(), [&](const RunSlice &slice) {
                    return slice.page_index < pages.size() &&
                           pages[slice.page_index].generation == slice.generation;
                }))
                return &run;
            run_cache.erase(found);
        }

        if (out_cache_miss)
            *out_cache_miss = true;
        if (scratch_alpha.empty())
            scratch_alpha.assign(kRunScratchBytes, 0);
        int w = 0, h = 0;
        float ox = 0.0f, oy = 0.0f;
        if (!nkcanvas_canvas_rasterize_run(
                font_css.c_str(), static_cast<int>(font_css.size()), letter_spacing, utf8_ptr,
                static_cast<int>(utf8_len), rtl ? 1 : 0, scale.value, kAtlasPad,
                scratch_alpha.data(), static_cast<int>(scratch_alpha.size()), &w, &h, &ox, &oy))
            return nullptr;
        // A raster taller than a page can never be placed: refused before any page is added or
        // recycled, so trying again changes nothing in the atlas.
        if (w <= 0 || h <= 0 || h + 2 > kAtlasSize)
            return nullptr;

        CachedRun run{};
        run.w = w;
        run.h = h;
        run.ox = ox;
        run.oy = oy;
        // Recycling a page for a later slice can drop earlier ones placed there: the run is placed
        // again, once, on the newly freed space.
        const auto current = [&] {
            return std::all_of(run.slices.begin(), run.slices.end(), [&](const RunSlice &slice) {
                return slice.page_index < pages.size() &&
                       pages[slice.page_index].generation == slice.generation;
            });
        };
        for (int attempt = 0; attempt < 2 && (run.slices.empty() || !current()); ++attempt) {
            run.slices.clear();
            for (int32_t column = 0; column < w;) {
                RunSlice slice{};
                slice.column = column;
                slice.w = std::min(w - column, kAtlasSize - 2);
                if (!place(slice, h))
                    return nullptr;
                run.slices.push_back(slice);
                column += slice.w;
            }
        }
        if (!current())
            return nullptr;
        for (const auto &slice : run.slices) {
            auto &page = pages[slice.page_index];
            for (int row = 0; row < h; ++row)
                std::memcpy(page.pixels.data() +
                                static_cast<std::size_t>(slice.y + row) * kAtlasSize + slice.x,
                            scratch_alpha.data() + static_cast<std::size_t>(row) * w + slice.column,
                            static_cast<std::size_t>(slice.w));
            page.mark_dirty(slice.x, slice.y, slice.w, h);
        }
        if (out_rasterized)
            *out_rasterized = true;
        auto [it, _] = run_cache.emplace(std::move(key), run);
        return &it->second;
    }

    // A block of full coverage in the atlas: marks and lines sample its middle, so they are drawn
    // with the glyphs, in their batches, as the native engine draws them.
    const CachedRun *solid_block() {
        sync_font_epoch();
        // No run's key starts with a NUL: each starts with its CSS font.
        static const std::string key("\0solid", 6);
        auto found = run_cache.find(key);
        if (found != run_cache.end()) {
            const auto &slice = found->second.slices.front();
            if (slice.page_index < pages.size() &&
                pages[slice.page_index].generation == slice.generation)
                return &found->second;
            run_cache.erase(found);
        }
        RunSlice slice{};
        slice.w = kSolidBlock;
        if (!place(slice, kSolidBlock))
            return nullptr;
        auto &page = pages[slice.page_index];
        for (int32_t row = 0; row < kSolidBlock; ++row)
            std::memset(page.pixels.data() + static_cast<std::size_t>(slice.y + row) * kAtlasSize +
                            slice.x,
                        255, kSolidBlock);
        page.mark_dirty(slice.x, slice.y, kSolidBlock, kSolidBlock);
        CachedRun run{};
        run.w = kSolidBlock;
        run.h = kSolidBlock;
        run.slices.push_back(slice);
        return &run_cache.emplace(key, std::move(run)).first->second;
    }
};

} // namespace

namespace nkcanvas {

struct FontCollection::State {
    struct Face {
        FontFamily family = FontFamily::Default;
        // The CSS family its files are registered under.
        std::string name;
        // The family name the files declare, which groups their weights and styles.
        std::string source_family;
        std::vector<std::pair<uint32_t, uint32_t>> coverage;
        // Each file's weight, slant and lines.
        struct Style {
            uint16_t weight = 400;
            bool italic = false;
            DecorationMetrics decoration;
            float cap_height = 0.7f;
        };
        std::vector<Style> styles;

        // The lines of the style the browser draws a weight and slant with.
        DecorationMetrics decoration(uint16_t weight, bool italic) const {
            const Style *best = style_for(weight, italic);
            return best ? best->decoration : DecorationMetrics{};
        }

        // The cap height, in ems, of the style the browser draws a weight and slant with.
        float cap_height(uint16_t weight, bool italic) const {
            const Style *best = style_for(weight, italic);
            return best ? best->cap_height : FaceTraits{}.cap_height;
        }

        // The style the browser draws a weight and slant with: the slant first, then the nearest
        // weight, as CSS matches them.
        const Style *style_for(uint16_t weight, bool italic) const {
            const Style *best = nullptr;
            const auto distance = [weight](const Style &style) {
                const int diff = static_cast<int>(style.weight) - static_cast<int>(weight);
                // CSS prefers lighter faces below 400 and heavier ones above 500.
                const bool preferred = weight > 500 ? diff >= 0 : weight < 400 ? diff <= 0 : true;
                return std::abs(diff) + (preferred ? 0 : 1000);
            };
            for (const auto &style : styles)
                if (!best || (style.italic == italic) > (best->italic == italic) ||
                    ((style.italic == italic) == (best->italic == italic) &&
                     distance(style) < distance(*best)))
                    best = &style;
            return best;
        }

        void add_coverage(const std::vector<std::pair<uint32_t, uint32_t>> &ranges) {
            coverage.insert(coverage.end(), ranges.begin(), ranges.end());
            std::sort(coverage.begin(), coverage.end());
            std::vector<std::pair<uint32_t, uint32_t>> merged;
            for (const auto &range : coverage) {
                if (!merged.empty() && range.first <= merged.back().second + 1)
                    merged.back().second = std::max(merged.back().second, range.second);
                else
                    merged.push_back(range);
            }
            coverage = std::move(merged);
        }

        bool covers(uint32_t cp) const {
            const auto after = std::upper_bound(
                coverage.begin(), coverage.end(), cp,
                [](uint32_t value, const auto &range) { return value < range.first; });
            return after != coverage.begin() && cp <= (after - 1)->second;
        }
    };

    uint64_t generation = 1;
    uint32_t load_count = 0;
    // Registered faces in registration order: a family's text tries its own faces first, as
    // Skribidi does.
    std::vector<Face> faces;
    uint32_t next_font_id = 1;
    SharedWebAtlas atlas;

    // The faces a family's text falls back through before the system's fonts, in the order the
    // browser tries them.
    std::vector<const Face *> fallback(FontFamily family) const {
        std::vector<const Face *> out;
        const auto append = [&](FontFamily wanted) {
            for (const auto &face : faces)
                if (face.family == wanted)
                    out.push_back(&face);
        };
        switch (family) {
        case FontFamily::Monospace:
            append(FontFamily::Monospace);
            break;
        case FontFamily::Emoji:
            append(FontFamily::Emoji);
            append(FontFamily::Default);
            break;
        case FontFamily::Default:
        default:
            append(FontFamily::Default);
            append(FontFamily::Emoji);
            break;
        }
        return out;
    }

    // The CSS font's style, weight and size, before its families.
    static std::string face_prefix(const TextLayoutOptions &options) {
        char buf[48];
        std::snprintf(buf, sizeof(buf), "%s%u %.3fpx ",
                      options.font_style == FontStyle::Italic ? "italic " : "",
                      static_cast<unsigned>(options.font_weight), options.font_size);
        return buf;
    }

    static const char *system_fonts(FontFamily family) {
        switch (family) {
        case FontFamily::Monospace:
            return "ui-monospace, SFMono-Regular, Menlo, Consolas, monospace";
        case FontFamily::Serif:
            return "Georgia, \"Times New Roman\", Times, serif";
        case FontFamily::Emoji:
            return "\"Apple Color Emoji\", \"Segoe UI Emoji\", \"Noto Color Emoji\", sans-serif";
        case FontFamily::Default:
        default:
            return "system-ui, -apple-system, BlinkMacSystemFont, \"Segoe UI\", Roboto, sans-serif";
        }
    }

    std::string css_font(const TextLayoutOptions &options) const {
        const FontFamily family = options.family;
        std::string out = face_prefix(options);
        for (const auto *face : fallback(family))
            out += "\"" + face->name + "\", ";
        out += system_fonts(family);
        if (family == FontFamily::Monospace || family == FontFamily::Serif) {
            // Past the system's role font, text the app's other faces cover still finds them.
            for (const auto &face : faces)
                if (face.family != family)
                    out += ", \"" + face.name + "\"";
        }
        return out;
    }

    // One face alone, or the system's fonts when face is null: what a line's metrics are measured
    // with.
    std::string face_font(const Face *face, const TextLayoutOptions &options) const {
        return face_prefix(options) +
               (face ? "\"" + face->name + "\"" : std::string(system_fonts(options.family)));
    }
};

FontCollection::FontCollection() : state_(new State()) {}
FontCollection::~FontCollection() {
    delete state_;
}
bool FontCollection::valid() const {
    return state_ != nullptr;
}

// A font file, such as the embedded default font, is read from the module's file system and handed
// to the browser.
bool FontCollection::add_font(const char *path, FontFamily family) {
    if (!state_ || !path)
        return false;
    std::FILE *file = std::fopen(path, "rb");
    if (!file)
        return false;
    auto data = std::make_shared<std::vector<uint8_t>>();
    uint8_t chunk[16384];
    std::size_t read = 0;
    while ((read = std::fread(chunk, 1, sizeof(chunk), file)) > 0)
        data->insert(data->end(), chunk, chunk + read);
    const bool failed = std::ferror(file) != 0;
    std::fclose(file);
    return !failed && add_font_from_shared_data(path, data, family);
}

bool FontCollection::add_font_from_shared_data(const char *name,
                                               const std::shared_ptr<std::vector<uint8_t>> &data,
                                               FontFamily family) {
    if (!state_ || !data || data->empty())
        return false;
    (void)name;
    const FontFamily role = family == FontFamily::Emoji || family == FontFamily::Monospace ||
                                    family == FontFamily::Serif
                                ? family
                                : FontFamily::Default;
    // The faces of one family share one CSS family, told apart by their weight and style
    // descriptors, so the browser matches a weight as Skribidi does.
    auto traits = font_traits(*data);
    auto coverage = font_coverage(*data);
    State::Face *group = nullptr;
    if (!traits.family.empty())
        for (auto &face : state_->faces)
            if (face.family == role && face.source_family == traits.family)
                group = &face;
    if (!group) {
        char fam[32];
        std::snprintf(fam, sizeof(fam), "nkcanvas_f_%u", state_->next_font_id++);
        State::Face face;
        face.family = role;
        face.name = fam;
        face.source_family = traits.family;
        state_->faces.push_back(std::move(face));
        group = &state_->faces.back();
    }
    nkcanvas_canvas_register_font(group->name.data(), static_cast<int>(group->name.size()),
                                  data->data(), static_cast<int>(data->size()), traits.weight,
                                  traits.italic ? 1 : 0);
    group->add_coverage(coverage);
    group->styles.push_back({traits.weight, traits.italic, traits.decoration, traits.cap_height});
    ++state_->generation;
    ++state_->load_count;
    return true;
}

bool FontCollection::add_system_fallbacks() {
    if (!state_)
        return false;
    return true;
}

uint64_t FontCollection::generation() const {
    return state_ ? state_->generation + static_cast<uint64_t>(nkcanvas_canvas_font_epoch()) : 0;
}
uint32_t FontCollection::font_load_count() const {
    return state_ ? state_->load_count : 0;
}

namespace {

// A code point range shaped in one style: the layout's options with its shaping run's face, size
// and spacing, and the CSS font they make. A layout of one style has one span over its text.
struct StyleSpan {
    int32_t start = 0;
    int32_t end = 0;
    TextLayoutOptions options{};
    std::string font;
    // For an inline object, its box; zero for text.
    float object_width = 0.0f;
    float object_height = 0.0f;

    bool is_object() const { return object_width > 0.0f; }
};

// The text of one bidi level and one style on a line, in visual order; x is from the line's left
// edge.
struct VisualRun {
    int32_t cp_start = 0;
    int32_t cp_end = 0;
    bool rtl = false;
    float x = 0.0f;
    float width = 0.0f;
    uint32_t span = 0;
    // A tab on its own, as wide as the way to the next tab stop.
    bool tab = false;
};

// The first multiple of the tab stop spacing past x.
float next_tab_stop(float x, float spacing) {
    return std::floor((x + spacing) / spacing) * spacing;
}

// Skribidi's caret affinities, which TextPosition carries.
constexpr uint8_t kAffinityTrailing = 1;
constexpr uint8_t kAffinityLeading = 2;
constexpr uint8_t kAffinitySol = 3;
constexpr uint8_t kAffinityEol = 4;
constexpr uint8_t kDirectionLtr = 1;
constexpr uint8_t kDirectionRtl = 2;

struct GraphemeEdge {
    int32_t start = 0;
    int32_t end = 0;
    float left = 0.0f;
    float right = 0.0f;
    bool rtl = false;
};

struct CaretSide {
    TextPosition position;
    uint8_t direction = kDirectionLtr;
};

struct LineRecord {
    int32_t cp_start = 0;
    int32_t cp_end = 0;     // excluding trailing hard break
    int32_t cp_raw_end = 0; // including trailing hard break
    float x = 0.0f;
    float y = 0.0f;
    float width = 0.0f;
    float height = 0.0f;
    float baseline = 0.0f;
    float ascent = 0.0f;
    float descent = 0.0f;
    bool first_in_paragraph = false;
    std::vector<VisualRun> runs;
    // Each grapheme's extent from the line's left edge, in visual order, measured on first use.
    mutable std::vector<GraphemeEdge> edges;
    mutable uint32_t edges_font_epoch = 0;
    mutable bool edges_ready = false;
};

struct RetainedLayout {
    TextLayoutId id = 0;
    uint64_t generation = 1;
    uint64_t font_generation = 0;
    uint64_t grid_revision = 0;
    TextLayoutOptions options{};
    // The shaping runs in their one form, none for a text of one style, and the spans they make.
    TextShapingRuns runs;
    std::vector<StyleSpan> spans;
    float layout_width = 0.0f;
    Utf8Text text;
    std::vector<LineRecord> lines;
    std::vector<uint64_t> line_revisions;
    std::vector<float> grid_positions;
    TextLayoutResult result;
    // The direction of the first paragraph, which aligns every line and orders their ends, as in
    // Skribidi.
    bool rtl = false;
    // Each grapheme's starting code point, segmented on first use.
    mutable std::vector<int32_t> graphemes;
    mutable bool graphemes_ready = false;
    uint32_t hold_count = 0;
    std::string cache_key;
    std::list<TextLayoutId>::iterator unheld_it;
    bool in_unheld = false;
};

} // namespace

struct TextEngine::State {
    std::shared_ptr<FontCollection> font_collection;
    SharedWebAtlas &atlas;
    TextLayoutMutability mutability = TextLayoutMutability::Editable;
    bool code_word_boundaries = false;
    bool resource_limited = false;
    TextLayoutId next_layout_id = 1;
    TextLayoutId active_id = 0;
    uint64_t next_line_revision = 1;
    uint32_t layout_builds = 0;
    uint32_t scale_gen = 1;
    int32_t last_scale_key = 0;
    TextEngineStats stats{};

    std::unordered_map<TextLayoutId, std::unique_ptr<RetainedLayout>> layouts;
    std::unordered_map<std::string, TextLayoutId> layout_by_key;
    std::list<TextLayoutId> unheld_lru;

    std::unordered_map<uint64_t, std::weak_ptr<const PreparedGlyphs>> published_weak;
    std::vector<std::shared_ptr<const PreparedGlyphs>> published_recent;
    std::size_t published_recent_cursor = 0;

    State(std::shared_ptr<FontCollection> fonts, TextLayoutMutability mut)
        : font_collection(fonts ? std::move(fonts) : std::make_shared<FontCollection>()),
          atlas(font_collection->state_->atlas), mutability(mut) {}

    CachedMeasure measure(const std::string &font_css, float letter_spacing, const char *utf8_ptr,
                          std::size_t utf8_len) {
        return atlas.measure(font_css, letter_spacing, utf8_ptr, utf8_len);
    }

    const CachedRun *rasterize_or_get(const std::string &font_css, float letter_spacing,
                                      const char *utf8_ptr, std::size_t utf8_len, bool rtl,
                                      TextRasterScale scale) {
        if (utf8_len != 0 && last_scale_key != scale.key) {
            last_scale_key = scale.key;
            ++scale_gen;
        }
        bool cache_miss = false;
        bool rasterized = false;
        const CachedRun *run = atlas.rasterize_or_get(font_css, letter_spacing, utf8_ptr, utf8_len,
                                                      rtl, scale, &cache_miss, &rasterized);
        if (cache_miss)
            ++stats.glyph_cache_misses;
        if (rasterized)
            ++stats.glyphs_rasterized;
        return run;
    }

    RetainedLayout *find_layout(TextLayoutId id) const {
        auto it = layouts.find(id);
        return it == layouts.end() ? nullptr : it->second.get();
    }

    RetainedLayout *active_layout() const { return active_id ? find_layout(active_id) : nullptr; }

    void touch_unheld(RetainedLayout &layout) {
        if (layout.hold_count > 0) {
            if (layout.in_unheld) {
                unheld_lru.erase(layout.unheld_it);
                layout.in_unheld = false;
            }
            return;
        }
        if (layout.in_unheld)
            unheld_lru.erase(layout.unheld_it);
        unheld_lru.push_back(layout.id);
        layout.unheld_it = std::prev(unheld_lru.end());
        layout.in_unheld = true;
    }

    // The spans of a text of `count` code points laid out from `options` and its shaping runs in
    // their one form.
    std::vector<StyleSpan> make_spans(const TextLayoutOptions &options, const TextShapingRuns &runs,
                                      int32_t count) const {
        const auto &collection = *font_collection->state_;
        std::vector<StyleSpan> spans;
        if (runs.empty()) {
            spans.push_back({0, count, options, collection.css_font(options)});
            return spans;
        }
        spans.reserve(runs.size());
        for (const auto &run : runs) {
            TextLayoutOptions style = options;
            style.font_size = run.font_size;
            style.letter_spacing = run.letter_spacing;
            style.font_weight = run.font_weight;
            style.font_style = run.font_style;
            style.family = run.family;
            spans.push_back({run.start, run.end, style, collection.css_font(style),
                             run.object_width, run.object_height});
        }
        return spans;
    }

    // The span holding `offset`; the last one past the text's end.
    static std::size_t span_at(const std::vector<StyleSpan> &spans, int32_t offset) {
        const auto it =
            std::partition_point(spans.begin(), spans.end(),
                                 [offset](const StyleSpan &span) { return span.end <= offset; });
        return it == spans.end() ? spans.size() - 1 : static_cast<std::size_t>(it - spans.begin());
    }

    // Calls `visit(span, start, end)` for each span's part of [start, end), in text order.
    // The distance between tab stops: tab_width spaces of the layout's own style. Zero without
    // stops, where a tab measures and draws as a space.
    float tab_spacing(const TextLayoutOptions &options) {
        if (options.tab_width == 0)
            return 0.0f;
        const std::string font = font_collection->state_->css_font(options);
        return measure(font, options.letter_spacing, " ", 1).width *
               static_cast<float>(options.tab_width);
    }

    // Calls `visit(span, start, end, tab)` for each part of [start, end) laid out on its own, in
    // text order: a span's part, and with tab stops each of its tabs.
    template <typename Visit>
    static void for_each_part(const Utf8Text &text, const std::vector<StyleSpan> &spans,
                              int32_t start, int32_t end, float tabs, Visit &&visit) {
        for_each_span(spans, start, end, [&](std::size_t span, int32_t from, int32_t to) {
            if (tabs > 0.0f && !spans[span].is_object()) {
                for (int32_t i = from; i < to; ++i) {
                    if (text.codepoints[static_cast<std::size_t>(i)] != '\t')
                        continue;
                    if (from < i)
                        visit(span, from, i, false);
                    visit(span, i, i + 1, true);
                    from = i + 1;
                }
            }
            if (from < to)
                visit(span, from, to, false);
        });
    }

    template <typename Visit>
    static void for_each_span(const std::vector<StyleSpan> &spans, int32_t start, int32_t end,
                              Visit &&visit) {
        for (std::size_t i = span_at(spans, start); i < spans.size() && spans[i].start < end; ++i) {
            const int32_t from = std::max(start, spans[i].start);
            const int32_t to = std::min(end, spans[i].end);
            if (from < to)
                visit(i, from, to);
        }
    }

    // The width of [start, end) of the text, each span's part measured on its own, as Skribidi
    // shapes each run apart. With tab stops, `start` is where they count from.
    float range_width(const Utf8Text &text, const std::vector<StyleSpan> &spans, int32_t start,
                      int32_t end, float tabs) {
        float width = 0.0f;
        for_each_part(text, spans, start, end, tabs, [&](std::size_t span, int32_t from, int32_t to,
                                                         bool tab) {
            if (tab) {
                width = next_tab_stop(width, tabs);
                return;
            }
            // An object is its box, whatever character stands for it.
            if (spans[span].is_object()) {
                width += spans[span].object_width;
                return;
            }
            const std::size_t b0 = text.byte_at(from);
            width += measure(spans[span].font, spans[span].options.letter_spacing,
                             text.utf8.data() + b0, text.byte_at(to) - b0)
                         .width;
        });
        return width;
    }

    const std::vector<int32_t> &graphemes(const RetainedLayout &layout) const {
        if (layout.graphemes_ready)
            return layout.graphemes;
        const int32_t n = layout.text.count();
        auto &starts = layout.graphemes;
        starts.assign(static_cast<std::size_t>(n), 0);
        const int count = n > 0 ? nkcanvas_canvas_grapheme_starts(
                                      layout.text.utf8.data(),
                                      static_cast<int>(layout.text.utf8.size()), starts.data(), n)
                                : 0;
        if (count < 0) {
            for (int32_t i = 0; i < n; ++i)
                starts[static_cast<std::size_t>(i)] = i;
        } else {
            starts.resize(static_cast<std::size_t>(std::min(count, n)));
        }
        layout.graphemes_ready = true;
        return starts;
    }

    int32_t next_grapheme(const RetainedLayout &layout, int32_t offset) const {
        const auto &starts = graphemes(layout);
        const auto it = std::upper_bound(starts.begin(), starts.end(), offset);
        return it == starts.end() ? layout.text.count() : *it;
    }

    int32_t previous_grapheme(const RetainedLayout &layout, int32_t offset) const {
        const auto &starts = graphemes(layout);
        const auto it = std::lower_bound(starts.begin(), starts.end(), offset);
        return it == starts.begin() ? 0 : *(it - 1);
    }

    int32_t offset_of(const RetainedLayout &layout, TextPosition position) const {
        if (position.affinity == kAffinityLeading || position.affinity == kAffinityEol)
            return next_grapheme(layout, position.offset);
        return std::clamp(position.offset, 0, layout.text.count());
    }

    // The start of the line's last grapheme, its break or trailing space included.
    int32_t last_grapheme(const RetainedLayout &layout, const LineRecord &line) const {
        if (line.cp_raw_end <= line.cp_start)
            return line.cp_start;
        return std::max(line.cp_start, previous_grapheme(layout, line.cp_raw_end));
    }

    std::size_t line_of(const RetainedLayout &layout, int32_t offset) const {
        std::size_t index = 0;
        for (std::size_t i = 0; i < layout.lines.size(); ++i)
            if (layout.lines[i].cp_start <= offset)
                index = i;
        return index;
    }

    // The line's graphemes in visual order with their extents, from the browser's layout of each
    // run.
    const std::vector<GraphemeEdge> &line_edges(const RetainedLayout &layout,
                                                const LineRecord &line) {
        atlas.sync_font_epoch();
        if (line.edges_ready && line.edges_font_epoch == atlas.observed_font_epoch)
            return line.edges;
        auto &edges = line.edges;
        edges.clear();
        const auto &starts = graphemes(layout);
        std::vector<int32_t> run_starts;
        std::vector<float> lefts, rights;
        for (const auto &run : line.runs) {
            // An object is one grapheme across its box.
            if (layout.spans[run.span].is_object()) {
                edges.push_back({run.cp_start, run.cp_end, run.x, run.x + run.width, run.rtl});
                continue;
            }
            run_starts.clear();
            run_starts.push_back(0);
            for (auto it = std::upper_bound(starts.begin(), starts.end(), run.cp_start);
                 it != starts.end() && *it < run.cp_end; ++it)
                run_starts.push_back(*it - run.cp_start);
            const int count = static_cast<int>(run_starts.size());
            lefts.assign(run_starts.size(), 0.0f);
            rights.assign(run_starts.size(), 0.0f);
            const std::size_t b0 = layout.text.byte_at(run.cp_start);
            const StyleSpan &style = layout.spans[run.span];
            const float span_width = nkcanvas_canvas_grapheme_edges(
                style.font.c_str(), static_cast<int>(style.font.size()),
                style.options.letter_spacing, layout.text.utf8.data() + b0,
                static_cast<int>(layout.text.byte_at(run.cp_end) - b0), run.rtl ? 1 : 0,
                run_starts.data(), count, lefts.data(), rights.data());
            // The span and the canvas measure the same shaping; scale keeps the edges on the drawn
            // run exactly.
            const float scale = span_width > 0.0f ? run.width / span_width : 1.0f;
            const std::size_t first = edges.size();
            for (int i = 0; i < count; ++i) {
                GraphemeEdge edge{};
                edge.start = run.cp_start + run_starts[static_cast<std::size_t>(i)];
                edge.end = i + 1 < count
                               ? run.cp_start + run_starts[static_cast<std::size_t>(i + 1)]
                               : run.cp_end;
                edge.rtl = run.rtl;
                if (span_width < 0.0f) {
                    // Unmeasured graphemes share the run's width evenly.
                    const float step = run.width / static_cast<float>(count);
                    const int slot = run.rtl ? count - 1 - i : i;
                    edge.left = run.x + step * static_cast<float>(slot);
                    edge.right = edge.left + step;
                } else {
                    edge.left = run.x + std::clamp(lefts[static_cast<std::size_t>(i)] * scale, 0.0f,
                                                   run.width);
                    edge.right = run.x + std::clamp(rights[static_cast<std::size_t>(i)] * scale,
                                                    0.0f, run.width);
                }
                edges.push_back(edge);
            }
            std::sort(edges.begin() + static_cast<std::ptrdiff_t>(first), edges.end(),
                      [](const GraphemeEdge &a, const GraphemeEdge &b) { return a.left < b.left; });
        }
        line.edges_font_epoch = atlas.observed_font_epoch;
        line.edges_ready = true;
        return edges;
    }

    // Walks the line's caret stops left to right as Skribidi's caret iterator does: at each
    // grapheme's left edge x, `left` is the position just before it and `right` the grapheme's own;
    // a final stop closes the line. The callback returns true to stop.
    template <typename Visit>
    void walk_carets(const RetainedLayout &layout, const LineRecord &line, Visit &&visit) {
        const uint8_t line_direction = layout.rtl ? kDirectionRtl : kDirectionLtr;
        const int32_t first = line.cp_start;
        const int32_t last = last_grapheme(layout, line);
        CaretSide pending = layout.rtl ? CaretSide{{last, kAffinityEol}, line_direction}
                                       : CaretSide{{first, kAffinitySol}, line_direction};
        for (const auto &edge : line_edges(layout, line)) {
            const uint8_t direction = edge.rtl ? kDirectionRtl : kDirectionLtr;
            const CaretSide right{{edge.start, edge.rtl ? kAffinityLeading : kAffinityTrailing},
                                  direction};
            if (visit(line.x + edge.left, (edge.right - edge.left) * 0.5f, pending, right))
                return;
            pending = {{edge.start, edge.rtl ? kAffinityTrailing : kAffinityLeading}, direction};
        }
        const CaretSide close = layout.rtl ? CaretSide{{first, kAffinitySol}, line_direction}
                                           : CaretSide{{last, kAffinityEol}, line_direction};
        visit(line.x + line.width, 0.0f, pending, close);
    }

    struct LineMetrics {
        float ascent = 0.0f;
        float descent = 0.0f;
    };

    // A line's ascent and descent are the largest of the faces its text is drawn with, as in
    // Skribidi; spaces and controls take the face of the text around them, and a line of none takes
    // the family's first face.
    LineMetrics line_metrics(const TextLayoutOptions &options, const uint32_t *cps,
                             std::size_t count) {
        const auto &collection = *font_collection->state_;
        const auto order = collection.fallback(options.family);
        std::vector<bool> used(order.size() + 1, false);
        bool any = false;
        for (std::size_t i = 0; i < count; ++i) {
            const uint32_t cp = cps[i];
            if (cp < 0x20u || is_whitespace_cp(cp))
                continue;
            std::size_t face = 0;
            while (face < order.size() && !order[face]->covers(cp))
                ++face;
            used[face] = true;
            any = true;
        }
        if (!any)
            used[0] = true;
        LineMetrics metrics{};
        for (std::size_t face = 0; face < used.size(); ++face) {
            if (!used[face])
                continue;
            const auto font =
                collection.face_font(face < order.size() ? order[face] : nullptr, options);
            const auto m = measure(font, 0.0f, "M", 1);
            metrics.ascent = std::max(metrics.ascent, m.ascent);
            metrics.descent = std::max(metrics.descent, m.descent);
        }
        return metrics;
    }

    // A line's ascent and descent: the largest over the spans on it, as Skribidi takes them over
    // its runs. A line of no text takes the span at its start.
    LineMetrics range_metrics(const Utf8Text &text, const std::vector<StyleSpan> &spans,
                              int32_t start, int32_t end) {
        LineMetrics metrics{};
        bool any = false;
        for_each_span(spans, start, end, [&](std::size_t span, int32_t from, int32_t to) {
            if (spans[span].is_object()) {
                const auto m = object_metrics(spans, span, start, end);
                metrics.ascent = std::max(metrics.ascent, m.ascent);
                metrics.descent = std::max(metrics.descent, m.descent);
                any = true;
                return;
            }
            const auto m = line_metrics(spans[span].options, text.codepoints.data() + from,
                                        static_cast<std::size_t>(to - from));
            metrics.ascent = std::max(metrics.ascent, m.ascent);
            metrics.descent = std::max(metrics.descent, m.descent);
            any = true;
        });
        return any ? metrics : line_metrics(spans[span_at(spans, start)].options, nullptr, 0);
    }

    // How far the object of span `span` reaches above and below the baseline of a line of
    // [start, end): centred on half the cap height of the text after it on the line, else of the
    // text before it, else on the baseline, as Skribidi aligns objects by default.
    LineMetrics object_metrics(const std::vector<StyleSpan> &spans, std::size_t span, int32_t start,
                               int32_t end) const {
        const StyleSpan &object = spans[span];
        const StyleSpan *reference = nullptr;
        for (std::size_t i = span + 1; !reference && i < spans.size() && spans[i].start < end; ++i)
            if (!spans[i].is_object())
                reference = &spans[i];
        for (std::size_t i = span; !reference && i-- > 0 && spans[i].end > start;)
            if (!spans[i].is_object())
                reference = &spans[i];
        float centre = 0.0f;
        if (reference) {
            const auto &collection = *font_collection->state_;
            const auto order = collection.fallback(reference->options.family);
            const float cap =
                order.empty()
                    ? FaceTraits{}.cap_height
                    : order[0]->cap_height(reference->options.font_weight,
                                           reference->options.font_style == FontStyle::Italic);
            centre = cap * reference->options.font_size * 0.5f;
        }
        const float half = object.object_height * 0.5f;
        return {centre + half, half - centre};
    }

    // Appends [start, end) of a line, of one bidi level, as a run for each span it crosses, in
    // visual order from x; returns the x past them.
    float push_runs(RetainedLayout &layout, LineRecord &line, int32_t start, int32_t end, bool rtl,
                    float x) {
        const std::size_t first = line.runs.size();
        const float tabs = tab_spacing(layout.options);
        for_each_part(layout.text, layout.spans, start, end, tabs,
                      [&](std::size_t span, int32_t from, int32_t to, bool tab) {
                          const float width =
                              tab ? 0.0f : range_width(layout.text, layout.spans, from, to, 0.0f);
                          line.runs.push_back(
                              {from, to, rtl, 0.0f, width, static_cast<uint32_t>(span), tab});
                      });
        if (rtl)
            std::reverse(line.runs.begin() + static_cast<std::ptrdiff_t>(first), line.runs.end());
        // Stops count from the line's left edge in visual order, which in left-to-right text is
        // where range_width counts them from.
        for (std::size_t i = first; i < line.runs.size(); ++i) {
            VisualRun &run = line.runs[i];
            run.x = x;
            if (run.tab)
                run.width = next_tab_stop(x, tabs) - x;
            x += run.width;
        }
        return x;
    }

    // Splits each line into runs of one bidi level and one style, in visual order; text without
    // right-to-left content keeps its lines' widths.
    void resolve_runs(RetainedLayout &layout) {
        const auto &cps = layout.text.codepoints;
        bool bidi = layout.options.direction == TextDirection::Rtl;
        for (std::size_t i = 0; i < cps.size() && !bidi; ++i) {
            const uint32_t cp = cps[i];
            bidi = (cp >= 0x0590u && cp <= 0x08FFu) || (cp >= 0xFB1Du && cp <= 0xFEFFu) ||
                   (cp >= 0x10800u && cp <= 0x10FFFu) || (cp >= 0x1E800u && cp <= 0x1EFFFu) ||
                   cp == 0x200Fu || cp == 0x202Bu || cp == 0x202Eu || cp == 0x2067u;
        }
        layout.rtl = layout.options.direction == TextDirection::Rtl;
        if (!bidi) {
            for (auto &line : layout.lines)
                push_runs(layout, line, line.cp_start, line.cp_end, false, 0.0f);
            return;
        }
        const SBLevel base = layout.options.direction == TextDirection::Rtl   ? SBLevel(1)
                             : layout.options.direction == TextDirection::Ltr ? SBLevel(0)
                                                                              : SBLevelDefaultLTR;
        const SBCodepointSequence sequence{SBStringEncodingUTF32, cps.data(), cps.size()};
        SBAlgorithmRef algorithm = SBAlgorithmCreate(&sequence);
        std::size_t line_index = 0;
        SBUInteger paragraph_start = 0;
        while (paragraph_start < cps.size()) {
            SBParagraphRef paragraph =
                SBAlgorithmCreateParagraph(algorithm, paragraph_start, INT32_MAX, base);
            const SBUInteger paragraph_end = paragraph_start + SBParagraphGetLength(paragraph);
            if (paragraph_start == 0)
                layout.rtl = (SBParagraphGetBaseLevel(paragraph) & 1) != 0;
            for (; line_index < layout.lines.size() &&
                   static_cast<SBUInteger>(layout.lines[line_index].cp_start) < paragraph_end;
                 ++line_index) {
                auto &line = layout.lines[line_index];
                if (line.cp_end <= line.cp_start)
                    continue;
                SBLineRef bidi_line =
                    SBParagraphCreateLine(paragraph, static_cast<SBUInteger>(line.cp_start),
                                          static_cast<SBUInteger>(line.cp_end - line.cp_start));
                const SBRun *runs = SBLineGetRunsPtr(bidi_line);
                float x = 0.0f;
                for (SBUInteger r = 0; r < SBLineGetRunCount(bidi_line); ++r)
                    x = push_runs(layout, line, static_cast<int32_t>(runs[r].offset),
                                  static_cast<int32_t>(runs[r].offset + runs[r].length),
                                  (runs[r].level & 1) != 0, x);
                line.width = x;
                SBLineRelease(bidi_line);
            }
            SBParagraphRelease(paragraph);
            paragraph_start = paragraph_end;
        }
        SBAlgorithmRelease(algorithm);
    }

    void build_lines(RetainedLayout &layout) {
        layout.lines.clear();
        layout.line_revisions.clear();
        layout.result.lines.clear();
        layout.graphemes.clear();
        layout.graphemes_ready = false;
        layout.spans = make_spans(layout.options, layout.runs, layout.text.count());

        const bool wrap = layout.options.wrap != TextWrapMode::None &&
                          std::isfinite(layout.layout_width) && layout.layout_width > 0.0f;
        const float max_w = layout.layout_width;
        const auto &t = layout.text;
        const int32_t total = t.count();

        const float tabs = tab_spacing(layout.options);
        const auto width_of = [&](int32_t s, int32_t e) {
            return range_width(t, layout.spans, s, e, tabs);
        };
        auto push_line = [&](int32_t s, int32_t e, int32_t raw_e, float w, bool first_in_para) {
            const auto metrics = range_metrics(t, layout.spans, s, e);
            const float natural_h = std::max(1.0f, metrics.ascent + metrics.descent);
            const float line_h = layout.options.line_height > 0.0f ? layout.options.line_height
                                                                   : std::ceil(natural_h);
            LineRecord rec{};
            rec.cp_start = s;
            rec.cp_end = e;
            rec.cp_raw_end = raw_e;
            rec.width = w;
            rec.height = line_h;
            rec.ascent = metrics.ascent;
            rec.descent = metrics.descent;
            rec.baseline = metrics.ascent + (line_h - natural_h) * 0.5f;
            rec.first_in_paragraph = first_in_para;
            layout.lines.push_back(rec);
        };

        int32_t pos = 0;
        if (total == 0) {
            push_line(0, 0, 0, 0.0f, true);
        } else {
            while (pos < total) {
                int32_t para_end = pos;
                while (para_end < total &&
                       !is_hard_break_cp(t.codepoints[static_cast<std::size_t>(para_end)]))
                    ++para_end;
                int32_t next_pos = para_end;
                if (next_pos < total) {
                    if (t.codepoints[static_cast<std::size_t>(next_pos)] == '\r' &&
                        next_pos + 1 < total &&
                        t.codepoints[static_cast<std::size_t>(next_pos + 1)] == '\n')
                        next_pos += 2;
                    else
                        next_pos += 1;
                }

                if (para_end == pos) {
                    push_line(pos, pos, next_pos, 0.0f, true);
                } else {
                    int32_t line_start = pos;
                    bool para_first = true;
                    while (line_start < para_end) {
                        const float line_max_w =
                            para_first && layout.options.first_line_indent != 0.0f
                                ? std::max(1.0f, max_w - layout.options.first_line_indent)
                                : max_w;
                        const float full_w = width_of(line_start, para_end);
                        if (!wrap || full_w <= line_max_w) {
                            push_line(line_start, para_end, next_pos, full_w, para_first);
                            line_start = para_end;
                            break;
                        }
                        // Binary search largest prefix <= line_max_w.
                        int32_t lo = line_start + 1, hi = para_end;
                        while (lo < hi) {
                            const int32_t mid = lo + ((hi - lo + 1) >> 1);
                            if (width_of(line_start, mid) <= line_max_w)
                                lo = mid;
                            else
                                hi = mid - 1;
                        }
                        int32_t break_at = lo;
                        if (layout.options.wrap == TextWrapMode::Word ||
                            layout.options.wrap == TextWrapMode::WordCharacter) {
                            int32_t ws = break_at;
                            while (
                                ws > line_start &&
                                !is_whitespace_cp(t.codepoints[static_cast<std::size_t>(ws - 1)]))
                                --ws;
                            if (ws > line_start)
                                break_at = ws;
                        }
                        int32_t vis_end = break_at;
                        while (
                            vis_end > line_start &&
                            is_whitespace_cp(t.codepoints[static_cast<std::size_t>(vis_end - 1)]))
                            --vis_end;
                        const float lw = width_of(line_start, vis_end);
                        push_line(line_start, vis_end, break_at == para_end ? next_pos : break_at,
                                  lw, para_first);
                        para_first = false;
                        line_start = break_at;
                    }
                }
                pos = next_pos;
                if (pos == total && total > 0 &&
                    is_hard_break_cp(t.codepoints[static_cast<std::size_t>(total - 1)]))
                    push_line(total, total, total, 0.0f, true);
            }
        }

        resolve_runs(layout);

        float max_line_w = 0.0f;
        for (const auto &l : layout.lines) {
            const float indent = l.first_in_paragraph && layout.options.first_line_indent > 0.0f
                                     ? layout.options.first_line_indent
                                     : 0.0f;
            max_line_w = std::max(max_line_w, l.width + indent);
        }
        const float box_w = std::isfinite(layout.layout_width) && layout.layout_width > 0.0f
                                ? layout.layout_width
                                : max_line_w;

        float y = 0.0f, left = 0.0f, right = 0.0f;
        for (auto &l : layout.lines) {
            const float indent =
                l.first_in_paragraph ? layout.options.first_line_indent : 0.0f;
            const float positive_indent = std::max(0.0f, indent);
            const float line_box_w = std::max(0.0f, box_w - positive_indent);
            const float start_indent = layout.rtl ? 0.0f : indent;
            // Start and end follow the layout's direction.
            const bool to_right = layout.options.alignment == TextAlignment::End     ? !layout.rtl
                                  : layout.options.alignment == TextAlignment::Start ? layout.rtl
                                                                                     : false;
            if (layout.options.alignment == TextAlignment::Center)
                l.x = start_indent + (line_box_w - l.width) * 0.5f;
            else
                l.x = start_indent + (to_right ? line_box_w - l.width : 0.0f);
            l.y = y;
            y += l.height;
            // The bounds hold every line where it is placed, as Skribidi's do.
            left = &l == &layout.lines.front() ? l.x : std::min(left, l.x);
            right = &l == &layout.lines.front() ? l.x + l.width : std::max(right, l.x + l.width);
            layout.line_revisions.push_back(next_line_revision++);
            TextLayoutLine out_line{};
            out_line.text_offset = static_cast<std::size_t>(l.cp_start);
            out_line.text_length = static_cast<std::size_t>(l.cp_raw_end - l.cp_start);
            out_line.bounds = {l.x, l.y, l.width, l.height};
            layout.result.lines.push_back(out_line);
        }

        layout.result.id = layout.id;
        layout.result.bounds = {left, 0.0f, right - left, y};
        layout.result.baseline = layout.lines.empty() ? 0.0f : layout.lines[0].baseline;
        layout.result.has_baseline = !layout.lines.empty();
    }
};

TextEngine::TextEngine() : TextEngine(nullptr, TextLayoutMutability::Editable) {}

TextEngine::TextEngine(std::shared_ptr<FontCollection> fonts, TextLayoutMutability mutability)
    : state_(new State(std::move(fonts), mutability)) {}

TextEngine::~TextEngine() {
    delete state_;
}

bool TextEngine::valid() const {
    return state_ != nullptr && state_->font_collection && state_->font_collection->valid();
}
bool TextEngine::resource_limited() const {
    return state_ ? state_->resource_limited : false;
}
TextLayoutMutability TextEngine::layout_mutability() const {
    return state_ ? state_->mutability : TextLayoutMutability::Editable;
}
std::shared_ptr<const void> TextEngine::pin_atlas() const { return {}; }

uint64_t TextEngine::atlas_generation_key() const {
    return state_ ? state_->atlas.atlas_generation_key : 0;
}

bool TextEngine::add_font(const char *path, FontFamily family) {
    return valid() && state_->font_collection->add_font(path, family);
}

bool TextEngine::add_font_from_data(const char *name, const void *data, std::size_t bytes,
                                    FontFamily family) {
    if (!valid() || !data || bytes == 0)
        return false;
    auto shared = std::make_shared<std::vector<uint8_t>>(
        static_cast<const uint8_t *>(data), static_cast<const uint8_t *>(data) + bytes);
    return state_->font_collection->add_font_from_shared_data(name, shared, family);
}

bool TextEngine::add_font_from_shared_data(const char *name,
                                           const std::shared_ptr<std::vector<uint8_t>> &data,
                                           FontFamily family) {
    return valid() && state_->font_collection->add_font_from_shared_data(name, data, family);
}

bool TextEngine::add_system_fallbacks() {
    return valid() && state_->font_collection->add_system_fallbacks();
}

bool TextEngine::measure_intrinsic_utf8(const char *text, const TextLayoutOptions &options,
                                        TextIntrinsicMetrics *result) {
    return measure_intrinsic_utf8(text, options, {}, result);
}

bool TextEngine::measure_intrinsic_utf8(const char *text, const TextLayoutOptions &given_options,
                                        const TextShapingRuns &given_runs,
                                        TextIntrinsicMetrics *result) {
    if (!valid() || !result || !std::isfinite(given_options.font_size) ||
        given_options.font_size <= 0.0f)
        return false;
    Utf8Text t;
    t.set(text);
    const int32_t n = t.count();
    TextLayoutOptions options = given_options;
    TextShapingRuns runs = given_runs;
    if (!normalize_shaping_runs(n, options, runs))
        return false;
    const auto spans = state_->make_spans(options, runs, n);
    const float tabs = state_->tab_spacing(options);

    // Each hard line measures as layout_utf8 lays it out unwrapped.
    float max_w = 0.0f;
    float last_w = 0.0f;
    float height = 0.0f;
    float baseline = 0.0f;
    bool first_line = true;
    int32_t pos = 0;
    while (true) {
        int32_t end = pos;
        while (end < n && !is_hard_break_cp(t.codepoints[static_cast<std::size_t>(end)]))
            ++end;
        const float w = state_->range_width(t, spans, pos, end, tabs);
        const auto metrics = state_->range_metrics(t, spans, pos, end);
        const float natural_h = std::max(1.0f, metrics.ascent + metrics.descent);
        const float line_h =
            options.line_height > 0.0f ? options.line_height : std::ceil(natural_h);
        if (first_line)
            baseline = metrics.ascent + (line_h - natural_h) * 0.5f;
        first_line = false;
        const float indented_w =
            w + (options.first_line_indent > 0.0f ? options.first_line_indent : 0.0f);
        max_w = std::max(max_w, indented_w);
        last_w = indented_w;
        height += line_h;
        if (end >= n)
            break;
        pos = t.codepoints[static_cast<std::size_t>(end)] == '\r' && end + 1 < n &&
                      t.codepoints[static_cast<std::size_t>(end + 1)] == '\n'
                  ? end + 2
                  : end + 1;
    }
    result->bounds = {0.0f, 0.0f, max_w, height};
    result->advance_x = last_w;
    result->baseline = baseline;
    result->has_baseline = true;
    return true;
}

bool TextEngine::layout_utf8(const char *text, float width, float font_size) {
    TextLayoutOptions opts{};
    opts.font_size = font_size;
    return layout_utf8(text, width, opts, nullptr);
}

bool TextEngine::layout_utf8(const char *text, float width, const TextLayoutOptions &options) {
    return layout_utf8(text, width, options, nullptr);
}

bool TextEngine::layout_utf8(const char *text, float width, const TextLayoutOptions &options,
                             TextLayoutResult *result) {
    return layout_utf8(text, width, options, {}, result);
}

bool TextEngine::layout_utf8(const char *text, float width, const TextLayoutOptions &given_options,
                             const TextShapingRuns &given_runs, TextLayoutResult *result) {
    if (!valid() || !std::isfinite(given_options.font_size) || given_options.font_size <= 0.0f)
        return false;
    const char *s = text ? text : "";
    TextLayoutOptions options = given_options;
    TextShapingRuns runs = given_runs;
    if (!normalize_shaping_runs(utf8_codepoint_count(s), options, runs))
        return false;
    const uint64_t fgen = state_->font_collection->generation();

    std::string key;
    if (state_->mutability == TextLayoutMutability::Immutable) {
        const float w_key = std::isfinite(width) ? width : -1.0f;
        key.reserve(std::strlen(s) + 48);
        key.append(reinterpret_cast<const char *>(&fgen), sizeof(fgen));
        key.append(reinterpret_cast<const char *>(&w_key), sizeof(w_key));
        key.append(reinterpret_cast<const char *>(&options.font_size), sizeof(options.font_size));
        key.append(reinterpret_cast<const char *>(&options.letter_spacing),
                   sizeof(options.letter_spacing));
        key.append(reinterpret_cast<const char *>(&options.line_height),
                   sizeof(options.line_height));
        const uint32_t packed = static_cast<uint32_t>(options.family) |
                                (static_cast<uint32_t>(options.wrap) << 4) |
                                (static_cast<uint32_t>(options.alignment) << 8) |
                                (static_cast<uint32_t>(options.direction) << 12) |
                                (static_cast<uint32_t>(options.font_style) << 16) |
                                (static_cast<uint32_t>(options.font_weight) << 20);
        key.append(reinterpret_cast<const char *>(&packed), sizeof(packed));
        key.append(reinterpret_cast<const char *>(&options.tab_width), sizeof(options.tab_width));
        key.append(reinterpret_cast<const char *>(&options.first_line_indent),
                   sizeof(options.first_line_indent));
        for (const TextShapingRun &run : runs) {
            const int32_t range[] = {run.start, run.end};
            const float sizes[] = {run.font_size, run.letter_spacing, run.object_width,
                                   run.object_height};
            const uint32_t face = static_cast<uint32_t>(run.family) |
                                  (static_cast<uint32_t>(run.font_style) << 8) |
                                  (static_cast<uint32_t>(run.font_weight) << 16);
            key.append(reinterpret_cast<const char *>(range), sizeof(range));
            key.append(reinterpret_cast<const char *>(sizes), sizeof(sizes));
            key.append(reinterpret_cast<const char *>(&face), sizeof(face));
        }
        // The text ends the key after a NUL, which it cannot hold, so no run table reads as text.
        key.push_back('\0');
        key.append(s);
        auto hit = state_->layout_by_key.find(key);
        if (hit != state_->layout_by_key.end()) {
            if (auto *existing = state_->find_layout(hit->second)) {
                ++state_->stats.text_layout_cache_hits;
                state_->active_id = existing->id;
                state_->touch_unheld(*existing);
                if (result)
                    *result = existing->result;
                return true;
            }
            state_->layout_by_key.erase(hit);
        }
    }

    ++state_->stats.text_layout_cache_misses;
    ++state_->layout_builds;
    auto layout = std::make_unique<RetainedLayout>();
    layout->id = state_->next_layout_id++;
    layout->generation = 1;
    layout->font_generation = fgen;
    layout->options = options;
    layout->runs = std::move(runs);
    layout->layout_width = width;
    layout->text.set(s);
    layout->cache_key = key;
    state_->build_lines(*layout);

    const TextLayoutId id = layout->id;
    auto *raw = layout.get();
    state_->layouts.emplace(id, std::move(layout));
    if (!key.empty())
        state_->layout_by_key[key] = id;
    state_->active_id = id;
    state_->touch_unheld(*raw);
    if (result)
        *result = raw->result;
    return true;
}

bool TextEngine::edit_utf8(int32_t start, int32_t end, const char *replacement,
                           TextLayoutResult *result) {
    if (!valid() || state_->mutability == TextLayoutMutability::Immutable)
        return false;
    auto *layout = state_->active_layout();
    // A layout of more than one style is laid out again with new runs, never edited.
    if (!layout || !layout->runs.empty())
        return false;
    const int32_t count = layout->text.count();
    const int32_t s = std::clamp(start, 0, count);
    const int32_t e = std::clamp(end, s, count);
    const std::size_t b0 = layout->text.byte_at(s);
    const std::size_t b1 = layout->text.byte_at(e);
    std::string updated;
    updated.reserve(layout->text.utf8.size() - (b1 - b0) +
                    (replacement ? std::strlen(replacement) : 0));
    updated.append(layout->text.utf8, 0, b0);
    if (replacement)
        updated.append(replacement);
    updated.append(layout->text.utf8, b1, std::string::npos);
    layout->text.set(updated.c_str());
    layout->grid_positions.clear();
    ++layout->generation;
    state_->build_lines(*layout);
    ++state_->stats.edit_layout_fallbacks;
    if (result)
        *result = layout->result;
    return true;
}

void TextEngine::activate_layout(TextLayoutId id) {
    if (state_)
        state_->active_id = id;
}

// Editable layouts are never reused from the cache here, and immutable ones cannot change.
void TextEngine::set_private_holds(bool) {}

void TextEngine::retain_layout(TextLayoutId id) {
    if (!state_)
        return;
    if (auto *layout = state_->find_layout(id)) {
        ++layout->hold_count;
        state_->touch_unheld(*layout);
    }
}

void TextEngine::release_layout(TextLayoutId id) {
    if (!state_)
        return;
    if (auto *layout = state_->find_layout(id)) {
        if (layout->hold_count > 0)
            --layout->hold_count;
        state_->touch_unheld(*layout);
    }
}

void TextEngine::trim_layout_cache(std::size_t max_unheld) {
    if (!state_)
        return;
    const uint64_t fgen = state_->font_collection->generation();
    for (auto it = state_->unheld_lru.begin(); it != state_->unheld_lru.end();) {
        const TextLayoutId id = *it;
        auto *layout = state_->find_layout(id);
        if (!layout) {
            it = state_->unheld_lru.erase(it);
            continue;
        }
        if (id != state_->active_id &&
            (layout->font_generation != fgen || state_->unheld_lru.size() > max_unheld)) {
            it = state_->unheld_lru.erase(it);
            if (!layout->cache_key.empty())
                state_->layout_by_key.erase(layout->cache_key);
            state_->layouts.erase(id);
        } else {
            ++it;
        }
    }
}

bool TextEngine::has_layout(TextLayoutId id) const {
    return state_ && state_->find_layout(id) != nullptr;
}

bool TextEngine::prepare_glyph_atlas(TextLayoutId id, int32_t line_index, float pixel_scale,
                                     GlyphMode mode) {
    PreparedGlyphs tmp;
    const auto *layout = state_ ? state_->find_layout(id) : nullptr;
    if (!layout)
        return false;
    if (line_index < 0)
        return prepare_glyphs_internal(id, 0.0f, 0.0f, pixel_scale, mode, tmp, 0,
                                       static_cast<int32_t>(layout->lines.size()), 0.0f, 0.0f);
    return prepare_glyphs_for_line(id, static_cast<uint32_t>(line_index), 0.0f, 0.0f, pixel_scale,
                                   mode, tmp);
}

bool TextEngine::prepare_glyphs(float origin_x, float origin_y, float pixel_scale, GlyphMode mode,
                                PreparedGlyphs &output, const TextPaintRuns &paint) {
    const auto *layout = state_ ? state_->active_layout() : nullptr;
    if (!layout)
        return false;
    return prepare_glyphs_internal(layout->id, origin_x, origin_y, pixel_scale, mode, output, 0,
                                   static_cast<int32_t>(layout->lines.size()), 0.0f, 0.0f, -1, -1,
                                   GlyphPreparation::Rasterize, {}, paint);
}

std::pair<uint32_t, uint32_t> TextEngine::visible_lines(float min_y, float max_y) const {
    const auto *layout = state_ ? state_->active_layout() : nullptr;
    if (!layout || layout->lines.empty())
        return {0, 0};
    uint32_t first = static_cast<uint32_t>(layout->lines.size());
    uint32_t end = 0;
    for (uint32_t i = 0; i < layout->lines.size(); ++i) {
        const auto &l = layout->lines[i];
        if (l.y + l.height >= min_y && l.y <= max_y) {
            if (first > i)
                first = i;
            end = i + 1;
        }
    }
    return first < end ? std::make_pair(first, end) : std::make_pair(0u, 0u);
}

TextRect TextEngine::line_bounds(uint32_t index) const {
    const auto *layout = state_ ? state_->active_layout() : nullptr;
    if (!layout || index >= layout->lines.size())
        return {};
    const auto &l = layout->lines[index];
    return {l.x, l.y, l.width, l.height};
}

std::vector<TextRect> TextEngine::line_rects(int32_t start, int32_t end, float min_y,
                                             float max_y) const {
    std::vector<TextRect> rects;
    const auto *layout = state_ ? state_->active_layout() : nullptr;
    if (!layout)
        return rects;
    for (const auto &l : layout->lines) {
        if (l.y + l.height < min_y || l.y > max_y)
            continue;
        if (l.cp_raw_end < start || l.cp_start > end)
            continue;
        rects.push_back({l.x, l.y, l.width, l.height});
    }
    return rects;
}

bool TextEngine::prepare_glyphs_for_lines(uint32_t first, uint32_t end, float origin_x,
                                          float origin_y, float pixel_scale, GlyphMode mode,
                                          PreparedGlyphs &output, const TextPaintRuns &paint) {
    const auto *layout = state_ ? state_->active_layout() : nullptr;
    if (!layout || first > end || end > layout->lines.size())
        return false;
    return prepare_glyphs_internal(layout->id, origin_x, origin_y, pixel_scale, mode, output,
                                   static_cast<int32_t>(first), static_cast<int32_t>(end), 0.0f,
                                   0.0f, static_cast<int32_t>(first), static_cast<int32_t>(end),
                                   GlyphPreparation::Rasterize, {}, paint);
}

bool TextEngine::prepare_glyphs_for_line(uint32_t line_index, float origin_x, float origin_y,
                                         float pixel_scale, GlyphMode mode,
                                         PreparedGlyphs &output) {
    const auto *layout = state_ ? state_->active_layout() : nullptr;
    if (!layout)
        return false;
    return prepare_glyphs_for_line(layout->id, line_index, origin_x, origin_y, pixel_scale, mode,
                                   output);
}

bool TextEngine::prepare_glyphs_for_line(TextLayoutId id, uint32_t line_index, float origin_x,
                                         float origin_y, float pixel_scale, GlyphMode mode,
                                         PreparedGlyphs &output, GlyphPreparation preparation,
                                         GlyphWindow window, const TextPaintRuns &paint) {
    const auto *layout = state_ ? state_->find_layout(id) : nullptr;
    if (!layout || line_index >= layout->lines.size())
        return false;
    return prepare_glyphs_internal(
        id, origin_x, origin_y, pixel_scale, mode, output, static_cast<int32_t>(line_index),
        static_cast<int32_t>(line_index + 1), 0.0f, 0.0f, static_cast<int32_t>(line_index), -1,
        preparation, window, paint);
}

std::shared_ptr<const PreparedGlyphs>
TextEngine::published_glyphs(TextLayoutId id, float origin_x, float origin_y, float pixel_scale,
                             GlyphMode mode, GlyphTint tint, const TextPaintRuns &ranges,
                             GlyphPreparation preparation) {
    return publish_glyphs(id, -1, origin_x, origin_y, pixel_scale, mode, tint, ranges, -1,
                          preparation);
}

std::shared_ptr<const PreparedGlyphs> TextEngine::published_glyphs_for_lines(
    TextLayoutId id, uint32_t first, uint32_t end, float origin_x, float origin_y,
    float pixel_scale, GlyphMode mode, GlyphTint tint, const TextPaintRuns &ranges) {
    return publish_glyphs(id, static_cast<int32_t>(first), origin_x, origin_y, pixel_scale, mode,
                          tint, ranges, static_cast<int32_t>(end));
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
    if (!valid())
        return {};
    const auto *layout = state_->find_layout(id);
    const auto raster_scale = text_raster_scale(pixel_scale);
    if (!layout || raster_scale.key <= 0 || !valid_paint_runs(ranges))
        return {};

    const int32_t first = line_index < 0 ? 0 : line_index;
    const int32_t last = line_index < 0 ? static_cast<int32_t>(layout->lines.size())
                                        : (end_line < 0 ? line_index + 1 : end_line);
    if (first < 0 || last < first || last > static_cast<int32_t>(layout->lines.size()))
        return {};

    uint64_t key = mix64(0, static_cast<uint64_t>(id));
    key = mix64(key, layout->generation);
    key = mix64(key, state_->font_collection->generation());
    key = mix64(key, state_->atlas.atlas_generation_key);
    key = mix64(key, static_cast<uint64_t>(raster_scale.key));
    key = mix64(key, static_cast<uint64_t>(first));
    key = mix64(key, static_cast<uint64_t>(last));
    uint32_t ox_bits = 0, oy_bits = 0;
    std::memcpy(&ox_bits, &origin_x, 4);
    std::memcpy(&oy_bits, &origin_y, 4);
    key = mix64(key, ox_bits);
    key = mix64(key, oy_bits);
    key = mix64(key, (uint64_t(tint.red) << 24) | (uint64_t(tint.green) << 16) |
                         (uint64_t(tint.blue) << 8) | uint64_t(tint.alpha));
    for (const auto &r : ranges) {
        key = mix64(key, static_cast<uint64_t>(r.start));
        key = mix64(key, static_cast<uint64_t>(r.end));
        key = mix64(key, r.flags);
        for (const GlyphTint &color : {r.color, r.decoration_color, r.mark_color})
            key = mix64(key, (uint64_t(color.red) << 24) | (uint64_t(color.green) << 16) |
                                 (uint64_t(color.blue) << 8) | uint64_t(color.alpha));
    }

    auto cached = state_->published_weak.find(key);
    if (cached != state_->published_weak.end()) {
        if (auto locked = cached->second.lock()) {
            if (prepared_glyphs_current(*locked))
                return locked;
        }
    }

    auto snapshot = std::make_shared<PreparedGlyphs>();
    snapshot->origin_x = origin_x;
    snapshot->origin_y = origin_y;
    snapshot->pixel_scale = raster_scale.value;
    snapshot->mode = GlyphMode::Alpha;
    snapshot->layout_id = id;
    snapshot->layout_generation = layout->generation;
    snapshot->grid_revision = layout->grid_revision;
    snapshot->first_line = line_index;
    snapshot->end_line = end_line;
    if (line_index >= 0 && end_line < 0 &&
        static_cast<std::size_t>(line_index) < layout->line_revisions.size())
        snapshot->line_revision = layout->line_revisions[static_cast<std::size_t>(line_index)];

    const auto &t = layout->text;
    const bool draws_quads = paint_runs_draw_quads(ranges);
    // Copy the solid block slice by value so page recycling in emit_run cannot leave a dangling
    // pointer into run_cache; append_solid re-fetches it if its page was recycled.
    RunSlice solid_slice{};
    bool has_solid = false;
    const auto fetch_solid = [&]() {
        const CachedRun *block = state_->atlas.solid_block();
        if (block && !block->slices.empty()) {
            solid_slice = block->slices.front();
            has_solid = true;
        } else {
            has_solid = false;
        }
    };
    if (draws_quads)
        fetch_solid();

    // Appends a quad, corners from the top left clockwise, to its page's batch.
    const auto append_quad = [&](const AtlasPage &page, const std::array<GlyphVertex, 4> &corners,
                                 GlyphSourceRange source) {
        const uint32_t v0 = static_cast<uint32_t>(snapshot->vertices.size());
        const uint32_t i0 = static_cast<uint32_t>(snapshot->indices.size());
        snapshot->vertices.insert(snapshot->vertices.end(), corners.begin(), corners.end());
        for (uint32_t index : {0u, 1u, 2u, 0u, 2u, 3u})
            snapshot->indices.push_back(v0 + index);
        source.first_vertex = v0;
        source.vertex_count = 4;
        snapshot->source_ranges.push_back(source);
        if (!snapshot->batches.empty() && snapshot->batches.back().atlas.value == page.id.value &&
            snapshot->batches.back().atlas_generation == page.generation &&
            snapshot->batches.back().mode == GlyphMode::Alpha) {
            snapshot->batches.back().vertex_count += 4;
            snapshot->batches.back().index_count += 6;
        } else {
            snapshot->batches.push_back({page.id, page.generation, GlyphMode::Alpha, v0, 4, i0, 6});
        }
    };

    // A solid rectangle, from the origin, over the solid block's middle texel.
    const auto append_solid = [&](float x, float y, float w, float h, GlyphQuadKind kind,
                                  int32_t start, int32_t end) {
        if (!draws_quads || !(w > 0.0f) || !(h > 0.0f))
            return;
        if (!has_solid || solid_slice.page_index >= state_->atlas.pages.size() ||
            state_->atlas.pages[solid_slice.page_index].generation != solid_slice.generation) {
            fetch_solid();
            if (!has_solid)
                return;
        }
        const float u = static_cast<float>(solid_slice.x) + kSolidBlock * 0.5f;
        const float v = static_cast<float>(solid_slice.y) + kSolidBlock * 0.5f;
        x += origin_x;
        y += origin_y;
        append_quad(state_->atlas.pages[solid_slice.page_index],
                    {GlyphVertex{x, y, u, v, 255, 255, 255, 255},
                     GlyphVertex{x + w, y, u, v, 255, 255, 255, 255},
                     GlyphVertex{x + w, y + h, u, v, 255, 255, 255, 255},
                     GlyphVertex{x, y + h, u, v, 255, 255, 255, 255}},
                    {0, 4, start, end, kind});
    };

    // A run is rasterized once, so its letters keep their joined shapes, and drawn as one quad.
    // When a paint run covers only part of it, the quad is cut at the graphemes' edges, each piece
    // naming its grapheme, so a color range tints exactly its graphemes as per-glyph quads would.
    // Only then are the edges needed, which the browser lays the text out to answer.
    auto emit_run = [&](const LineRecord &line, const VisualRun &run, float line_x,
                        float baseline_y) {
        const StyleSpan &style = layout->spans[run.span];
        // An object draws nothing: its owner draws into its box.
        if (style.is_object())
            return;
        const std::size_t b0 = t.byte_at(run.cp_start);
        const std::size_t b1 = t.byte_at(run.cp_end);
        const auto *raster =
            state_->rasterize_or_get(style.font, style.options.letter_spacing, t.utf8.data() + b0,
                                     b1 - b0, run.rtl, raster_scale);
        if (!raster)
            return;
        const float x0 = origin_x + line_x + run.x + raster->ox;
        const float y0 = origin_y + baseline_y + raster->oy;
        const float y1 = y0 + static_cast<float>(raster->h) / raster_scale.value;
        const auto x_at = [&](int32_t column) {
            return x0 + static_cast<float>(column) / raster_scale.value;
        };
        // The columns [left, right) of the raster, as a quad from each slice they cross.
        const auto emit_columns = [&](int32_t left, int32_t right, const GraphemeEdge &piece) {
            for (const auto &slice : raster->slices) {
                const int32_t from = std::max(left, slice.column);
                const int32_t to = std::min(right, slice.column + slice.w);
                if (from >= to && !(left == right && from == left))
                    continue;
                const float v_top = static_cast<float>(slice.y);
                const float v_bot = static_cast<float>(slice.y + raster->h);
                const auto u_at = [&](int32_t column) {
                    return static_cast<float>(slice.x + column - slice.column);
                };
                append_quad(state_->atlas.pages[slice.page_index],
                            {GlyphVertex{x_at(from), y0, u_at(from), v_top, 255, 255, 255, 255},
                             GlyphVertex{x_at(to), y0, u_at(to), v_top, 255, 255, 255, 255},
                             GlyphVertex{x_at(to), y1, u_at(to), v_bot, 255, 255, 255, 255},
                             GlyphVertex{x_at(from), y1, u_at(from), v_bot, 255, 255, 255, 255}},
                            {0, 4, piece.start, piece.end});
                if (left == right)
                    break;
            }
        };

        if (!paint_runs_split(ranges, run.cp_start, run.cp_end)) {
            emit_columns(0, raster->w, {run.cp_start, run.cp_end, 0.0f, 0.0f, run.rtl});
            return;
        }
        std::vector<const GraphemeEdge *> pieces;
        for (const auto &edge : state_->line_edges(*layout, line))
            if (edge.start >= run.cp_start && edge.end <= run.cp_end)
                pieces.push_back(&edge);
        // Pieces meet at the next grapheme's left edge, rounded to a whole texel column of the
        // raster, so each piece keeps the 1:1 texel mapping the renderer snaps whole runs by; the
        // outer ones reach the raster's ink.
        int32_t left = 0;
        for (std::size_t i = 0; i < pieces.size(); ++i) {
            int32_t right = raster->w;
            if (i + 1 < pieces.size()) {
                const float edge =
                    (origin_x + line_x + pieces[i + 1]->left - x0) * raster_scale.value;
                right = std::clamp(static_cast<int32_t>(std::lround(edge)), left, raster->w);
            }
            emit_columns(left, right, *pieces[i]);
            left = right;
        }
    };

    // The code point ranges where a line meets the paint runs with any of `flags`, as
    // `visit(run, start, end)`.
    const auto for_each_painted = [&](const LineRecord &line, uint8_t flags, auto &&visit) {
        auto run =
            std::partition_point(ranges.begin(), ranges.end(), [&](const TextPaintRun &value) {
                return value.end <= line.cp_start;
            });
        for (; run != ranges.end() && run->start < line.cp_raw_end; ++run) {
            const int32_t start = std::max(run->start, line.cp_start);
            const int32_t end = std::min(run->end, line.cp_raw_end);
            if ((run->flags & flags) && start < end)
                visit(*run, start, end);
        }
    };
    // Calls `piece(x, width)` for each visual piece of [start, end) on a line, from the line's left
    // edge, spanning the graphemes that start in it: a run's part, merged with the next run's when
    // the range crosses from one to the other, as Skribidi reports a range's bounds.
    const auto for_each_piece = [&](const LineRecord &line, int32_t start, int32_t end,
                                    auto &&piece) {
        const auto &edges = state_->line_edges(*layout, line);
        float open_left = 0.0f, open_right = 0.0f;
        bool open = false;
        for (const auto &run : line.runs) {
            const int32_t from = std::max(start, run.cp_start);
            const int32_t to = std::min(end, run.cp_end);
            float left = std::numeric_limits<float>::infinity();
            float right = -std::numeric_limits<float>::infinity();
            // Whether the range holds the run's leftmost and rightmost graphemes.
            bool holds_left = false, holds_right = false;
            float run_left = std::numeric_limits<float>::infinity();
            float run_right = -std::numeric_limits<float>::infinity();
            for (const auto &edge : edges) {
                if (edge.start < run.cp_start || edge.start >= run.cp_end)
                    continue;
                const bool held = edge.start >= from && edge.start < to;
                if (edge.left < run_left) {
                    run_left = edge.left;
                    holds_left = held;
                }
                if (edge.right > run_right) {
                    run_right = edge.right;
                    holds_right = held;
                }
                if (held) {
                    left = std::min(left, edge.left);
                    right = std::max(right, edge.right);
                }
            }
            if (!(left < right)) {
                if (open)
                    piece(open_left, open_right - open_left);
                open = false;
                continue;
            }
            if (open && holds_left) {
                open_right = right;
            } else {
                if (open)
                    piece(open_left, open_right - open_left);
                open_left = left;
                open_right = right;
            }
            open = holds_right;
            if (!open)
                piece(open_left, open_right - open_left);
        }
        if (open)
            piece(open_left, open_right - open_left);
    };
    // A decorated range's lines, as the native engine places them from its glyphs' faces: the
    // underline below the lowest face's, the strikeout through the faces' average, each as thick
    // as their average. Offsets are from the baseline, in layout units.
    struct LineDecoration {
        float underline = -std::numeric_limits<float>::infinity();
        float underline_size = 0.0f;
        float strikeout = 0.0f;
        float strikeout_size = 0.0f;
        int32_t glyphs = 0;
    };
    const auto &collection = *state_->font_collection->state_;
    const auto decoration_of = [&](int32_t start, int32_t end) {
        LineDecoration noted;
        std::size_t span = layout->spans.size();
        decltype(collection.fallback(FontFamily::Default)) order;
        std::size_t face = 0;
        for (int32_t at = start; at < end; ++at) {
            const uint32_t cp = t.codepoints[static_cast<std::size_t>(at)];
            if (is_hard_break_cp(cp))
                continue;
            if (const std::size_t here = State::span_at(layout->spans, at); here != span) {
                span = here;
                order = collection.fallback(layout->spans[span].options.family);
                face = 0;
            }
            // Spaces and controls take the face of the text before them.
            if (cp >= 0x20u && !is_whitespace_cp(cp)) {
                face = 0;
                while (face < order.size() && !order[face]->covers(cp))
                    ++face;
            }
            const auto &options = layout->spans[span].options;
            const DecorationMetrics metrics =
                face < order.size()
                    ? order[face]->decoration(options.font_weight,
                                              options.font_style == FontStyle::Italic)
                    : DecorationMetrics{};
            noted.underline =
                std::max(noted.underline, metrics.underline_offset * options.font_size);
            noted.underline_size += metrics.underline_size * options.font_size;
            noted.strikeout += metrics.strikeout_offset * options.font_size;
            noted.strikeout_size += metrics.strikeout_size * options.font_size;
            ++noted.glyphs;
        }
        return noted;
    };
    // A line at least a device pixel thick, on whole device pixels.
    const auto snap = [&](float value) {
        return std::round(value * raster_scale.value) / raster_scale.value;
    };
    const auto thick = [&](float value) {
        return std::max(1.0f, std::round(value * raster_scale.value)) / raster_scale.value;
    };

    // One line's glyphs are placed from the line's top-left corner, and a range of lines' from the
    // layout's, as the native engine places them. Marks go under every glyph, lines over them.
    const bool line_origin = line_index >= 0 && end_line < 0;
    for (int32_t li = first; li < last; ++li) {
        const auto &line = layout->lines[static_cast<std::size_t>(li)];
        const float line_x = line_origin ? 0.0f : line.x;
        const float top = line_origin ? 0.0f : line.y;
        const float by = top + line.baseline;
        if (draws_quads)
            for_each_painted(line, TextPaintMark,
                             [&](const TextPaintRun &, int32_t start, int32_t end) {
                                 for_each_piece(line, start, end, [&](float x, float w) {
                                     append_solid(line_x + x, top, w, line.height,
                                                  GlyphQuadKind::Mark, start, end);
                                 });
                             });
        for (const auto &run : line.runs)
            emit_run(line, run, line_x, by);
        if (!draws_quads)
            continue;
        for_each_painted(line, TextPaintUnderline | TextPaintStrikethrough,
                         [&](const TextPaintRun &run, int32_t start, int32_t end) {
                             const LineDecoration noted = decoration_of(start, end);
                             if (noted.glyphs == 0)
                                 return;
                             const float glyphs = static_cast<float>(noted.glyphs);
                             for_each_piece(line, start, end, [&](float x, float w) {
                                 if (run.flags & TextPaintUnderline)
                                     append_solid(line_x + x, snap(by + noted.underline), w,
                                                  thick(noted.underline_size / glyphs),
                                                  GlyphQuadKind::Decoration, start, end);
                                 if (run.flags & TextPaintStrikethrough) {
                                     const float size = thick(noted.strikeout_size / glyphs);
                                     append_solid(line_x + x,
                                                  snap(by + noted.strikeout / glyphs - size * 0.5f),
                                                  w, size, GlyphQuadKind::Decoration, start, end);
                                 }
                             });
                         });
    }

    (void)mode;
    (void)preparation;
    (void)window;
    apply_paint_colors(*snapshot, tint, ranges);
    snapshot->publication_key = key;
    ++state_->stats.prepared_batch_count;

    if (state_->published_weak.size() > 1024) {
        for (auto it = state_->published_weak.begin(); it != state_->published_weak.end();) {
            if (it->second.expired())
                it = state_->published_weak.erase(it);
            else
                ++it;
        }
    }
    state_->published_weak[key] = snapshot;
    if (state_->published_recent.size() < 256)
        state_->published_recent.push_back(snapshot);
    else {
        state_->published_recent[state_->published_recent_cursor] = snapshot;
        state_->published_recent_cursor = (state_->published_recent_cursor + 1) & 255;
    }
    return snapshot;
}

bool TextEngine::prepare_glyphs_internal(TextLayoutId id, float origin_x, float origin_y,
                                         float pixel_scale, GlyphMode mode, PreparedGlyphs &output,
                                         int32_t line_start, int32_t line_end, float, float,
                                         int32_t line_index, int32_t end_line,
                                         GlyphPreparation preparation, GlyphWindow window,
                                         const TextPaintRuns &paint) {
    auto snap = publish_glyphs(id, line_index < 0 ? line_start : line_index, origin_x, origin_y,
                               pixel_scale, mode, {}, paint, line_index < 0 ? line_end : end_line,
                               preparation, window);
    if (!snap)
        return false;
    output = *snap;
    return true;
}

bool TextEngine::prepared_glyphs_current(const PreparedGlyphs &glyphs) const {
    if (!state_)
        return false;
    const auto *layout = state_->find_layout(glyphs.layout_id);
    if (!layout || layout->generation != glyphs.layout_generation)
        return false;
    for (const auto &batch : glyphs.batches) {
        bool ok = false;
        for (const auto &page : state_->atlas.pages) {
            if (page.id.value == batch.atlas.value && page.generation == batch.atlas_generation) {
                ok = true;
                break;
            }
        }
        if (!ok)
            return false;
    }
    return true;
}

bool TextEngine::set_grid_positions(const std::vector<float> &positions, bool *changed) {
    auto *layout = state_ ? state_->active_layout() : nullptr;
    if (!layout)
        return false;
    const bool diff = layout->grid_positions != positions;
    if (diff) {
        layout->grid_positions = positions;
        ++layout->grid_revision;
    }
    if (changed)
        *changed = diff;
    return true;
}

int32_t TextEngine::text_count() const {
    const auto *layout = state_ ? state_->active_layout() : nullptr;
    return layout ? layout->text.count() : 0;
}

TextRect TextEngine::bounds() const {
    const auto *layout = state_ ? state_->active_layout() : nullptr;
    return layout ? layout->result.bounds : TextRect{};
}

TextPosition TextEngine::hit_test(float x, float y) const {
    const auto *layout = state_ ? state_->active_layout() : nullptr;
    if (!layout || layout->lines.empty())
        return {};
    std::size_t li = 0;
    for (std::size_t i = 0; i < layout->lines.size(); ++i) {
        li = i;
        if (y < layout->lines[i].y + layout->lines[i].height)
            break;
    }
    const auto &line = layout->lines[li];
    const int32_t first = line.cp_start;
    const int32_t last = state_->last_grapheme(*layout, line);
    TextPosition result{};
    if (x < line.x) {
        result = layout->rtl ? TextPosition{last, kAffinityEol} : TextPosition{first, kAffinitySol};
    } else if (x >= line.x + line.width) {
        result = layout->rtl ? TextPosition{first, kAffinitySol} : TextPosition{last, kAffinityEol};
    } else {
        state_->walk_carets(
            *layout, line,
            [&](float stop_x, float mid, const CaretSide &left, const CaretSide &right) {
                if (x < stop_x) {
                    result = left.position;
                    return true;
                }
                if (x < stop_x + mid) {
                    result = right.position;
                    return true;
                }
                return false;
            });
    }
    // A click does not place the caret after the line's break.
    if ((result.affinity == kAffinityLeading || result.affinity == kAffinityEol) &&
        result.offset == last && result.offset < layout->text.count()) {
        const uint32_t cp = layout->text.codepoints[static_cast<std::size_t>(last)];
        if (cp < 0x20u || (cp >= 0x7Fu && cp < 0xA0u) || cp == 0x2028u || cp == 0x2029u)
            result.affinity = kAffinityTrailing;
    }
    return result;
}

int32_t TextEngine::offset_from_position(TextPosition position) const {
    const auto *layout = state_ ? state_->active_layout() : nullptr;
    return layout ? state_->offset_of(*layout, position) : 0;
}

TextCaret TextEngine::caret(TextPosition position) const {
    const auto *layout = state_ ? state_->active_layout() : nullptr;
    if (!layout || layout->lines.empty())
        return {};
    const auto &line = layout->lines[state_->line_of(*layout, position.offset)];
    const int32_t requested = state_->offset_of(*layout, position);
    float x = line.x;
    uint8_t direction = layout->rtl ? kDirectionRtl : kDirectionLtr;
    const auto caret_at = [&]() -> TextCaret {
        if (!layout->grid_positions.empty() &&
            static_cast<std::size_t>(requested) < layout->grid_positions.size())
            x = layout->grid_positions[static_cast<std::size_t>(requested)];
        return {x, line.y + line.baseline, -line.ascent, line.descent, 0.0f, direction};
    };
    // The start of a left-to-right line is its first stop, wherever its graphemes' edges are.
    if (!layout->rtl && position.offset == line.cp_start && !line.runs.empty() &&
        (position.affinity == 0 || position.affinity == kAffinitySol)) {
        x = line.x + line.runs.front().x;
        return caret_at();
    }
    int32_t nearest_distance = std::numeric_limits<int32_t>::max();
    state_->walk_carets(
        *layout, line, [&](float stop_x, float, const CaretSide &left, const CaretSide &right) {
            for (const auto *side : {&left, &right}) {
                if (side->position.offset == position.offset &&
                    side->position.affinity == position.affinity) {
                    x = stop_x;
                    direction = side->direction;
                    return true;
                }
                // A position no stop names exactly takes the stop nearest its offset.
                const int32_t distance =
                    std::abs(state_->offset_of(*layout, side->position) - requested);
                if (distance < nearest_distance) {
                    nearest_distance = distance;
                    x = stop_x;
                    direction = side->direction;
                }
            }
            return false;
        });
    return caret_at();
}

void TextEngine::set_code_word_boundaries(bool enabled) {
    if (state_)
        state_->code_word_boundaries = enabled;
}

TextPosition TextEngine::word_start(TextPosition position) const {
    auto r = word_range_at(position.offset);
    return {r.start, 0};
}

TextPosition TextEngine::word_end(TextPosition position) const {
    auto r = word_range_at(position.offset);
    return {r.end, 0};
}

int32_t TextEngine::next_grapheme(int32_t offset) const {
    const auto *layout = state_ ? state_->active_layout() : nullptr;
    if (!layout)
        return 0;
    const int32_t n = layout->text.count();
    return std::clamp(state_->next_grapheme(*layout, std::clamp(offset, 0, n)), 0, n);
}

int32_t TextEngine::previous_grapheme(int32_t offset) const {
    const auto *layout = state_ ? state_->active_layout() : nullptr;
    if (!layout)
        return 0;
    const int32_t n = layout->text.count();
    return std::clamp(state_->previous_grapheme(*layout, std::clamp(offset, 0, n)), 0, n);
}

int32_t TextEngine::align_grapheme(int32_t offset) const {
    const auto *layout = state_ ? state_->active_layout() : nullptr;
    if (!layout)
        return 0;
    const int32_t n = layout->text.count();
    const int32_t clamped = std::clamp(offset, 0, n);
    if (clamped <= 0 || clamped >= n)
        return clamped;
    return state_->previous_grapheme(*layout, clamped + 1);
}

TextRange TextEngine::word_range_at(int32_t offset) const {
    const auto *layout = state_ ? state_->active_layout() : nullptr;
    if (!layout)
        return {0, 0};
    const int32_t n = layout->text.count();
    if (n == 0)
        return {0, 0};
    const int32_t p = std::clamp(offset, 0, n - 1);
    if (!state_->code_word_boundaries) {
        int s = 0, e = 0;
        if (nkcanvas_canvas_word_range(layout->text.utf8.data(),
                                       static_cast<int>(layout->text.utf8.size()), p, &s, &e))
            return {std::clamp(s, 0, n), std::clamp(e, 0, n)};
    }
    const bool word = is_word_cp(layout->text.codepoints[static_cast<std::size_t>(p)]);
    int32_t s = p, e = p + 1;
    while (s > 0 && is_word_cp(layout->text.codepoints[static_cast<std::size_t>(s - 1)]) == word)
        --s;
    while (e < n && is_word_cp(layout->text.codepoints[static_cast<std::size_t>(e)]) == word)
        ++e;
    return {s, e};
}

TextRange TextEngine::line_range_at(int32_t offset) const {
    const auto *layout = state_ ? state_->active_layout() : nullptr;
    if (!layout || layout->lines.empty())
        return {0, 0};
    const int32_t p = std::clamp(offset, 0, layout->text.count());
    for (const auto &l : layout->lines) {
        if (p >= l.cp_start && p <= l.cp_end)
            return {l.cp_start, l.cp_end};
    }
    const auto &last = layout->lines.back();
    return {last.cp_start, last.cp_end};
}

int32_t TextEngine::move_word(int32_t offset, int32_t direction, bool) const {
    const auto *layout = state_ ? state_->active_layout() : nullptr;
    if (!layout)
        return 0;
    const int32_t n = layout->text.count();
    int32_t p = std::clamp(offset, 0, n);
    if (direction > 0) {
        while (p < n && is_whitespace_cp(layout->text.codepoints[static_cast<std::size_t>(p)]))
            ++p;
        while (p < n && is_word_cp(layout->text.codepoints[static_cast<std::size_t>(p)]))
            ++p;
    } else if (direction < 0) {
        while (p > 0 && is_whitespace_cp(layout->text.codepoints[static_cast<std::size_t>(p - 1)]))
            --p;
        while (p > 0 && is_word_cp(layout->text.codepoints[static_cast<std::size_t>(p - 1)]))
            --p;
    }
    return p;
}

int32_t TextEngine::move_paragraph(int32_t offset, int32_t direction, bool) const {
    const auto *layout = state_ ? state_->active_layout() : nullptr;
    if (!layout)
        return 0;
    const int32_t n = layout->text.count();
    int32_t p = std::clamp(offset, 0, n);
    if (direction > 0) {
        while (p < n && !is_hard_break_cp(layout->text.codepoints[static_cast<std::size_t>(p)]))
            ++p;
        if (p < n)
            ++p;
    } else if (direction < 0) {
        if (p > 0)
            --p;
        while (p > 0 && !is_hard_break_cp(layout->text.codepoints[static_cast<std::size_t>(p - 1)]))
            --p;
    }
    return p;
}

bool TextEngine::object_rect(int32_t offset, TextRect &out) const {
    const auto *layout = state_ ? state_->active_layout() : nullptr;
    if (!layout)
        return false;
    for (const auto &line : layout->lines)
        for (const auto &run : line.runs) {
            const StyleSpan &span = layout->spans[run.span];
            if (!span.is_object() || run.cp_start != offset)
                continue;
            const auto metrics =
                state_->object_metrics(layout->spans, run.span, line.cp_start, line.cp_end);
            out = {line.x + run.x, line.y + line.baseline - metrics.ascent, span.object_width,
                   span.object_height};
            return true;
        }
    return false;
}

std::vector<TextRect> TextEngine::selection_rects(TextPosition start, TextPosition end) const {
    std::vector<TextRect> out;
    const auto *layout = state_ ? state_->active_layout() : nullptr;
    if (!layout)
        return out;
    int32_t a = state_->offset_of(*layout, start);
    int32_t b = state_->offset_of(*layout, end);
    if (a > b)
        std::swap(a, b);
    if (a == b)
        return out;
    for (const auto &l : layout->lines) {
        // Selected graphemes side by side on the line make one rectangle; bidi text can split a
        // range into several.
        bool covered = false;
        bool open = false;
        for (const auto &edge : state_->line_edges(*layout, l)) {
            const bool selected = edge.start >= a && edge.start < b;
            if (selected && open) {
                out.back().width = std::max(out.back().width, l.x + edge.right - out.back().x);
            } else if (selected) {
                out.push_back({l.x + edge.left, l.y, edge.right - edge.left, l.height});
                covered = true;
            }
            open = selected;
        }
        // A selection running on past a line it does not otherwise touch marks the line's end.
        if (!covered && a <= l.cp_end && b > l.cp_end && l.cp_raw_end > l.cp_end)
            out.push_back({layout->rtl ? l.x : l.x + l.width, l.y, 0.0f, l.height});
    }
    return out;
}

uint64_t TextEngine::font_collection_generation() const {
    return state_ && state_->font_collection ? state_->font_collection->generation() : 0;
}

uint64_t TextEngine::layout_generation() const {
    const auto *layout = state_ ? state_->active_layout() : nullptr;
    return layout ? layout->generation : 0;
}

TextLayoutId TextEngine::active_layout_id() const {
    return state_ ? state_->active_id : 0;
}
uint32_t TextEngine::layout_build_count() const {
    return state_ ? state_->layout_builds : 0;
}
uint32_t TextEngine::atlas_texture_count() const {
    return state_ ? static_cast<uint32_t>(state_->atlas.pages.size()) : 0;
}
uint32_t TextEngine::scale_generation() const {
    return state_ ? state_->scale_gen : 0;
}
TextEngineStats TextEngine::stats() const {
    if (!state_)
        return TextEngineStats{};
    TextEngineStats result = state_->stats;
    result.atlas_pages = state_->atlas.pages.size();
    result.atlas_bytes =
        state_->atlas.pages.size() * static_cast<uint64_t>(kAtlasSize) * kAtlasSize;
    return result;
}

std::vector<AtlasUpload> TextEngine::pending_atlas_uploads() const {
    return atlas_uploads(false);
}

std::vector<AtlasUpload> TextEngine::atlas_uploads(bool include_clean) const {
    std::vector<AtlasUpload> out;
    if (!state_)
        return out;
    for (std::size_t i = 0; i < state_->atlas.pages.size(); ++i) {
        const auto &page = state_->atlas.pages[i];
        if (!include_clean && !page.dirty)
            continue;
        AtlasUpload u{};
        u.texture = page.id;
        u.texture_index = static_cast<uint8_t>(i);
        u.format = AtlasTextureFormat::R8Mask;
        u.bytes_per_pixel = 1;
        u.texture_width = kAtlasSize;
        u.texture_height = kAtlasSize;
        u.row_pitch = kAtlasSize;
        if (page.dirty) {
            u.x = page.dirty_x0;
            u.y = page.dirty_y0;
            u.width = page.dirty_x1 - page.dirty_x0;
            u.height = page.dirty_y1 - page.dirty_y0;
        } else {
            u.x = 0;
            u.y = 0;
            u.width = kAtlasSize;
            u.height = kAtlasSize;
        }
        u.pixels = page.pixels.data();
        u.dirty = page.dirty;
        u.generation = page.generation;
        u.dirty_epoch = page.dirty_epoch;
        u.owner = page.owner;
        out.push_back(std::move(u));
    }
    return out;
}

bool TextEngine::acknowledge_atlas_upload(AtlasTextureId texture, uint64_t dirty_epoch) {
    if (!state_)
        return false;
    for (auto &page : state_->atlas.pages) {
        if (page.id.value == texture.value) {
            if (page.dirty_epoch == dirty_epoch) {
                page.dirty = false;
                return true;
            }
            return false;
        }
    }
    return false;
}

} // namespace nkcanvas
