#ifndef NATIVEKIT_CANVAS_BUILDER_H
#define NATIVEKIT_CANVAS_BUILDER_H

/**
 * Optional header-only C99 command-stream builder for NativeKit::canvas.
 *
 * Packs validated display-list command records into a reusable byte buffer and
 * submits them to an nkcanvas_display_list in a single call. Introduces no ABI
 * symbols; callers may use it from C or C++ or pack the wire structs directly.
 */

#include "nativekit_canvas.h"

#include <stdlib.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

/** Reusable growable byte buffer that records NativeKit Canvas display-list commands. */
typedef struct nkcanvas_builder {
    uint8_t *data;
    size_t size;
    size_t capacity;
    int out_of_memory;
} nkcanvas_builder;

/** Initializes an empty builder. */
static inline void nkcanvas_builder_init(nkcanvas_builder *builder) {
    if (!builder)
        return;
    builder->data = NULL;
    builder->size = 0;
    builder->capacity = 0;
    builder->out_of_memory = 0;
}

/** Clears recorded commands while keeping allocated buffer capacity for reuse. */
static inline void nkcanvas_builder_reset(nkcanvas_builder *builder) {
    if (!builder)
        return;
    builder->size = 0;
    builder->out_of_memory = 0;
}

/** Frees the builder's internal byte buffer. Safe to call repeatedly. */
static inline void nkcanvas_builder_destroy(nkcanvas_builder *builder) {
    if (!builder)
        return;
    free(builder->data);
    builder->data = NULL;
    builder->size = 0;
    builder->capacity = 0;
    builder->out_of_memory = 0;
}

static inline int nkcanvas_builder__append(nkcanvas_builder *builder, const void *bytes, size_t count) {
    if (!builder || builder->out_of_memory)
        return 0;
    if (count == 0)
        return 1;
    if (count > ((size_t)-1) - builder->size) {
        builder->out_of_memory = 1;
        return 0;
    }
    const size_t needed = builder->size + count;
    if (needed > builder->capacity) {
        size_t next = builder->capacity ? builder->capacity : 256;
        while (next < needed) {
            if (next > ((size_t)-1) / 2) {
                next = needed;
                break;
            }
            next *= 2;
        }
        uint8_t *grown = (uint8_t *)realloc(builder->data, next);
        if (!grown) {
            builder->out_of_memory = 1;
            return 0;
        }
        builder->data = grown;
        builder->capacity = next;
    }
    memcpy(builder->data + builder->size, bytes, count);
    builder->size = needed;
    return 1;
}

static inline nkcanvas_command_header nkcanvas_builder__header(nkcanvas_command_opcode opcode,
                                                               uint16_t version, uint32_t size) {
    nkcanvas_command_header header;
    header.opcode = opcode;
    header.version = version;
    header.size = size;
    return header;
}

/** Submits the recorded commands to `list`, or returns NKCANVAS_ERROR_OUT_OF_MEMORY if allocation failed. */
static inline nkcanvas_result nkcanvas_builder_submit(const nkcanvas_builder *builder,
                                                      nkcanvas_display_list list) {
    if (!builder)
        return NKCANVAS_ERROR_INVALID_ARGUMENT;
    if (builder->out_of_memory)
        return NKCANVAS_ERROR_OUT_OF_MEMORY;
    return nkcanvas_display_list_submit(list, builder->data, builder->size);
}

/** Pushes the current transform, paint, alpha, composite mode, and clip state. */
static inline int nkcanvas_builder_push_state(nkcanvas_builder *builder) {
    const nkcanvas_command_header cmd =
        nkcanvas_builder__header(NKCANVAS_COMMAND_PUSH_STATE, NKCANVAS_COMMAND_VERSION,
                                 (uint32_t)sizeof(nkcanvas_command_header));
    return nkcanvas_builder__append(builder, &cmd, sizeof(cmd));
}

/** Restores the most recently pushed drawing state. */
static inline int nkcanvas_builder_pop_state(nkcanvas_builder *builder) {
    const nkcanvas_command_header cmd =
        nkcanvas_builder__header(NKCANVAS_COMMAND_POP_STATE, NKCANVAS_COMMAND_VERSION,
                                 (uint32_t)sizeof(nkcanvas_command_header));
    return nkcanvas_builder__append(builder, &cmd, sizeof(cmd));
}

/** Replaces the current 2D affine transform [a, b, c, d, tx, ty]. */
static inline int nkcanvas_builder_set_transform(nkcanvas_builder *builder, float a, float b, float c,
                                                 float d, float tx, float ty) {
    nkcanvas_transform_command cmd;
    cmd.header = nkcanvas_builder__header(NKCANVAS_COMMAND_SET_TRANSFORM, NKCANVAS_COMMAND_VERSION,
                                          (uint32_t)sizeof(cmd));
    cmd.matrix[0] = a;
    cmd.matrix[1] = b;
    cmd.matrix[2] = c;
    cmd.matrix[3] = d;
    cmd.matrix[4] = tx;
    cmd.matrix[5] = ty;
    return nkcanvas_builder__append(builder, &cmd, sizeof(cmd));
}

/** Selects the paint resource for subsequent fill and stroke commands. */
static inline int nkcanvas_builder_set_paint(nkcanvas_builder *builder, nkcanvas_resource paint) {
    nkcanvas_resource_command cmd;
    cmd.header = nkcanvas_builder__header(NKCANVAS_COMMAND_SET_PAINT, NKCANVAS_COMMAND_VERSION,
                                          (uint32_t)sizeof(cmd));
    cmd.resource = paint;
    return nkcanvas_builder__append(builder, &cmd, sizeof(cmd));
}

/** Sets the global alpha multiplier in the range 0..1. */
static inline int nkcanvas_builder_set_global_alpha(nkcanvas_builder *builder, float alpha) {
    nkcanvas_scalar_command cmd;
    cmd.header = nkcanvas_builder__header(NKCANVAS_COMMAND_SET_GLOBAL_ALPHA, NKCANVAS_COMMAND_VERSION,
                                          (uint32_t)sizeof(cmd));
    cmd.value = alpha;
    return nkcanvas_builder__append(builder, &cmd, sizeof(cmd));
}

/** Sets the alpha compositing mode for subsequent drawing. */
static inline int nkcanvas_builder_set_composite_mode(nkcanvas_builder *builder,
                                                      nkcanvas_composite_mode mode) {
    nkcanvas_composite_command cmd;
    cmd.header = nkcanvas_builder__header(NKCANVAS_COMMAND_SET_COMPOSITE_MODE,
                                          NKCANVAS_COMMAND_VERSION, (uint32_t)sizeof(cmd));
    cmd.mode = mode;
    return nkcanvas_builder__append(builder, &cmd, sizeof(cmd));
}

/** Intersects the current clip with a logical-space rectangle. */
static inline int nkcanvas_builder_clip_rect(nkcanvas_builder *builder, float x, float y, float width,
                                             float height) {
    nkcanvas_rect_command cmd;
    cmd.header = nkcanvas_builder__header(NKCANVAS_COMMAND_CLIP_RECT, NKCANVAS_COMMAND_VERSION,
                                          (uint32_t)sizeof(cmd));
    cmd.x = x;
    cmd.y = y;
    cmd.width = width;
    cmd.height = height;
    return nkcanvas_builder__append(builder, &cmd, sizeof(cmd));
}

/** Fills a path resource with the current paint. */
static inline int nkcanvas_builder_draw_path(nkcanvas_builder *builder, nkcanvas_resource path) {
    nkcanvas_resource_command cmd;
    cmd.header = nkcanvas_builder__header(NKCANVAS_COMMAND_DRAW_PATH, NKCANVAS_COMMAND_VERSION,
                                          (uint32_t)sizeof(cmd));
    cmd.resource = path;
    return nkcanvas_builder__append(builder, &cmd, sizeof(cmd));
}

/** Strokes a path resource with the current paint and stroke parameters. */
static inline int nkcanvas_builder_stroke_path(nkcanvas_builder *builder, nkcanvas_resource path,
                                               float width, nkcanvas_path_line_cap line_cap,
                                               nkcanvas_path_line_join line_join, float miter_limit) {
    nkcanvas_stroke_path_command cmd;
    cmd.header = nkcanvas_builder__header(NKCANVAS_COMMAND_STROKE_PATH, NKCANVAS_COMMAND_VERSION,
                                          (uint32_t)sizeof(cmd));
    cmd.path = path;
    cmd.width = width;
    cmd.line_cap = line_cap;
    cmd.line_join = line_join;
    cmd.miter_limit = miter_limit;
    return nkcanvas_builder__append(builder, &cmd, sizeof(cmd));
}

/** Draws an image resource into a logical-space rectangle. */
static inline int nkcanvas_builder_draw_image(nkcanvas_builder *builder, nkcanvas_resource image,
                                              float x, float y, float width, float height) {
    nkcanvas_draw_rect_command cmd;
    cmd.header = nkcanvas_builder__header(NKCANVAS_COMMAND_DRAW_IMAGE, NKCANVAS_COMMAND_VERSION,
                                          (uint32_t)sizeof(cmd));
    cmd.resource = image;
    cmd.x = x;
    cmd.y = y;
    cmd.width = width;
    cmd.height = height;
    return nkcanvas_builder__append(builder, &cmd, sizeof(cmd));
}

/** Draws a text-layout resource at a logical-space origin. */
static inline int nkcanvas_builder_draw_text_layout(nkcanvas_builder *builder,
                                                    nkcanvas_resource text_layout, float x, float y) {
    nkcanvas_draw_rect_command cmd;
    cmd.header = nkcanvas_builder__header(NKCANVAS_COMMAND_DRAW_TEXT_LAYOUT, NKCANVAS_COMMAND_VERSION,
                                          (uint32_t)sizeof(cmd));
    cmd.resource = text_layout;
    cmd.x = x;
    cmd.y = y;
    cmd.width = 0.0f;
    cmd.height = 0.0f;
    return nkcanvas_builder__append(builder, &cmd, sizeof(cmd));
}

/** Composites a render-target or graphics-surface resource into a logical-space rectangle. */
static inline int nkcanvas_builder_draw_render_target(nkcanvas_builder *builder,
                                                      nkcanvas_resource target, float x, float y,
                                                      float width, float height) {
    nkcanvas_draw_rect_command cmd;
    cmd.header = nkcanvas_builder__header(NKCANVAS_COMMAND_DRAW_RENDER_TARGET,
                                          NKCANVAS_COMMAND_VERSION, (uint32_t)sizeof(cmd));
    cmd.resource = target;
    cmd.x = x;
    cmd.y = y;
    cmd.width = width;
    cmd.height = height;
    return nkcanvas_builder__append(builder, &cmd, sizeof(cmd));
}

/** Paints a rounded-rectangle box shadow. */
static inline int nkcanvas_builder_draw_box_shadow(nkcanvas_builder *builder, float x, float y,
                                                   float width, float height, float offset_x,
                                                   float offset_y, float blur_sigma, float spread,
                                                   const float radii[4], nkcanvas_color color) {
    nkcanvas_draw_box_shadow_command cmd;
    cmd.header = nkcanvas_builder__header(NKCANVAS_COMMAND_DRAW_BOX_SHADOW, NKCANVAS_COMMAND_VERSION,
                                          (uint32_t)sizeof(cmd));
    cmd.x = x;
    cmd.y = y;
    cmd.width = width;
    cmd.height = height;
    cmd.offset_x = offset_x;
    cmd.offset_y = offset_y;
    cmd.blur_sigma = blur_sigma;
    cmd.spread = spread;
    for (int i = 0; i < 4; ++i)
        cmd.radii[i] = radii ? radii[i] : 0.0f;
    cmd.color[0] = color.red;
    cmd.color[1] = color.green;
    cmd.color[2] = color.blue;
    cmd.color[3] = color.alpha;
    return nkcanvas_builder__append(builder, &cmd, sizeof(cmd));
}

/** Paints an inset rectangular border aligned at the final device transform. */
static inline int nkcanvas_builder_draw_rect_border(nkcanvas_builder *builder, float x, float y,
                                                    float width, float height, float border_width,
                                                    nkcanvas_color color) {
    nkcanvas_draw_rect_border_command cmd;
    cmd.header = nkcanvas_builder__header(NKCANVAS_COMMAND_DRAW_RECT_BORDER, NKCANVAS_COMMAND_VERSION,
                                          (uint32_t)sizeof(cmd));
    cmd.x = x;
    cmd.y = y;
    cmd.width = width;
    cmd.height = height;
    cmd.border_width = border_width;
    cmd.color[0] = color.red;
    cmd.color[1] = color.green;
    cmd.color[2] = color.blue;
    cmd.color[3] = color.alpha;
    return nkcanvas_builder__append(builder, &cmd, sizeof(cmd));
}

/** Begins a version-2 composited layer with optional foreground/backdrop effects and mask. */
static inline int nkcanvas_builder_begin_layer(nkcanvas_builder *builder, float opacity,
                                               nkcanvas_composite_mode mode,
                                               nkcanvas_layer_flags flags, float x, float y,
                                               float width, float height,
                                               const nkcanvas_effect_op_command *foreground_ops,
                                               uint32_t foreground_count,
                                               const nkcanvas_effect_op_command *backdrop_ops,
                                               uint32_t backdrop_count,
                                               const nkcanvas_mask_descriptor *mask) {
    nkcanvas_layer_command cmd;
    memset(&cmd, 0, sizeof(cmd));
    const uint32_t total_size =
        (uint32_t)(sizeof(cmd) +
                   (size_t)(foreground_count + backdrop_count) * sizeof(nkcanvas_effect_op_command));
    cmd.header = nkcanvas_builder__header(NKCANVAS_COMMAND_BEGIN_LAYER,
                                          NKCANVAS_LAYER_COMMAND_VERSION, total_size);
    cmd.opacity = opacity;
    cmd.composite_mode = mode;
    cmd.flags = flags;
    cmd.x = x;
    cmd.y = y;
    cmd.width = width;
    cmd.height = height;
    if (mask)
        cmd.mask = *mask;
    cmd.foreground_count = foreground_count;
    cmd.backdrop_count = backdrop_count;
    if (!nkcanvas_builder__append(builder, &cmd, sizeof(cmd)))
        return 0;
    if (foreground_count && foreground_ops &&
        !nkcanvas_builder__append(builder, foreground_ops,
                                  (size_t)foreground_count * sizeof(nkcanvas_effect_op_command)))
        return 0;
    if (backdrop_count && backdrop_ops &&
        !nkcanvas_builder__append(builder, backdrop_ops,
                                  (size_t)backdrop_count * sizeof(nkcanvas_effect_op_command)))
        return 0;
    return 1;
}

/** Ends the innermost open composited layer. */
static inline int nkcanvas_builder_end_layer(nkcanvas_builder *builder) {
    const nkcanvas_command_header cmd =
        nkcanvas_builder__header(NKCANVAS_COMMAND_END_LAYER, NKCANVAS_COMMAND_VERSION,
                                 (uint32_t)sizeof(nkcanvas_command_header));
    return nkcanvas_builder__append(builder, &cmd, sizeof(cmd));
}

#ifdef __cplusplus
}
#endif

#endif
