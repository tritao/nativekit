#ifndef NATIVEKIT_CANVAS_H
#define NATIVEKIT_CANVAS_H

/* ------------------------------------------------------------------------- */
/* Dependencies                                                              */
/* ------------------------------------------------------------------------- */

#include "nativekit_graphics.h"

/* ------------------------------------------------------------------------- */
/* Export visibility                                                         */
/* ------------------------------------------------------------------------- */

#if defined(_WIN32)
#if defined(NK_STATIC)
#define NKCANVAS_API
#elif defined(NKCANVAS_BUILDING_LIBRARY)
#define NKCANVAS_API __declspec(dllexport)
#else
#define NKCANVAS_API __declspec(dllimport)
#endif
#else
#define NKCANVAS_API __attribute__((visibility("default")))
#endif

#if defined(__clang__)
#define NKCANVAS_OUT __attribute__((annotate("hxi:out")))
#define NKCANVAS_INOUT __attribute__((annotate("hxi:inout")))
#define NKCANVAS_OUT_BUFFER(size_parameter) __attribute__((annotate("hxi:out_buffer")))
#define NKCANVAS_IN_ARRAY(count_parameter) __attribute__((annotate("hxi:in_array")))
#define NKCANVAS_UTF8 __attribute__((annotate("hxi:utf8")))
#define NKCANVAS_NULLABLE_UTF8 __attribute__((annotate("hxi:nullable_utf8")))
#else
#define NKCANVAS_OUT
#define NKCANVAS_INOUT
#define NKCANVAS_OUT_BUFFER(size_parameter)
#define NKCANVAS_IN_ARRAY(count_parameter)
#define NKCANVAS_UTF8
#define NKCANVAS_NULLABLE_UTF8
#endif

/* ------------------------------------------------------------------------- */
/* C linkage                                                                 */
/* ------------------------------------------------------------------------- */

#ifdef __cplusplus
extern "C" {
#endif

/**
 * NativeKit's retained 2D vector, text, and compositing canvas API.
 *
 * Build a display list from validated command records, create resources such
 * as paths, paints, images, and text layouts, then render the list into a
 * NativeKit graphics surface. Resources may be released by the caller after
 * submission; a display list retains the resources it references until it is
 * reset or destroyed. All input arrays and strings are copied on success.
 *
 * The public ABI uses fixed-width values and opaque handles. Functions return
 * NKCANVAS_OK on success and otherwise return a specific nkcanvas_result value.
 */

/* ------------------------------------------------------------------------- */
/* Version, result codes, and handles                                        */
/* ------------------------------------------------------------------------- */

/** Version of the stable NativeKit Canvas C ABI. */
enum {
    /** Current Canvas ABI version. */
    NKCANVAS_API_VERSION = 9
};

/** Result returned by a NativeKit Canvas operation. */
typedef int32_t nkcanvas_result;
enum NK_ENUM(nkcanvas_result) {
    /** The operation completed successfully. */
    NKCANVAS_OK = 0,
    /** An argument was null, out of range, or otherwise invalid: the caller's mistake. A buffer
     * that is merely too small is NKCANVAS_ERROR_BUFFER_TOO_SMALL instead. */
    NKCANVAS_ERROR_INVALID_ARGUMENT = -1,
    /** A handle is invalid, stale, or has already been destroyed. */
    NKCANVAS_ERROR_INVALID_HANDLE = -2,
    /** A display-list command stream failed structural or semantic validation. */
    NKCANVAS_ERROR_INVALID_TRANSACTION = -3,
    /** The operation could not allocate the required memory. */
    NKCANVAS_ERROR_OUT_OF_MEMORY = -4,
    /** The graphics backend could not initialize or execute the render. */
    NKCANVAS_ERROR_RENDERING = -5,
    /** A frame exceeded its stream budget or could not allocate another page. Retryable. */
    NKCANVAS_ERROR_RESOURCE_LIMIT = -6,
    /** A caller's output buffer is too small; the call reports the size it needs. */
    NKCANVAS_ERROR_BUFFER_TOO_SMALL = -7
};

/** Opaque handle for a retained display list. */
NK_DECLARE_HANDLE(nkcanvas_display_list);

/** Opaque handle for a path, paint, image, font collection, or text layout. */
NK_DECLARE_HANDLE(nkcanvas_resource);

/** Opaque handle for a renderer and its backend resources. */
NK_DECLARE_HANDLE(nkcanvas_renderer);

/* ------------------------------------------------------------------------- */
/* Frame and command types                                                   */
/* ------------------------------------------------------------------------- */

/** Describes the logical layout space and physical framebuffer target for one render. */
typedef struct nkcanvas_frame_info {
    /** Set to sizeof(nkcanvas_frame_info) or a larger compatible structure size. */
    uint32_t struct_size NK_STRUCT_SIZE;
    /** Width of the logical coordinate space in logical pixels. */
    float logical_width;
    /** Height of the logical coordinate space in logical pixels. */
    float logical_height;
    /** Width of the target framebuffer in physical pixels. */
    int32_t framebuffer_width;
    /** Height of the target framebuffer in physical pixels. */
    int32_t framebuffer_height;
    /** Physical pixels per logical pixel; must be positive. */
    float pixel_scale;
} nkcanvas_frame_info;

/** Hit/miss/occupancy counters shared by bounded renderer caches and pools. */
typedef struct nkcanvas_cache_stats {
    /** Lookups served from retained entries. */
    uint64_t hits;
    /** Lookups that required preparation or allocation. */
    uint64_t misses;
    /** Entries currently retained in the cache or pool. */
    uint64_t entries;
    /** Estimated bytes currently retained by cached or pooled entries. */
    uint64_t bytes;
} nkcanvas_cache_stats;

/** Vector path tessellation and geometry-cache counters. */
typedef struct nkcanvas_path_stats {
    /** Retained path geometry cache occupancy and hit/miss counters. */
    nkcanvas_cache_stats cache;
    /** Fill/stroke tessellations performed after cache misses. */
    uint64_t preparations;
    /** Vertices produced by path tessellation. */
    uint64_t vertices_generated;
    /** Vector capacity bytes allocated for newly prepared path geometry. */
    uint64_t geometry_bytes_allocated;
    /** Cumulative nanoseconds spent tessellating paths. */
    uint64_t tessellation_ns;
} nkcanvas_path_stats;

/** Text layout and glyph-atlas counters. */
typedef struct nkcanvas_text_stats {
    /** Live glyph atlas pages. */
    uint64_t atlas_pages;
    /** Live glyph atlas bytes mirrored by the renderer. */
    uint64_t atlas_bytes;
    /** Atlas page uploads issued by the renderer. */
    uint64_t glyph_uploads;
    /** Monotonic text raster-scale generation observed by the renderer. */
    uint64_t atlas_scale_generation;
    /** Retained text-layout cache hits. */
    uint64_t layout_cache_hits;
    /** Retained text-layout cache misses. */
    uint64_t layout_cache_misses;
    /** Glyphs rasterized into the retained text atlas. */
    uint64_t glyphs_rasterized;
    /** Atlas page generations created or rebuilt on the GPU. */
    uint64_t atlas_rebuilds;
    /** Atlas dirty-subregion uploads issued instead of full page uploads. */
    uint64_t atlas_partial_updates;
    /** Bytes dirtied by glyph rasterization and submitted for atlas upload. */
    uint64_t atlas_dirty_upload_bytes;
} nkcanvas_text_stats;

/** Display-list, render-plan, compositor pass, and target/effect cache counters. */
typedef struct nkcanvas_compositor_stats {
    /** Render-plan commands submitted through this renderer. */
    uint64_t render_plan_commands;
    /** Display-list render calls submitted through this renderer. */
    uint64_t display_list_count;
    /** Cumulative display-list bytes processed by this renderer. */
    uint64_t display_list_bytes;
    /** Effect passes compiled by the compositor. */
    uint64_t effect_passes;
    /** Mask passes compiled by the compositor. */
    uint64_t mask_passes;
    /** Backdrop effect passes compiled by the compositor. */
    uint64_t backdrop_passes;
    /** Isolated layers compiled by the compositor. */
    uint64_t isolated_layers;
    /** Bounded layers compiled by the compositor. */
    uint64_t bounded_layers;
    /** Transient render-target pool occupancy and hit/miss counters. */
    nkcanvas_cache_stats transient_target_pool;
    /** Persistent effect-result cache occupancy and hit/miss counters. */
    nkcanvas_cache_stats effect_cache;
    /** Persistent rasterized-plane cache occupancy and hit/miss counters. */
    nkcanvas_cache_stats raster_cache;
} nkcanvas_compositor_stats;

/** Serialized render-thread submission and latency counters. */
typedef struct nkcanvas_scheduler_stats {
    /** Sealed render plans accepted by the render scheduler. */
    uint64_t submissions;
    /** Sealed render plans removed from the queue and executed on the render thread. */
    uint64_t executions;
    /** Render plans whose frame tickets were cancelled before presentation. */
    uint64_t cancellations;
    /** Render plans that failed execution or could not be dispatched. */
    uint64_t failures;
    /** Cumulative nanoseconds spent preparing sealed render plans. */
    uint64_t build_ns;
    /** Cumulative nanoseconds sealed plans waited in the scheduler queue. */
    uint64_t queue_latency_ns;
    /** Cumulative nanoseconds spent executing sealed plans on the render thread. */
    uint64_t execution_ns;
    /** Cumulative nanoseconds from frame acquisition until platform frame close. */
    uint64_t acquire_to_present_ns;
} nkcanvas_scheduler_stats;

/** GPU frame, draw-call, live resource, and memory counters. */
typedef struct nkcanvas_gpu_stats {
    /** Completed GPU window and offscreen frames. */
    uint64_t frames;
    /** GPU passes submitted by this renderer. */
    uint64_t passes;
    /** GPU draw calls submitted by this renderer. */
    uint64_t draw_calls;
    /** Live GPU buffer count. */
    uint64_t buffers_live;
    /** Live GPU image count, excluding render-target images. */
    uint64_t images_live;
    /** Live GPU sampler count. */
    uint64_t samplers_live;
    /** Live GPU shader count. */
    uint64_t shaders_live;
    /** Live GPU pipeline count. */
    uint64_t pipelines_live;
    /** Live offscreen render-target count. */
    uint64_t render_targets_live;
    /** Estimated live GPU buffer bytes. */
    uint64_t buffer_bytes;
    /** Estimated live GPU image bytes, excluding render targets. */
    uint64_t image_bytes;
    /** Estimated render-target color and depth storage bytes. */
    uint64_t render_target_bytes;
    /** Bytes uploaded into GPU resources. */
    uint64_t upload_bytes;
    /** Successfully created GPU resources. */
    uint64_t resource_creations;
    /** GPU resource destruction requests completed. */
    uint64_t resource_destructions;
    /** Surface/device identity changes observed by the GPU adapter. */
    uint64_t surface_recreations;
    /** Fatal device-loss transitions. */
    uint64_t device_losses;
    /** Failed GPU resource allocations. */
    uint64_t failed_allocations;
    /** Targets kept for surface producers; each is released when its surface resource is destroyed.
     */
    uint64_t surface_targets_live;
    /**
     * Live GPU resources held by the renderer's bounded caches (cached and pooled targets, shared
     * depth images, glyph atlas pages, and uploaded images with samplers). Live resources beyond
     * these indicate a leak.
     */
    uint64_t cache_resources;
} nkcanvas_gpu_stats;

/** Grouped counters and live gauges for one canvas renderer. */
typedef struct nkcanvas_renderer_stats {
    /** Set to sizeof(nkcanvas_renderer_stats) when returned by the API. */
    uint32_t struct_size NK_STRUCT_SIZE;
    /** Vector path tessellation and geometry-cache counters. */
    nkcanvas_path_stats paths;
    /** Text layout and glyph-atlas counters. */
    nkcanvas_text_stats text;
    /** Display-list, compositor pass, and target/effect cache counters. */
    nkcanvas_compositor_stats compositor;
    /** Render-thread submission and latency counters. */
    nkcanvas_scheduler_stats scheduler;
    /** GPU frame, draw-call, live resource, and memory counters. */
    nkcanvas_gpu_stats gpu;
} nkcanvas_renderer_stats;

/** 16-bit opcode identifying one display-list command record. */
typedef uint16_t nkcanvas_command_opcode;

/** Display-list command opcode constants. */
enum NK_ENUM(nkcanvas_command_opcode) {
    /** Replace the current transform with a six-value affine matrix. */
    NKCANVAS_COMMAND_SET_TRANSFORM = 1,
    /** Select the paint resource used by subsequent drawing commands. */
    NKCANVAS_COMMAND_SET_PAINT = 2,
    /** Set the alpha multiplier applied to subsequent drawing commands. */
    NKCANVAS_COMMAND_SET_GLOBAL_ALPHA = 3,
    /** Select the compositing mode used by subsequent drawing commands. */
    NKCANVAS_COMMAND_SET_COMPOSITE_MODE = 4,
    /** Save the current transform, paint, alpha, composite, and clip state. */
    NKCANVAS_COMMAND_PUSH_STATE = 5,
    /** Restore the most recently saved drawing state. */
    NKCANVAS_COMMAND_POP_STATE = 6,
    /** Intersect the current clip with a logical-space rectangle. */
    NKCANVAS_COMMAND_CLIP_RECT = 7,
    /** Fill a previously created path resource. */
    NKCANVAS_COMMAND_DRAW_PATH = 8,
    /** Draw an image resource into a logical-space rectangle. */
    NKCANVAS_COMMAND_DRAW_IMAGE = 9,
    /** Draw a text layout at a logical-space position. */
    NKCANVAS_COMMAND_DRAW_TEXT_LAYOUT = 10,
    /** Start a composited layer with an opacity and composite mode. */
    NKCANVAS_COMMAND_BEGIN_LAYER = 11,
    /** End the most recently started layer. */
    NKCANVAS_COMMAND_END_LAYER = 12,
    /** Composite a render-target resource into a logical-space rectangle. */
    NKCANVAS_COMMAND_DRAW_RENDER_TARGET = 13,
    /** Stroke a path using the current paint and the command's stroke style. */
    NKCANVAS_COMMAND_STROKE_PATH = 14,
    /** Paint a geometry-based rounded-rectangle shadow. */
    NKCANVAS_COMMAND_DRAW_BOX_SHADOW = 15,
    /** Paint an inset rectangular border, aligned at the final device transform. */
    NKCANVAS_COMMAND_DRAW_RECT_BORDER = 16
};

/** Version value required in every command header. */
enum { NKCANVAS_COMMAND_VERSION = 1 };
/** Version emitted for the variable-length NKCANVAS_COMMAND_BEGIN_LAYER record. */
enum { NKCANVAS_LAYER_COMMAND_VERSION = 2 };

/** Alpha compositing mode supported by the canvas renderer. */
typedef uint32_t nkcanvas_composite_mode;
enum NK_ENUM(nkcanvas_composite_mode) {
    /** Draw new content over the existing destination. */
    NKCANVAS_COMPOSITE_SOURCE_OVER = 1
};

/** Flags describing why a layer needs an isolated render target. */
typedef uint32_t nkcanvas_layer_flags;
enum NK_FLAGS(nkcanvas_layer_flags) {
    /** Allocate a separate target even when opacity is 1. */
    NKCANVAS_LAYER_ISOLATED = 1u << 0,
    /** The four bounds fields identify the logical target region. */
    NKCANVAS_LAYER_HAS_BOUNDS = 1u << 1
};

/** Effect descriptors currently supported by a layer command. */
typedef uint32_t nkcanvas_effect_kind;
enum NK_ENUM(nkcanvas_effect_kind) {
    /** The layer has no sampled effect. */
    NKCANVAS_EFFECT_NONE = 0,
    /** Apply the supplied row-major 4x5 color matrix. */
    NKCANVAS_EFFECT_COLOR_MATRIX = 1,
    /** Apply a separable Gaussian blur; the compact operation stores sigma in slot 0. */
    NKCANVAS_EFFECT_BLUR = 2,
    /** Apply a subtree alpha drop shadow; the compact operation stores sigma, offset, and RGBA. */
    NKCANVAS_EFFECT_DROP_SHADOW = 3,
    /** Apply a renderer-registered custom effect. */
    NKCANVAS_EFFECT_CUSTOM = 4
};

/** Maximum number of float components carried by one custom effect. */
enum { NKCANVAS_CUSTOM_EFFECT_PARAMETER_COMPONENTS = 20 };
/** Maximum number of ordered operations in either layer effect program. */
enum { NKCANVAS_EFFECT_PROGRAM_MAX_OPS = 8 };

/** Backend-neutral descriptor for a renderer-owned custom effect. */
typedef struct nkcanvas_custom_effect_descriptor {
    /** Positive ID of the native effect registration. */
    uint32_t registration_id;
    /** Number of meaningful entries in parameters. */
    uint32_t parameter_count;
    /** Reserved; must be 1 until multipass custom effects are introduced. */
    uint32_t pass_count;
    /** Reserved; must be 1 (source input) until explicit custom graphs are introduced. */
    uint32_t sampling_inputs;
    /** Logical ink expansion: left, top, right, bottom. */
    float ink_overflow[4];
    /** Typed parameters flattened according to the native registration schema. */
    float parameters[NKCANVAS_CUSTOM_EFFECT_PARAMETER_COMPONENTS];
} nkcanvas_custom_effect_descriptor;

/** One compact wire operation in a foreground or backdrop effect program. */
typedef struct nkcanvas_effect_op_command {
    /** Operation kind; custom operations use the descriptor below. */
    nkcanvas_effect_kind kind;
    /** Matrix values, or compact scalar/color parameters decoded by the native compositor. */
    float color_matrix[20];
    /** Renderer-owned custom operation data; ignored for non-custom kinds. */
    nkcanvas_custom_effect_descriptor custom;
} nkcanvas_effect_op_command;

/** Native shader implementation registered for a custom effect ID. */
typedef struct nkcanvas_custom_effect_registration {
    /** Set to sizeof(nkcanvas_custom_effect_registration). */
    uint32_t struct_size NK_STRUCT_SIZE;
    /** Positive application-defined ID carried by nkcanvas_custom_effect_descriptor. */
    uint32_t registration_id;
    /** Diagnostic name; copied by the renderer registration. */
    const char *name NKCANVAS_UTF8;
    /** GLSL 4.10 fragment source, or NULL when the backend does not use it. */
    const char *glsl410_fragment NKCANVAS_NULLABLE_UTF8;
    /** GLSL ES 3.00 fragment source, or NULL when the backend does not use it. */
    const char *glsl300es_fragment NKCANVAS_NULLABLE_UTF8;
    /** HLSL shader-model-5 fragment source, or NULL when the backend does not use it. */
    const char *hlsl5_fragment NKCANVAS_NULLABLE_UTF8;
    /** Metal fragment source, or NULL when the backend does not use it. */
    const char *metal_macos_fragment NKCANVAS_NULLABLE_UTF8;
    /** Number of meaningful float components in the custom descriptor. */
    uint32_t parameter_components;
    /** Reserved; must be 1; the current runtime supports one registered pass. */
    uint32_t pass_count;
    /** Reserved; must be 1 (source input). */
    uint32_t sampling_inputs;
    /** Logical ink expansion: left, top, right, bottom. */
    float ink_overflow[4];
} nkcanvas_custom_effect_registration;

/** Source-alpha masks are separate composition inputs, not sequential effects. */
typedef uint32_t nkcanvas_mask_kind;
enum NK_ENUM(nkcanvas_mask_kind) {
    NKCANVAS_MASK_NONE = 0,
    NKCANVAS_MASK_RECTANGLE = 1,
    NKCANVAS_MASK_ROUNDED_RECT = 2,
    NKCANVAS_MASK_CIRCLE = 3,
    NKCANVAS_MASK_LINEAR_GRADIENT = 4,
    NKCANVAS_MASK_IMAGE = 5
};

/** Fixed header present at the start of every display-list command record. */
typedef struct nkcanvas_command_header {
    /** One of the NKCANVAS_COMMAND_* opcode values. */
    nkcanvas_command_opcode opcode;
    /** Must match the opcode: NKCANVAS_COMMAND_VERSION, or NKCANVAS_LAYER_COMMAND_VERSION for
     * BeginLayer.
     */
    uint16_t version;
    /** Total record size in bytes, including this header; must be 4-byte aligned. */
    uint32_t size;
} nkcanvas_command_header;

/** Summary of the command stream currently stored in a display list. */
typedef struct nkcanvas_transaction_info {
    /** Set to sizeof(nkcanvas_transaction_info) when returned by the API. */
    uint32_t struct_size NK_STRUCT_SIZE;
    /** Canvas ABI version that produced this summary. */
    uint32_t api_version;
    /** Number of command-stream bytes currently stored. */
    uint32_t command_bytes;
    /** Number of validated command records currently stored. */
    uint32_t command_count;
} nkcanvas_transaction_info;

/** Payload for NKCANVAS_COMMAND_SET_TRANSFORM. */
typedef struct nkcanvas_transform_command {
    /** Command record header. */
    nkcanvas_command_header header;
    /** Affine matrix [a, b, c, d, tx, ty]; x'=a*x+c*y+tx and y'=b*x+d*y+ty. */
    float matrix[6];
} nkcanvas_transform_command;

/** Payload for NKCANVAS_COMMAND_SET_PAINT and resource-only draw commands. */
typedef struct nkcanvas_resource_command {
    /** Command record header. */
    nkcanvas_command_header header;
    /** Paint or path resource selected or drawn by this command. */
    nkcanvas_resource resource;
} nkcanvas_resource_command;

/** End-cap style used when stroking an open path. */
typedef uint32_t nkcanvas_path_line_cap;
enum NK_ENUM(nkcanvas_path_line_cap) {
    /** Stop the stroke at the endpoint. */
    NKCANVAS_PATH_LINE_CAP_BUTT = 0,
    /** Add a semicircular cap at the endpoint. */
    NKCANVAS_PATH_LINE_CAP_ROUND = 1,
    /** Extend the stroke by half its width at the endpoint. */
    NKCANVAS_PATH_LINE_CAP_SQUARE = 2
};

/** Join style used where two stroked segments meet. */
typedef uint32_t nkcanvas_path_line_join;
enum NK_ENUM(nkcanvas_path_line_join) {
    /** Join segments with a circular arc. */
    NKCANVAS_PATH_LINE_JOIN_ROUND = 1,
    /** Join segments with a clipped corner. */
    NKCANVAS_PATH_LINE_JOIN_BEVEL = 3,
    /** Extend the outer edges to their intersection, subject to the miter limit. */
    NKCANVAS_PATH_LINE_JOIN_MITER = 4
};

/** Payload for NKCANVAS_COMMAND_STROKE_PATH. */
typedef struct nkcanvas_stroke_path_command {
    /** Command record header. */
    nkcanvas_command_header header;
    /** Path resource to stroke. */
    nkcanvas_resource path;
    /** Stroke width in logical pixels; must be positive and finite. */
    float width;
    /** End-cap style for open contours. */
    nkcanvas_path_line_cap line_cap;
    /** Join style for connected segments. */
    nkcanvas_path_line_join line_join;
    /** Positive miter limit used by NKCANVAS_PATH_LINE_JOIN_MITER. */
    float miter_limit;
} nkcanvas_stroke_path_command;

/** Payload for NKCANVAS_COMMAND_DRAW_BOX_SHADOW. */
typedef struct nkcanvas_draw_box_shadow_command {
    nkcanvas_command_header header;
    float x;
    float y;
    float width;
    float height;
    float offset_x;
    float offset_y;
    /** Gaussian sigma; high-level ShadowBlur values are converted before encoding. */
    float blur_sigma;
    float spread;
    float radii[4];
    float color[4];
} nkcanvas_draw_box_shadow_command;

/** Payload for NKCANVAS_COMMAND_DRAW_RECT_BORDER. Color is straight RGBA. */
typedef struct nkcanvas_draw_rect_border_command {
    nkcanvas_command_header header;
    float x;
    float y;
    float width;
    float height;
    /** Logical width; zero requests a one-device-pixel hairline. */
    float border_width;
    float color[4];
} nkcanvas_draw_rect_border_command;

/** Payload for NKCANVAS_COMMAND_SET_GLOBAL_ALPHA. */
typedef struct nkcanvas_scalar_command {
    /** Command record header. */
    nkcanvas_command_header header;
    /** Alpha multiplier in the inclusive range 0..1. */
    float value;
} nkcanvas_scalar_command;

/** Payload for NKCANVAS_COMMAND_SET_COMPOSITE_MODE. */
typedef struct nkcanvas_composite_command {
    /** Command record header. */
    nkcanvas_command_header header;
    /** Compositing mode for subsequent drawing. */
    nkcanvas_composite_mode mode;
} nkcanvas_composite_command;

/** Payload for NKCANVAS_COMMAND_CLIP_RECT. */
typedef struct nkcanvas_rect_command {
    /** Command record header. */
    nkcanvas_command_header header;
    /** Left edge in logical coordinates. */
    float x;
    /** Top edge in logical coordinates. */
    float y;
    /** Rectangle width; must be non-negative and finite. */
    float width;
    /** Rectangle height; must be non-negative and finite. */
    float height;
} nkcanvas_rect_command;

/** Payload for image, text-layout, and render-target draw commands. */
typedef struct nkcanvas_draw_rect_command {
    /** Command record header. */
    nkcanvas_command_header header;
    /** Resource drawn by the command. */
    nkcanvas_resource resource;
    /** Left edge in logical coordinates. */
    float x;
    /** Top edge in logical coordinates. */
    float y;
    /** Draw width; must be non-negative and finite. */
    float width;
    /** Draw height; must be non-negative and finite. */
    float height;
} nkcanvas_draw_rect_command;

/** Descriptor for the source-alpha mask of an isolated layer. */
typedef struct nkcanvas_mask_descriptor {
    /** Shape, gradient, or image mask kind. */
    nkcanvas_mask_kind kind;
    /** Image resource used only by NKCANVAS_MASK_IMAGE. */
    nkcanvas_resource image;
    /** Kind-specific values; coordinates are normalized for gradients. */
    float values[8];
} nkcanvas_mask_descriptor;

/** Fixed prefix for the variable-length version 2 NKCANVAS_COMMAND_BEGIN_LAYER record. */
typedef struct nkcanvas_layer_command {
    /** Command record header. */
    nkcanvas_command_header header;
    /** Layer opacity in the inclusive range 0..1. Values below 1 isolate the layer. */
    float opacity;
    /** Compositing mode used when the layer is applied. */
    nkcanvas_composite_mode composite_mode;
    /** Left edge of the optional bounded target in logical coordinates. */
    float x;
    /** Top edge of the optional bounded target in logical coordinates. */
    float y;
    /** Width of the optional bounded target; must be positive when present. */
    float width;
    /** Height of the optional bounded target; must be positive when present. */
    float height;
    /** Combination of nkcanvas_layer_flags. */
    nkcanvas_layer_flags flags;
    /** Source-alpha mask; use NKCANVAS_MASK_NONE when no mask is present. */
    nkcanvas_mask_descriptor mask;
    /** Number of active foreground operations following this prefix. */
    uint32_t foreground_count;
    /** Number of active backdrop operations following the foreground operations. */
    uint32_t backdrop_count;
} nkcanvas_layer_command;

/* ------------------------------------------------------------------------- */
/* Text and layout types                                                      */
/* ------------------------------------------------------------------------- */

/** Font role used when adding a font file to a collection. */
typedef uint32_t nkcanvas_font_family;
enum NK_ENUM(nkcanvas_font_family) {
    /** General-purpose text font. */
    NKCANVAS_FONT_FAMILY_DEFAULT = 0,
    /** Font intended to provide emoji glyphs. */
    NKCANVAS_FONT_FAMILY_EMOJI = 1,
    /** Fixed-width text, independent of general-purpose UI fonts. */
    NKCANVAS_FONT_FAMILY_MONOSPACE = 4,
    /** Serif text, independent of general-purpose UI fonts. */
    NKCANVAS_FONT_FAMILY_SERIF = 5
};

/** Slant of the face a text style asks for; the family's nearest face is used. */
typedef uint32_t nkcanvas_font_style;
enum NK_ENUM(nkcanvas_font_style) {
    /** Upright text. */
    NKCANVAS_FONT_STYLE_NORMAL = 0,
    /** Italic text. */
    NKCANVAS_FONT_STYLE_ITALIC = 1
};

/** Word-breaking policy used by both explicit and automatic text layouts. */
typedef uint32_t nkcanvas_text_wrap;
enum NK_ENUM(nkcanvas_text_wrap) {
    /** Do not wrap the paragraph. */
    NKCANVAS_TEXT_WRAP_NONE = 0,
    /** Wrap at word boundaries. */
    NKCANVAS_TEXT_WRAP_WORD = 1,
    /** Wrap at word or character boundaries. */
    NKCANVAS_TEXT_WRAP_WORD_CHARACTER = 2
};

/** Horizontal alignment of paragraph lines. */
typedef uint32_t nkcanvas_text_alignment;
enum NK_ENUM(nkcanvas_text_alignment) {
    NKCANVAS_TEXT_ALIGN_START = 0,
    NKCANVAS_TEXT_ALIGN_CENTER = 1,
    NKCANVAS_TEXT_ALIGN_END = 2
};

/** Base direction requested for a paragraph. */
typedef uint32_t nkcanvas_text_direction;
enum NK_ENUM(nkcanvas_text_direction) {
    NKCANVAS_TEXT_DIRECTION_AUTO = 0,
    NKCANVAS_TEXT_DIRECTION_LTR = 1,
    NKCANVAS_TEXT_DIRECTION_RTL = 2
};

/** Text navigation convention used by text editors. */
typedef uint32_t nkcanvas_text_navigation_behavior;
enum NK_ENUM(nkcanvas_text_navigation_behavior) {
    /** Standard Control-arrow word and paragraph movement. */
    NKCANVAS_TEXT_NAVIGATION_BEHAVIOR_STANDARD = 0,
    /** macOS Option-arrow word and paragraph movement. */
    NKCANVAS_TEXT_NAVIGATION_BEHAVIOR_MACOS = 1
};

/** Font and inline spacing inputs shared by explicit and tree-owned layouts. */
typedef struct nkcanvas_text_style {
    /** Set to sizeof(nkcanvas_text_style) or a larger compatible structure size. */
    uint32_t struct_size NK_STRUCT_SIZE;
    /** Font role selected from the owning font collection. */
    nkcanvas_font_family family;
    /** Font size in logical pixels; must be positive and finite. */
    float font_size;
    /** Additional horizontal spacing between adjacent characters. */
    float letter_spacing;
    /** Weight from 100 to 900, matched to the family's faces in steps of 100; 400 is regular. */
    uint32_t font_weight;
    /** Slant matched to the family's faces. */
    nkcanvas_font_style font_style;
} nkcanvas_text_style;

/** Paragraph-level wrapping, alignment, and line-height inputs. */
typedef struct nkcanvas_paragraph_style {
    /** Set to sizeof(nkcanvas_paragraph_style) or a larger compatible structure size. */
    uint32_t struct_size NK_STRUCT_SIZE;
    /** Explicit line height, or zero for the natural line height. */
    float line_height;
    nkcanvas_text_wrap wrap;
    nkcanvas_text_alignment alignment;
    nkcanvas_text_direction direction;
    /** Tab-stop interval in space advances; zero preserves default shaping. */
    uint32_t tab_width;
    /** Horizontal indentation of the first visual line of each paragraph, in logical pixels. */
    float first_line_indent;
} nkcanvas_paragraph_style;

/** Bounding rectangle returned for a text layout. */
typedef struct nkcanvas_text_metrics {
    /** Set to sizeof(nkcanvas_text_metrics) when returned by the API. */
    uint32_t struct_size NK_STRUCT_SIZE;
    /** Left edge of the bounds in layout coordinates. */
    float x;
    /** Top edge of the bounds in layout coordinates. */
    float y;
    /** Width of the laid-out text. */
    float width;
    /** Height of the laid-out text. */
    float height;
} nkcanvas_text_metrics;

/** A text caret position measured in Unicode code points. */
typedef struct nkcanvas_text_position {
    /** Zero-based code-point offset in the original UTF-8 text. */
    int32_t offset;
    /** Caret affinity returned by hit testing; pass it back unchanged to caret queries. */
    uint32_t affinity;
} nkcanvas_text_position;

/** Visual geometry and direction for a text caret. */
typedef struct nkcanvas_text_caret {
    /** Set to sizeof(nkcanvas_text_caret) when returned by the API. */
    uint32_t struct_size NK_STRUCT_SIZE;
    /** X coordinate of the caret baseline origin. */
    float x;
    /** Y coordinate of the caret baseline origin. */
    float y;
    /** Signed distance from the baseline to the top of the caret. */
    float ascender;
    /** Distance from the baseline to the bottom of the caret. */
    float descender;
    /** Horizontal caret slope per unit of vertical distance. */
    float slope;
    /** Text-direction code at the caret; preserve it when selecting a visual direction. */
    nkcanvas_text_direction direction;
} nkcanvas_text_caret;

/** One visual rectangle covered by a text selection. */
typedef struct nkcanvas_text_rect {
    /** Set to sizeof(nkcanvas_text_rect) in the returned buffer. */
    uint32_t struct_size NK_STRUCT_SIZE;
    float x;
    float y;
    float width;
    float height;
} nkcanvas_text_rect;

/* ------------------------------------------------------------------------- */
/* Path, color, and image types                                              */
/* ------------------------------------------------------------------------- */

/** Geometry operation used by one element of a path. */
typedef uint32_t nkcanvas_path_verb;
enum NK_ENUM(nkcanvas_path_verb) {
    /** Move the current point; values[0..1] are x and y. */
    NKCANVAS_PATH_MOVE_TO = 1,
    /** Add a straight segment; values[0..1] are x and y. */
    NKCANVAS_PATH_LINE_TO = 2,
    /** Add a cubic Bézier segment; values contain two controls and an endpoint. */
    NKCANVAS_PATH_BEZIER_TO = 3,
    /** Add a quadratic Bézier segment; values contain one control and an endpoint. */
    NKCANVAS_PATH_QUADRATIC_TO = 4,
    /** Add a tangent arc; values contain the two tangent points and radius. */
    NKCANVAS_PATH_ARC_TO = 5,
    /** Close the current contour; values are ignored. */
    NKCANVAS_PATH_CLOSE = 6
};

/** One path operation supplied to nkcanvas_path_create(). */
typedef struct nkcanvas_path_element {
    /** Operation encoded by this element. */
    nkcanvas_path_verb verb;
    /** Up to six finite coordinates; the active count depends on `verb`. */
    float values[6];
} nkcanvas_path_element;

/** A normalized RGBA paint color. */
typedef struct nkcanvas_color {
    /** Red component, normally in the range 0..1. */
    float red;
    /** Green component, normally in the range 0..1. */
    float green;
    /** Blue component, normally in the range 0..1. */
    float blue;
    /** Alpha component, normally in the range 0..1. */
    float alpha;
} nkcanvas_color;

/** Maximum number of stops accepted by a linear gradient paint. */
enum { NKCANVAS_GRADIENT_MAX_STOPS = 8 };

/** One normalized color stop in a gradient paint. */
typedef struct nkcanvas_gradient_stop {
    /** Position along the gradient line, in the inclusive range 0..1. */
    float offset;
    /** Color at this stop. */
    nkcanvas_color color;
} nkcanvas_gradient_stop;

/** Pixel format accepted by nkcanvas_image_create(). */
typedef uint32_t nkcanvas_image_format;
enum NK_ENUM(nkcanvas_image_format) {
    /** Invalid format; cannot be used to create an image. */
    NKCANVAS_IMAGE_FORMAT_INVALID = 0,
    /** One byte per pixel; rendered as white with the byte used as alpha. */
    NKCANVAS_IMAGE_R8 = 1,
    /** Four bytes per pixel in red, green, blue, alpha order. */
    NKCANVAS_IMAGE_RGBA8 = 2
};

/** Sampling filter used when an image is scaled. */
typedef uint32_t nkcanvas_image_filter;
enum NK_ENUM(nkcanvas_image_filter) {
    NKCANVAS_IMAGE_FILTER_LINEAR = 1,
    NKCANVAS_IMAGE_FILTER_NEAREST = 2
};

/* ------------------------------------------------------------------------- */
/* Display-list APIs                                                         */
/* ------------------------------------------------------------------------- */

/** Returns the Canvas ABI version implemented by this module. */
NKCANVAS_API uint32_t nkcanvas_api_version(void);

/**
 * Creates an empty display list.
 *
 * On NKCANVAS_OK, writes the list handle to `out_list`. The list remains valid
 * until nkcanvas_display_list_destroy() and can be replaced repeatedly with
 * nkcanvas_display_list_submit().
 */
NKCANVAS_API nkcanvas_result
nkcanvas_display_list_create(nkcanvas_display_list *out_list NKCANVAS_OUT);

/**
 * Destroys a display list and releases its retained resource references.
 *
 * The list handle becomes invalid. Resources explicitly destroyed by the
 * caller are kept alive until this release if the list still references them.
 */
NKCANVAS_API nkcanvas_result nkcanvas_display_list_destroy(nkcanvas_display_list list);

/**
 * Clears a display list while keeping its handle valid.
 *
 * Any resources retained by the previous command stream are released. The
 * list can then accept a new stream with nkcanvas_display_list_submit().
 */
NKCANVAS_API nkcanvas_result nkcanvas_display_list_reset(nkcanvas_display_list list);

/**
 * Validates and atomically replaces a display list's command stream.
 *
 * `commands` contains native-layout command records and may be NULL only when
 * `command_bytes` is zero; submitting zero bytes clears the list. Every record
 * must have a valid nkcanvas_command_header, version, size, and resource kind.
 * Validation happens before replacement, so an invalid stream leaves the old
 * list unchanged. The command bytes are copied, and referenced resources are
 * retained until the next successful replacement, reset, or destruction.
 */
NKCANVAS_API nkcanvas_result nkcanvas_display_list_submit(
    nkcanvas_display_list list, const uint8_t *commands NKCANVAS_IN_ARRAY(command_bytes),
    uint32_t command_bytes);

/**
 * Returns the byte and command counts for a display list.
 *
 * On NKCANVAS_OK, writes a structure whose `struct_size` is set to
 * sizeof(nkcanvas_transaction_info) and whose `api_version` identifies the ABI.
 */
NKCANVAS_API nkcanvas_result nkcanvas_display_list_get_info(
    nkcanvas_display_list list, nkcanvas_transaction_info *out_info NKCANVAS_OUT);

/* ------------------------------------------------------------------------- */
/* Fonts and text-layout APIs                                                */
/* ------------------------------------------------------------------------- */

/** Creates an empty font collection and writes its resource handle. */
NKCANVAS_API nkcanvas_result
nkcanvas_font_collection_create(nkcanvas_resource *out_fonts NKCANVAS_OUT);

/**
 * Adds a font file to a collection.
 *
 * `path` is a non-empty UTF-8 path and is copied by the module. Add at least
 * one font before creating a layout; multiple fonts can provide fallback
 * glyphs, with emoji fonts selected using NKCANVAS_FONT_FAMILY_EMOJI.
 */
NKCANVAS_API nkcanvas_result nkcanvas_font_collection_add(nkcanvas_resource fonts,
                                                          const char *path NKCANVAS_UTF8,
                                                          nkcanvas_font_family family);

/** Adds a copied TTF/OTF byte buffer, suitable for asynchronously fetched browser assets. */
NKCANVAS_API nkcanvas_result
nkcanvas_font_collection_add_data(nkcanvas_resource fonts, const char *name NKCANVAS_UTF8,
                                  const uint8_t *font_data NKCANVAS_IN_ARRAY(font_bytes),
                                  uint32_t font_bytes, nkcanvas_font_family family);

/** Installs the bundled browser font or enables platform system-font fallback discovery. */
NKCANVAS_API nkcanvas_result nkcanvas_font_collection_add_default_fonts(nkcanvas_resource fonts);

/**
 * Shapes and lays out a UTF-8 string within a maximum width.
 *
 * `fonts` must be a valid collection containing at least one font. `width` and
 * `font_size` are positive logical-pixel values. On NKCANVAS_OK, writes a text
 * layout resource to `out_layout`; the input string is consumed while the
 * layout is built. A null text pointer represents an empty UTF-8 string.
 */
NKCANVAS_API nkcanvas_result nkcanvas_text_layout_create(
    nkcanvas_resource fonts, const char *text NKCANVAS_NULLABLE_UTF8, float width, float font_size,
    nkcanvas_resource *out_layout NKCANVAS_OUT);

/** Creates a text layout using the shared semantic text and paragraph styles; null text is empty.
 */
NKCANVAS_API nkcanvas_result nkcanvas_text_layout_create_styled(
    nkcanvas_resource fonts, const char *text NKCANVAS_NULLABLE_UTF8, float width,
    const nkcanvas_text_style *text_style, const nkcanvas_paragraph_style *paragraph_style,
    nkcanvas_resource *out_layout NKCANVAS_OUT);

/** Re-shapes an existing layout while retaining its native resource handle; null text is empty. */
NKCANVAS_API nkcanvas_result nkcanvas_text_layout_update(
    nkcanvas_resource layout, const char *text NKCANVAS_NULLABLE_UTF8, float width,
    const nkcanvas_text_style *text_style, const nkcanvas_paragraph_style *paragraph_style);

/** A half-open code point range of a text shaped with its own font, size, weight, slant and
 * spacing; or an inline object. */
typedef struct nkcanvas_text_run {
    int32_t start;
    int32_t end;
    nkcanvas_text_style style;
    /**
     * For an inline object, the box it takes in the line, both positive; zero for text. An object
     * covers one code point, the object replacement character U+FFFC, sits centred on the text
     * beside it, and draws nothing: its owner draws into the box its code point covers.
     */
    float object_width;
    float object_height;
} nkcanvas_text_run;

/**
 * Creates a text layout from shaping runs. The runs cover the text in order, each nonempty; an
 * empty text takes one run from 0 to 0, which gives its style. Neighbours of equal style shape as
 * one, and the paragraph style applies to every run. A layout of more than one distinct style
 * cannot be edited in place: nkcanvas_text_layout_edit fails on it. Null text is empty.
 */
NKCANVAS_API nkcanvas_result nkcanvas_text_layout_create_runs(
    nkcanvas_resource fonts, const char *text NKCANVAS_NULLABLE_UTF8, float width,
    const nkcanvas_text_run *runs NKCANVAS_IN_ARRAY(run_count), uint32_t run_count,
    const nkcanvas_paragraph_style *paragraph_style, nkcanvas_resource *out_layout NKCANVAS_OUT);

/** Re-shapes an existing layout from shaping runs, as nkcanvas_text_layout_create_runs makes one,
 * retaining its native resource handle. */
NKCANVAS_API nkcanvas_result nkcanvas_text_layout_update_runs(
    nkcanvas_resource layout, const char *text NKCANVAS_NULLABLE_UTF8, float width,
    const nkcanvas_text_run *runs NKCANVAS_IN_ARRAY(run_count), uint32_t run_count,
    const nkcanvas_paragraph_style *paragraph_style);

/** Replaces a half-open codepoint range using the layout's current width and style.
 * The replacement is UTF-8; null represents an empty string. Invalid ranges leave
 * the layout unchanged. Rendering and geometry use the resulting layout together.
 */
NKCANVAS_API nkcanvas_result
nkcanvas_text_layout_edit(nkcanvas_resource layout, int32_t start, int32_t end,
                          const char *replacement NKCANVAS_NULLABLE_UTF8);

/** Re-shapes an existing layout with new UTF-8 text while retaining its handle and style; null text
 * is empty. A layout made from runs keeps its first run's style for the new text. */
NKCANVAS_API nkcanvas_result nkcanvas_text_layout_set_text(nkcanvas_resource layout,
                                                           const char *text NKCANVAS_NULLABLE_UTF8);

/** What a paint run draws, as bits of nkcanvas_text_paint_run::flags. */
enum nkcanvas_text_paint_flags {
    /** Its glyphs take `color` instead of the layout's color. */
    NKCANVAS_TEXT_PAINT_COLOR = 1,
    /** A line under its glyphs, placed and sized by their faces' underline metrics. */
    NKCANVAS_TEXT_PAINT_UNDERLINE = 2,
    /** A line through its glyphs, placed and sized by their faces' strikeout metrics. */
    NKCANVAS_TEXT_PAINT_STRIKETHROUGH = 4,
    /** A solid mark of `mark_color` behind its glyphs, the height of their line. */
    NKCANVAS_TEXT_PAINT_MARK = 8,
    /** Its lines take `decoration_color` instead of its glyphs' color. */
    NKCANVAS_TEXT_PAINT_DECORATION_COLOR = 16
};

/** A half-open logical code point range painted over shaped glyphs. */
typedef struct nkcanvas_text_paint_run {
    int32_t start;
    int32_t end;
    /** nkcanvas_text_paint_flags bits. */
    uint32_t flags;
    nkcanvas_color color;
    nkcanvas_color decoration_color;
    nkcanvas_color mark_color;
} nkcanvas_text_paint_run;

/**
 * Replaces the layout's copied paint runs without shaping the text again. Runs must be sorted,
 * disjoint, nonempty and within the current text, with only known flags; the colors a run's flags
 * use must have finite components in [0,1]. A shaped cluster takes the run at its first code
 * point. Marks are drawn under all glyphs and lines over them, in bidi text one piece per visual
 * run. Zero count clears the runs; null is valid only then. Invalid input leaves the previous runs
 * unchanged. Updating text or layout clears them; changing the base color keeps them.
 */
NKCANVAS_API nkcanvas_result nkcanvas_text_layout_set_paint_runs(
    nkcanvas_resource layout, const nkcanvas_text_paint_run *runs NKCANVAS_IN_ARRAY(count),
    uint32_t count);

/** Projects a single-row layout onto supplied physical x positions, one float32
 * little-endian value per logical codepoint boundary (text length + 1).
 * Positions must be finite, nonnegative and nondecreasing. Zero bytes restores
 * natural layout. Glyphs share the row's existing atlas and paint runs.
 * Updating text/layout clears the projection. Invalid input leaves it intact.
 */
NKCANVAS_API nkcanvas_result nkcanvas_text_layout_set_grid_positions(
    nkcanvas_resource layout, const uint8_t *positions NKCANVAS_IN_ARRAY(position_bytes),
    uint32_t position_bytes);

/** Sets the color used when this retained text layout is drawn. */
NKCANVAS_API nkcanvas_result nkcanvas_text_layout_set_color(nkcanvas_resource layout,
                                                            nkcanvas_color color);

/** Returns the layout bounds in `out_metrics`. */
NKCANVAS_API nkcanvas_result nkcanvas_text_layout_measure(
    nkcanvas_resource layout, nkcanvas_text_metrics *out_metrics NKCANVAS_OUT);

/**
 * Converts a logical-space point into the nearest text caret position.
 *
 * On NKCANVAS_OK, writes a code-point offset and affinity to `out_position`.
 * Coordinates are relative to the text layout's origin; pass the returned
 * position to nkcanvas_text_layout_caret() when its visual geometry is needed.
 */
NKCANVAS_API nkcanvas_result nkcanvas_text_layout_hit_test(
    nkcanvas_resource layout, float x, float y, nkcanvas_text_position *out_position NKCANVAS_OUT);
/** Converts a shaped text position to its affinity-aware code-point insertion offset. */
NKCANVAS_API nkcanvas_result nkcanvas_text_layout_position_offset(nkcanvas_resource layout,
                                                                  nkcanvas_text_position position,
                                                                  int32_t *out_offset NKCANVAS_OUT);

/**
 * Returns visual caret geometry for a text position.
 *
 * `position` should normally be a value returned by
 * nkcanvas_text_layout_hit_test(). On NKCANVAS_OK, writes the caret geometry to
 * `out_caret`.
 */
NKCANVAS_API nkcanvas_result
nkcanvas_text_layout_caret(nkcanvas_resource layout, nkcanvas_text_position position,
                           nkcanvas_text_caret *out_caret NKCANVAS_OUT);

/**
 * Returns the visual rectangles covered by a code-point selection.
 *
 * Query the required buffer size by passing NULL. On NKCANVAS_OK, `inout_bytes` is
 * set to the exact byte count. Each `nkcanvas_text_rect` record has its
 * `struct_size` field populated. Coordinates are relative to the text origin.
 */
NKCANVAS_API nkcanvas_result nkcanvas_text_layout_get_selection_rects(
    nkcanvas_resource layout, nkcanvas_text_position start, nkcanvas_text_position end,
    uint8_t *out_buffer NKCANVAS_OUT_BUFFER(inout_bytes), uint32_t *inout_bytes NKCANVAS_INOUT);

/** Returns logical visual-line rectangles intersecting both ranges. Text offsets
 * count codepoints; vertical bounds use layout-local coordinates. The buffer
 * contains packed nkcanvas_text_rect records, as in selection_rects.
 */
NKCANVAS_API nkcanvas_result nkcanvas_text_layout_get_line_rects(
    nkcanvas_resource layout, int32_t start, int32_t end, float min_y, float max_y,
    uint8_t *out_buffer NKCANVAS_OUT_BUFFER(inout_bytes), uint32_t *inout_bytes NKCANVAS_INOUT);

/** Returns the next grapheme boundary at or after `offset`. */
NKCANVAS_API nkcanvas_result nkcanvas_text_layout_next_grapheme(nkcanvas_resource layout,
                                                                int32_t offset,
                                                                int32_t *out_offset NKCANVAS_OUT);

/** Returns the previous grapheme boundary at or before `offset`. */
NKCANVAS_API nkcanvas_result nkcanvas_text_layout_previous_grapheme(
    nkcanvas_resource layout, int32_t offset, int32_t *out_offset NKCANVAS_OUT);

/** Returns the nearest grapheme boundary to `offset`. */
NKCANVAS_API nkcanvas_result nkcanvas_text_layout_align_grapheme(nkcanvas_resource layout,
                                                                 int32_t offset,
                                                                 int32_t *out_offset NKCANVAS_OUT);

/** Opts into identifier, whitespace and punctuation runs for code editing.
 * Defaults to natural-language word boundaries. Does not change shaping.
 */
NKCANVAS_API nkcanvas_result nkcanvas_text_layout_set_code_word_boundaries(nkcanvas_resource layout,
                                                                           uint8_t enabled);

/** Returns the word range containing the code-point `offset` under the selected policy. */
NKCANVAS_API nkcanvas_result nkcanvas_text_layout_word_range_at(nkcanvas_resource layout,
                                                                int32_t offset,
                                                                int32_t *out_start NKCANVAS_OUT,
                                                                int32_t *out_end NKCANVAS_OUT);

/** Returns the visual line range containing the code-point `offset`. */
NKCANVAS_API nkcanvas_result nkcanvas_text_layout_line_range_at(nkcanvas_resource layout,
                                                                int32_t offset,
                                                                int32_t *out_start NKCANVAS_OUT,
                                                                int32_t *out_end NKCANVAS_OUT);

/**
 * Moves to a word boundary. `direction` must be -1 or +1. The behavior selects
 * standard Control-arrow or macOS Option-arrow word movement.
 */
NKCANVAS_API nkcanvas_result nkcanvas_text_layout_move_word(
    nkcanvas_resource layout, int32_t offset, int32_t direction,
    nkcanvas_text_navigation_behavior behavior, int32_t *out_offset NKCANVAS_OUT);

/** Moves to a paragraph boundary using Control-arrow or macOS Option-arrow conventions. */
NKCANVAS_API nkcanvas_result nkcanvas_text_layout_move_paragraph(
    nkcanvas_resource layout, int32_t offset, int32_t direction,
    nkcanvas_text_navigation_behavior behavior, int32_t *out_offset NKCANVAS_OUT);

/** Returns a half-open insertion-offset range for the word under a hit-tested position. */
NKCANVAS_API nkcanvas_result nkcanvas_text_layout_word_range(nkcanvas_resource layout,
                                                             nkcanvas_text_position position,
                                                             int32_t *out_start NKCANVAS_OUT,
                                                             int32_t *out_end NKCANVAS_OUT);

/* ------------------------------------------------------------------------- */
/* Path, paint, and image APIs                                                */
/* ------------------------------------------------------------------------- */

/**
 * Creates a path by copying `count` path elements.
 *
 * The array must contain at least one drawing operation and all coordinates
 * used by each operation must be finite. On NKCANVAS_OK, writes the path resource
 * to `out_path`.
 */
NKCANVAS_API nkcanvas_result
nkcanvas_path_create(const nkcanvas_path_element *elements NKCANVAS_IN_ARRAY(count), uint32_t count,
                     nkcanvas_resource *out_path NKCANVAS_OUT);

/** Creates a solid paint from four finite RGBA components. */
NKCANVAS_API nkcanvas_result nkcanvas_paint_create_solid(nkcanvas_color color,
                                                         nkcanvas_resource *out_paint NKCANVAS_OUT);

/**
 * Creates an immutable linear gradient paint.
 *
 * The gradient line runs from (`start_x`, `start_y`) to (`end_x`, `end_y`)
 * in the path's user coordinate space. `stops` must contain between two and
 * NKCANVAS_GRADIENT_MAX_STOPS entries with finite, strictly increasing offsets in
 * the inclusive range 0..1. The endpoints must differ, and each color
 * component must be finite and in the inclusive range 0..1. The colors and
 * stop array are copied on success.
 */
NKCANVAS_API nkcanvas_result nkcanvas_paint_create_linear_gradient(
    float start_x, float start_y, float end_x, float end_y,
    const nkcanvas_gradient_stop *stops NKCANVAS_IN_ARRAY(stop_count), uint32_t stop_count,
    nkcanvas_resource *out_paint NKCANVAS_OUT);

/**
 * Creates an image by copying a tightly packed pixel array.
 *
 * For NKCANVAS_IMAGE_R8, `pixel_bytes` must equal width*height. For
 * NKCANVAS_IMAGE_RGBA8, it must equal width*height*4. Width and height must be
 * positive, and on NKCANVAS_OK the image resource is written to `out_image`.
 */
NKCANVAS_API nkcanvas_result
nkcanvas_image_create(uint32_t width, uint32_t height, nkcanvas_image_format format,
                      const uint8_t *pixels NKCANVAS_IN_ARRAY(pixel_bytes), uint32_t pixel_bytes,
                      nkcanvas_resource *out_image NKCANVAS_OUT);

/** Creates an image with an explicit scaling filter. */
NKCANVAS_API nkcanvas_result nkcanvas_image_create_filtered(
    uint32_t width, uint32_t height, nkcanvas_image_format format,
    const uint8_t *pixels NKCANVAS_IN_ARRAY(pixel_bytes), uint32_t pixel_bytes,
    nkcanvas_image_filter filter, nkcanvas_resource *out_image NKCANVAS_OUT);

/** Decodes a PNG, JPEG, BMP, TGA, GIF, PSD, HDR, PIC, or PNM file as RGBA8. */
NKCANVAS_API nkcanvas_result nkcanvas_image_load_file(const char *path NKCANVAS_UTF8,
                                                      nkcanvas_image_filter filter,
                                                      uint32_t *out_width NKCANVAS_OUT,
                                                      uint32_t *out_height NKCANVAS_OUT,
                                                      nkcanvas_resource *out_image NKCANVAS_OUT);

/** Decodes encoded image bytes in memory as RGBA8. */
NKCANVAS_API nkcanvas_result nkcanvas_image_load_memory(
    const uint8_t *data NKCANVAS_IN_ARRAY(data_size), uint32_t data_size,
    nkcanvas_image_filter filter, uint32_t *out_width NKCANVAS_OUT,
    uint32_t *out_height NKCANVAS_OUT, nkcanvas_resource *out_image NKCANVAS_OUT);

/**
 * Creates an RGBA8 image whose pixels the embedding web page holds: `Module.nkImageSources[source]`,
 * an ImageBitmap of this size, uploaded to the texture without a CPU copy when the image is next
 * drawn after nkcanvas_image_invalidate(). `source` is not zero. There is no
 * web page off the web, where this returns NKCANVAS_ERROR_INVALID_ARGUMENT.
 */
NKCANVAS_API nkcanvas_result nkcanvas_image_create_web_source(
    uint32_t width, uint32_t height, uint32_t source, nkcanvas_resource *out_image NKCANVAS_OUT);

/** Uploads a web-source image's source again when it is next drawn. */
NKCANVAS_API nkcanvas_result nkcanvas_image_invalidate(nkcanvas_resource image);

/** Imports a sampled NativeKit graphics image as a compositable Canvas surface. */
NKCANVAS_API nkcanvas_result nkcanvas_graphics_surface_create(
    nk_graphics_image image, nkcanvas_resource *out_surface NKCANVAS_OUT);

/**
 * Creates a Canvas surface that draws a coloured, indexed triangle mesh with a depth test.
 * `positions` holds x, y, z for each vertex, `colors` one straight 0xRRGGBBAA color for each,
 * and `indices` three vertex indices for each triangle. The arrays are copied. The camera starts
 * at the origin looking down -z; move it with nkcanvas_mesh_surface_set_view.
 */
NKCANVAS_API nkcanvas_result nkcanvas_mesh_surface_create(
    const float *positions NKCANVAS_IN_ARRAY(position_count), uint32_t position_count,
    const uint32_t *colors NKCANVAS_IN_ARRAY(color_count), uint32_t color_count,
    const uint32_t *indices NKCANVAS_IN_ARRAY(index_count), uint32_t index_count,
    nkcanvas_resource *out_surface NKCANVAS_OUT);

/**
 * Sets a mesh surface's camera: `model_view` is a column-major 4x4 matrix (16 values), and the
 * projection is a perspective one with this vertical field of view, in radians, fitted to the
 * aspect of the size the surface is drawn at. A change redraws the surface.
 */
NKCANVAS_API nkcanvas_result nkcanvas_mesh_surface_set_view(
    nkcanvas_resource surface, const float *model_view NKCANVAS_IN_ARRAY(model_view_count),
    uint32_t model_view_count, float vertical_field_of_view, float near_plane, float far_plane);

/* ------------------------------------------------------------------------- */
/* Renderer APIs                                                             */
/* ------------------------------------------------------------------------- */

/** Creates a renderer and writes its handle to `out_renderer`. */
NKCANVAS_API nkcanvas_result nkcanvas_renderer_create(nkcanvas_renderer *out_renderer NKCANVAS_OUT);

/** Initializes the renderer for a surface without beginning a frame. */
NKCANVAS_API nkcanvas_result nkcanvas_renderer_prepare(nkcanvas_renderer renderer,
                                                       nk_surface surface);

/**
 * Initializes the renderer for windowless offscreen rendering backed by a headless NativeKit GPU
 * renderer (EGL, Metal, or D3D11). After NKCANVAS_OK, nkcanvas_renderer_get_gpu_renderer() returns
 * the headless GPU handle so 3D viewports can share the same device.
 */
NKCANVAS_API nkcanvas_result nkcanvas_renderer_prepare_headless(nkcanvas_renderer renderer);

/**
 * Renders a display list into the renderer's offscreen headless framebuffer. Requires a prior
 * nkcanvas_renderer_prepare_headless() call on `renderer`.
 */
NKCANVAS_API nkcanvas_result nkcanvas_renderer_render_frame_headless(
    nkcanvas_renderer renderer, nkcanvas_display_list list, const nkcanvas_frame_info *frame_info);

/**
 * Reads back the last frame rendered by a headless canvas renderer as tightly packed top-left
 * RGBA8 pixels (`framebuffer_width * framebuffer_height * 4` bytes) into caller-owned memory.
 */
NKCANVAS_API nkcanvas_result nkcanvas_renderer_read_headless_rgba(
    nkcanvas_renderer renderer, uint8_t *out_rgba, uint32_t out_rgba_bytes,
    uint32_t *out_written NKCANVAS_OUT);

/**
 * Borrows the renderer's opaque NativeKit GPU handle value, for GPU work that
 * shares its device. The renderer lives on the render executor: use the handle
 * there, such as in a frame step submitted with the renderer's frames. Where
 * RENDER is a dedicated thread the renderer exists once its first frame has
 * rendered, and again after device loss; until then the call succeeds with 0.
 */
NKCANVAS_API nkcanvas_result nkcanvas_renderer_get_gpu_renderer(
    nkcanvas_renderer renderer, uint32_t *out_gpu_renderer_id NKCANVAS_OUT);

/**
 * Registers one native-owned custom effect implementation.
 *
 * The supplied fragment source must use the standard NativeKit effect
 * interface: effect_fs_params at fragment uniform block 1, tex_smp at image
 * slot 0, and frag_color as the output. The renderer supplies the matching
 * fullscreen vertex shader and backend pipeline. Input strings are copied by
 * the renderer; registrations are recreated after device loss.
 */
NKCANVAS_API nkcanvas_result nkcanvas_renderer_register_custom_effect(
    nkcanvas_renderer renderer, const nkcanvas_custom_effect_registration *registration);

/** Destroys a renderer and releases its backend caches. */
NKCANVAS_API nkcanvas_result nkcanvas_renderer_destroy(nkcanvas_renderer renderer);

/** Measures the GPU time of the renderer's frames while enabled (nkgpu_set_frame_timing). Off by
 * default. */
NKCANVAS_API nkcanvas_result nkcanvas_renderer_set_gpu_frame_timing(nkcanvas_renderer renderer,
                                                                    uint8_t enabled);

/** Writes the GPU time of the newest measured frame and the number of frames measured by the
 * current backend renderer, both 0 before the first result. A result arrives a few frames after its
 * frame. A recreated backend renderer counts from 0 again, so a change in the count, not only a
 * rise, means a new result.
 */
NKCANVAS_API nkcanvas_result nkcanvas_renderer_get_gpu_frame_time(
    nkcanvas_renderer renderer, uint64_t *out_nanoseconds NKCANVAS_OUT,
    uint64_t *out_timed_frames NKCANVAS_OUT);

/** Returns grouped counters and live gauges for a renderer without stalling the render thread. */
NKCANVAS_API nkcanvas_result nkcanvas_renderer_get_stats(
    nkcanvas_renderer renderer, nkcanvas_renderer_stats *out_stats NKCANVAS_OUT);

/**
 * Renders a display list using the surface's current framebuffer size.
 *
 * This convenience form uses a one-to-one logical-to-physical pixel scale.
 * It selects on-demand scheduling for the surface, makes `surface`
 * current, and executes the list, but does not present it; call
 * nk_surface_present() after NKCANVAS_OK. Request subsequent frames with
 * nk_surface_request_frame() when state, input, or animation changes.
 */
NKCANVAS_API nkcanvas_result nkcanvas_renderer_render(nkcanvas_renderer renderer,
                                                      nkcanvas_display_list list,
                                                      nk_surface surface);

/**
 * Renders a display list with explicit logical and framebuffer dimensions.
 *
 * `frame_info` must have a sufficient `struct_size`, positive finite logical
 * dimensions and pixel scale, and positive framebuffer dimensions. The
 * surface is switched to on-demand scheduling, made current, and the list is
 * validated and executed. Rendering does not present the surface; call
 * nk_surface_present() after NKCANVAS_OK, then request later frames with
 * nk_surface_request_frame() when canvas state changes.
 */
NKCANVAS_API nkcanvas_result nkcanvas_renderer_render_frame(nkcanvas_renderer renderer,
                                                            nkcanvas_display_list list,
                                                            nk_surface surface,
                                                            const nkcanvas_frame_info *frame_info);

/** Seals the display list as a step for this acquired frame on the platform executor. */
NKCANVAS_API nkcanvas_result nkcanvas_frame_step_display_list(
    nkcanvas_renderer renderer, nkcanvas_display_list list, nk_surface_frame frame,
    const nkcanvas_frame_info *frame_info, nk_bool load_existing,
    nk_surface_frame_step *out_step NKCANVAS_OUT);

/**
 * Releases the caller's ownership of a canvas resource.
 *
 * A submitted display list keeps a referenced resource alive until that list
 * is reset, replaced, or destroyed. After this call the handle cannot be used
 * in a new command stream, even if an existing list still retains it.
 */
NKCANVAS_API nkcanvas_result nkcanvas_resource_destroy(nkcanvas_resource resource);

#ifdef __cplusplus
}
#endif

#endif
